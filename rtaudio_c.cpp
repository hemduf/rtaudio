#include "rtaudio_c.h"
#include "RtAudio.h"

#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>

#define MAX_ERROR_MESSAGE_LENGTH 512

struct rtaudio {
  RtAudio *audio;

  std::atomic<rtaudio_error_t> errtype;

  std::atomic<rtaudio_error_cb_t> errcb; // of the last rtaudio_open_stream(), or NULL

  // An error can come on the audio thread. So nothing is allocated for it, and
  // the lock is only held to copy a text and to find the call that it belongs to.
  std::mutex mutex;     // guards the rest
  struct rtaudio_call *calls;   // the functions that run now and return an error, the last one first
  char errtext[MAX_ERROR_MESSAGE_LENGTH];
  char errmsg[MAX_ERROR_MESSAGE_LENGTH]; // what rtaudio_error() returned last
};

// The C API enum must stay in step with RtAudio::Api: values are passed
// straight through between the two.
#define RTAUDIO_CHECK_API(c, cpp) \
  static_assert((int)(c) == (int)RtAudio::cpp, #c " does not match RtAudio::" #cpp)
RTAUDIO_CHECK_API(RTAUDIO_API_UNSPECIFIED, UNSPECIFIED);
RTAUDIO_CHECK_API(RTAUDIO_API_MACOSX_CORE, MACOSX_CORE);
RTAUDIO_CHECK_API(RTAUDIO_API_LINUX_ALSA, LINUX_ALSA);
RTAUDIO_CHECK_API(RTAUDIO_API_UNIX_JACK, UNIX_JACK);
RTAUDIO_CHECK_API(RTAUDIO_API_LINUX_PULSE, LINUX_PULSE);
RTAUDIO_CHECK_API(RTAUDIO_API_LINUX_OSS, LINUX_OSS);
RTAUDIO_CHECK_API(RTAUDIO_API_LINUX_PIPE, LINUX_PIPE);
RTAUDIO_CHECK_API(RTAUDIO_API_WINDOWS_ASIO, WINDOWS_ASIO);
RTAUDIO_CHECK_API(RTAUDIO_API_WINDOWS_WASAPI, WINDOWS_WASAPI);
RTAUDIO_CHECK_API(RTAUDIO_API_WINDOWS_DS, WINDOWS_DS);
RTAUDIO_CHECK_API(RTAUDIO_API_DUMMY, RTAUDIO_DUMMY);
#if defined(__EMSCRIPTEN__)
RTAUDIO_CHECK_API(RTAUDIO_API_WEB_AUDIO, WEB_AUDIO);
#endif
RTAUDIO_CHECK_API(RTAUDIO_API_NUM, NUM_APIS);
#undef RTAUDIO_CHECK_API

const char *rtaudio_version() { return RTAUDIO_VERSION; }

extern "C" const RtAudio::Api rtaudio_compiled_apis[];
const rtaudio_api_t *rtaudio_compiled_api() {
  return (rtaudio_api_t *) &rtaudio_compiled_apis[0];
}

extern "C" const unsigned int rtaudio_num_compiled_apis;
unsigned int rtaudio_get_num_compiled_apis(void) {
  return rtaudio_num_compiled_apis;
}

extern "C" const char* rtaudio_api_names[][2];
const char *rtaudio_api_name(rtaudio_api_t api) {
  if (api < 0 || api >= RTAUDIO_API_NUM)
    return NULL;
  return rtaudio_api_names[api][0];
}

const char *rtaudio_api_display_name(rtaudio_api_t api)
{
  if (api < 0 || api >= RTAUDIO_API_NUM)
    return "Unknown";
  return rtaudio_api_names[api][1];
}

rtaudio_api_t rtaudio_compiled_api_by_name(const char *name) {
  RtAudio::Api api = RtAudio::UNSPECIFIED;
  if (name) {
    api = RtAudio::getCompiledApiByName(name);
  }
  return (rtaudio_api_t)api;
}

const char *rtaudio_error(rtaudio_t audio) {
  if (audio->errtype == RTAUDIO_ERROR_NONE) {
    return NULL;
  }
  std::lock_guard<std::mutex> lock(audio->mutex);
  std::memcpy(audio->errmsg, audio->errtext, sizeof(audio->errmsg));
  return audio->errmsg;
}

rtaudio_error_t rtaudio_error_type(rtaudio_t audio) {
  return audio->errtype;
}

// Exists while a function runs that returns an error. The audio thread, a
// thread of its own for the loss of a device, or another function of the
// application can report an error at the same time. That is not the result of
// this function, so only the errors of its own thread are written here, and no
// loss. The error callback can call another function, which is then the first
// one of the same thread.
struct rtaudio_call {
  const rtaudio_t audio;
  rtaudio_error_t error;
  const std::thread::id thread;
  rtaudio_call *next;

  explicit rtaudio_call(rtaudio_t a) : audio(a), error(RTAUDIO_ERROR_NONE), thread(std::this_thread::get_id()) {
    std::lock_guard<std::mutex> lock(audio->mutex);
    audio->errtype = RTAUDIO_ERROR_NONE;
    next = audio->calls;
    audio->calls = this;
  }
  ~rtaudio_call() {
    std::lock_guard<std::mutex> lock(audio->mutex);
    rtaudio_call **place = &audio->calls;
    while (*place != this) place = &(*place)->next;
    *place = next;
  }

private:
  rtaudio_call(const rtaudio_call &);
  rtaudio_call &operator=(const rtaudio_call &);
};

static void set_error(rtaudio_t audio, rtaudio_error_t type, const char *text) {
  std::lock_guard<std::mutex> lock(audio->mutex);
  strncpy(audio->errtext, text, sizeof(audio->errtext) - 1);
  audio->errtype = type;
  if (type == RTAUDIO_ERROR_DEVICE_DISCONNECT) return;
  rtaudio_call *call = audio->calls;
  while (call && call->thread != std::this_thread::get_id()) call = call->next;
  if (call) call->error = type;
}

// The C++ functions return the loss of the device without a call of the
// error callback, which reports it on its own.
static rtaudio_error_t end_call(const rtaudio_call &call, RtAudioErrorType result) {
  if (result == RTAUDIO_DEVICE_DISCONNECT) {
    set_error(call.audio, RTAUDIO_ERROR_DEVICE_DISCONNECT, "RtAudio: the stream device was disconnected (and closed)!");
    return RTAUDIO_ERROR_DEVICE_DISCONNECT;
  }
  return call.error;
}

rtaudio_t rtaudio_create(rtaudio_api_t api) { return rtaudio_create_with_flags(api, 0); }

rtaudio_t rtaudio_create_with_flags(rtaudio_api_t api, rtaudio_instance_flags_t flags) {
  rtaudio_t audio = new struct rtaudio();
  rtaudio_call call(audio);
  audio->audio = new RtAudio((RtAudio::Api)api,
    [audio](RtAudioErrorType type, const std::string &errorText){
      set_error(audio, (rtaudio_error_t)type, errorText.c_str());
      const rtaudio_error_cb_t errcb = audio->errcb;
      // The last step: it may destroy the object for a lost device.
      if (errcb) errcb((rtaudio_error_t)type, errorText.c_str());
    }, flags);
  return audio;
}

void rtaudio_destroy(rtaudio_t audio) { delete audio->audio; delete audio; }

rtaudio_api_t rtaudio_current_api(rtaudio_t audio) {
  return (rtaudio_api_t)audio->audio->getCurrentApi();
}

int rtaudio_device_count(rtaudio_t audio) {
  return audio->audio->getDeviceCount();
}

unsigned int rtaudio_get_device_id(rtaudio_t audio, int i) {
  std::vector<unsigned int> deviceIds = audio->audio->getDeviceIds();
  if ( i >= 0 && i < (int) deviceIds.size() )
    return deviceIds[i];
  else
    return 0;
}

rtaudio_device_info_t rtaudio_get_device_info(rtaudio_t audio, unsigned int id) {
  rtaudio_device_info_t result;
  std::memset(&result, 0, sizeof(result));

  rtaudio_call call(audio);
  RtAudio::DeviceInfo info = audio->audio->getDeviceInfo(id);
  if (call.error != RTAUDIO_ERROR_NONE)
      return result;

  result.id = info.ID;
  result.output_channels = info.outputChannels;
  result.input_channels = info.inputChannels;
  result.duplex_channels = info.duplexChannels;
  result.is_default_output = info.isDefaultOutput;
  result.is_default_input = info.isDefaultInput;
  result.native_formats = info.nativeFormats;
  result.preferred_sample_rate = info.preferredSampleRate;
  strncpy(result.name, info.name.c_str(), sizeof(result.name) - 1);
  for (unsigned int j = 0; j < info.sampleRates.size(); j++) {
    if (j < sizeof(result.sample_rates) / sizeof(result.sample_rates[0])) {
      result.sample_rates[j] = info.sampleRates[j];
    }
  }
  return result;
}

unsigned int rtaudio_get_device_uid(rtaudio_t audio, unsigned int id,
                                    char *uid, unsigned int size) {
  if (uid != NULL && size > 0)
    uid[0] = '\0';

  rtaudio_call call(audio);
  RtAudio::DeviceInfo info = audio->audio->getDeviceInfo(id);
  if (call.error != RTAUDIO_ERROR_NONE)
    return 0;

  if (uid != NULL && size > info.uid.size())
    std::memcpy(uid, info.uid.c_str(), info.uid.size() + 1);
  return (unsigned int)info.uid.size();
}

unsigned int rtaudio_get_default_output_device(rtaudio_t audio) {
  return audio->audio->getDefaultOutputDevice();
}

unsigned int rtaudio_get_default_input_device(rtaudio_t audio) {
  return audio->audio->getDefaultInputDevice();
}


rtaudio_error_t rtaudio_open_stream(rtaudio_t audio,
                        rtaudio_stream_parameters_t *output_params,
                        rtaudio_stream_parameters_t *input_params,
                        rtaudio_format_t format, unsigned int sample_rate,
                        unsigned int *buffer_frames, rtaudio_cb_t cb,
                        void *userdata, rtaudio_stream_options_t *options,
                        rtaudio_error_cb_t errcb)
{
  rtaudio_call call(audio);
  audio->errcb = errcb;
  RtAudio::StreamParameters *in = NULL;
  RtAudio::StreamParameters *out = NULL;
  RtAudio::StreamOptions *opts = NULL;

  RtAudio::StreamParameters inparams;
  RtAudio::StreamParameters outparams;
  RtAudio::StreamOptions stream_opts;

  if (input_params != NULL) {
    inparams.deviceId = input_params->device_id;
    inparams.nChannels = input_params->num_channels;
    inparams.firstChannel = input_params->first_channel;
    in = &inparams;
  }
  if (output_params != NULL) {
    outparams.deviceId = output_params->device_id;
    outparams.nChannels = output_params->num_channels;
    outparams.firstChannel = output_params->first_channel;
    out = &outparams;
  }

  if (options != NULL) {
    stream_opts.flags = (RtAudioStreamFlags)options->flags;
    stream_opts.numberOfBuffers = options->num_buffers;
    stream_opts.priority = options->priority;
    if (strlen(options->name) > 0) {
      stream_opts.streamName = std::string(options->name);
    }
    opts = &stream_opts;
  }

  return end_call(call, audio->audio->openStream(out, in, (RtAudioFormat)format, sample_rate,
                                                  buffer_frames, cb, (void *)userdata, opts)); //,  NULL);
}

void rtaudio_close_stream(rtaudio_t audio) { audio->audio->closeStream(); }

rtaudio_error_t rtaudio_start_stream(rtaudio_t audio) {
  rtaudio_call call(audio);
  return end_call(call, audio->audio->startStream());
}

rtaudio_error_t rtaudio_stop_stream(rtaudio_t audio) {
  rtaudio_call call(audio);
  return end_call(call, audio->audio->stopStream());
}

rtaudio_error_t rtaudio_abort_stream(rtaudio_t audio) {
  rtaudio_call call(audio);
  return end_call(call, audio->audio->abortStream());
}

int rtaudio_wait_for_callback_end(rtaudio_t audio, unsigned int milliseconds) {
  return !!audio->audio->waitForCallbackEnd(milliseconds);
}

int rtaudio_is_stream_open(rtaudio_t audio) {
  return !!audio->audio->isStreamOpen();
}

int rtaudio_is_stream_running(rtaudio_t audio) {
  return !!audio->audio->isStreamRunning();
}

double rtaudio_get_stream_time(rtaudio_t audio) {
  audio->errtype = RTAUDIO_ERROR_NONE;
  return audio->audio->getStreamTime();
}

void rtaudio_set_stream_time(rtaudio_t audio, double time) {
  audio->errtype = RTAUDIO_ERROR_NONE;
  audio->audio->setStreamTime(time);
}

long rtaudio_get_stream_latency(rtaudio_t audio) {
  audio->errtype = RTAUDIO_ERROR_NONE;
  return audio->audio->getStreamLatency();
}

long rtaudio_get_stream_output_latency(rtaudio_t audio) {
  audio->errtype = RTAUDIO_ERROR_NONE;
  return audio->audio->getStreamOutputLatency();
}

long rtaudio_get_stream_input_latency(rtaudio_t audio) {
  audio->errtype = RTAUDIO_ERROR_NONE;
  return audio->audio->getStreamInputLatency();
}

rtaudio_stream_timestamps_t rtaudio_get_stream_timestamps(rtaudio_t audio) {
  const RtAudio::StreamTimestamps times = audio->audio->getStreamTimestamps();
  rtaudio_stream_timestamps_t result;
  result.has_output_time = times.hasOutputTime;
  result.output_time = times.outputTime;
  result.has_input_time = times.hasInputTime;
  result.input_time = times.inputTime;
  return result;
}

unsigned int rtaudio_get_stream_sample_rate(rtaudio_t audio) {
  audio->errtype = RTAUDIO_ERROR_NONE;
  return audio->audio->getStreamSampleRate();
}

void rtaudio_show_warnings(rtaudio_t audio, int show) {
  audio->audio->showWarnings(!!show);
}
