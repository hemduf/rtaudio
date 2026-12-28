/************************************************************************/
/*! \class RtAudio
    \brief Realtime audio i/o C++ classes.

    RtAudio provides a common API (Application Programming Interface)
    for realtime audio input/output across Linux (native ALSA, Jack,
    and OSS), Macintosh OS X (CoreAudio and Jack), and Windows
    (DirectSound, ASIO and WASAPI) operating systems.

    RtAudio GitHub site: https://github.com/thestk/rtaudio
    RtAudio WWW site: http://www.music.mcgill.ca/~gary/rtaudio/

    RtAudio: realtime audio i/o C++ classes
    Copyright (c) 2001-2023 Gary P. Scavone

    Permission is hereby granted, free of charge, to any person
    obtaining a copy of this software and associated documentation files
    (the "Software"), to deal in the Software without restriction,
    including without limitation the rights to use, copy, modify, merge,
    publish, distribute, sublicense, and/or sell copies of the Software,
    and to permit persons to whom the Software is furnished to do so,
    subject to the following conditions:

    The above copyright notice and this permission notice shall be
    included in all copies or substantial portions of the Software.

    Any person wishing to distribute modifications to the Software is
    asked to send the modifications to the original developer so that
    they can be incorporated into the canonical version.  This is,
    however, not a binding provision of this license.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
    EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
    MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
    IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR
    ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
    CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
    WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
*/
/************************************************************************/

/*!
  \file RtAudio.h
 */

#ifndef __RTAUDIO_H
#define __RTAUDIO_H

#define RTAUDIO_VERSION_MAJOR 6
#define RTAUDIO_VERSION_MINOR 0
#define RTAUDIO_VERSION_PATCH 1
#define RTAUDIO_VERSION_BETA  0

#define RTAUDIO_TOSTRING2(n) #n
#define RTAUDIO_TOSTRING(n) RTAUDIO_TOSTRING2(n)

#if RTAUDIO_VERSION_BETA > 0
    #define RTAUDIO_VERSION RTAUDIO_TOSTRING(RTAUDIO_VERSION_MAJOR) \
                        "." RTAUDIO_TOSTRING(RTAUDIO_VERSION_MINOR) \
                        "." RTAUDIO_TOSTRING(RTAUDIO_VERSION_PATCH) \
                     "beta" RTAUDIO_TOSTRING(RTAUDIO_VERSION_BETA)
#else
    #define RTAUDIO_VERSION RTAUDIO_TOSTRING(RTAUDIO_VERSION_MAJOR) \
                        "." RTAUDIO_TOSTRING(RTAUDIO_VERSION_MINOR) \
                        "." RTAUDIO_TOSTRING(RTAUDIO_VERSION_PATCH)
#endif

#if defined _WIN32 || defined __CYGWIN__
  #if defined(RTAUDIO_EXPORT)
    #define RTAUDIO_DLL_PUBLIC __declspec(dllexport)
  #else
    #define RTAUDIO_DLL_PUBLIC
  #endif
#else
  #if __GNUC__ >= 4
    #define RTAUDIO_DLL_PUBLIC __attribute__( (visibility( "default" )) )
  #else
    #define RTAUDIO_DLL_PUBLIC
  #endif
#endif

#include <atomic>
#include <string>
#include <vector>
#include <iostream>
#include <functional>
#include <memory>

namespace rt {
namespace audio {

/*! \typedef typedef unsigned long RtAudioFormat;
    \brief RtAudio data format type.

    Support for signed integers and floats.  Audio data fed to/from an
    RtAudio stream is assumed to ALWAYS be in host byte order.  The
    internal routines will automatically take care of any necessary
    byte-swapping between the host format and the soundcard.  Thus,
    endian-ness is not a concern in the following format definitions.
    Note that there are no range checks for floating-point values that
    extend beyond plus/minus 1.0.

    - \e RTAUDIO_SINT8:   8-bit signed integer.
    - \e RTAUDIO_SINT16:  16-bit signed integer.
    - \e RTAUDIO_SINT24:  24-bit signed integer.
    - \e RTAUDIO_SINT32:  32-bit signed integer.
    - \e RTAUDIO_FLOAT32: Normalized between plus/minus 1.0.
    - \e RTAUDIO_FLOAT64: Normalized between plus/minus 1.0.
*/
typedef unsigned long RtAudioFormat;
static const RtAudioFormat RTAUDIO_SINT8 = 0x1;    // 8-bit signed integer.
static const RtAudioFormat RTAUDIO_SINT16 = 0x2;   // 16-bit signed integer.
static const RtAudioFormat RTAUDIO_SINT24 = 0x4;   // 24-bit signed integer.
static const RtAudioFormat RTAUDIO_SINT32 = 0x8;   // 32-bit signed integer.
static const RtAudioFormat RTAUDIO_FLOAT32 = 0x10; // Normalized between plus/minus 1.0.
static const RtAudioFormat RTAUDIO_FLOAT64 = 0x20; // Normalized between plus/minus 1.0.

/*! \typedef typedef unsigned long RtAudioStreamFlags;
    \brief RtAudio stream option flags.

    The following flags can be OR'ed together to allow a client to
    make changes to the default stream behavior:

    - \e RTAUDIO_NONINTERLEAVED:   Use non-interleaved buffers (default = interleaved).
    - \e RTAUDIO_MINIMIZE_LATENCY: Attempt to set stream parameters for lowest possible latency.
    - \e RTAUDIO_HOG_DEVICE:       Attempt grab device for exclusive use.
    - \e RTAUDIO_ALSA_USE_DEFAULT: Use the "default" PCM device (ALSA only).
    - \e RTAUDIO_JACK_DONT_CONNECT: Do not automatically connect ports (JACK only).

    By default, RtAudio streams pass and receive audio data from the
    client in an interleaved format.  By passing the
    RTAUDIO_NONINTERLEAVED flag to the openStream() function, audio
    data will instead be presented in non-interleaved buffers.  In
    this case, each buffer argument in the RtAudioCallback function
    will point to a single array of data, with \c nFrames samples for
    each channel concatenated back-to-back.  For example, the first
    sample of data for the second channel would be located at index \c
    nFrames (assuming the \c buffer pointer was recast to the correct
    data type for the stream).

    Certain audio APIs offer a number of parameters that influence the
    I/O latency of a stream.  By default, RtAudio will attempt to set
    these parameters internally for robust (glitch-free) performance
    (though some APIs, like Windows DirectSound, make this difficult).
    By passing the RTAUDIO_MINIMIZE_LATENCY flag to the openStream()
    function, internal stream settings will be influenced in an attempt
    to minimize stream latency, though possibly at the expense of stream
    performance.

    If the RTAUDIO_HOG_DEVICE flag is set, RtAudio will attempt to
    open the input and/or output stream device(s) for exclusive use.
    Note that this is not possible with all supported audio APIs.
    With CoreAudio, the whole process gets the device.  It is given
    back when the last stream with this flag closes, except if the
    application had taken it by itself.  Two copies of RtAudio in one
    process do not know of each other: the copy that took the device
    first also gives it back.

    If the RTAUDIO_SCHEDULE_REALTIME flag is set, RtAudio will attempt 
    to select realtime scheduling (round-robin) for the callback thread.

    If the RTAUDIO_ALSA_USE_DEFAULT flag is set, RtAudio will attempt to
    open the "default" PCM device when using the ALSA API. Note that this
    will override any specified input or output device id.

    If the RTAUDIO_JACK_DONT_CONNECT flag is set, RtAudio will not attempt
    to automatically connect the ports of the client to the audio device.
*/
typedef unsigned int RtAudioStreamFlags;
static const RtAudioStreamFlags RTAUDIO_NONINTERLEAVED = 0x1;    // Use non-interleaved buffers (default = interleaved).
static const RtAudioStreamFlags RTAUDIO_MINIMIZE_LATENCY = 0x2;  // Attempt to set stream parameters for lowest possible latency.
static const RtAudioStreamFlags RTAUDIO_HOG_DEVICE = 0x4;        // Attempt grab device and prevent use by others.
static const RtAudioStreamFlags RTAUDIO_SCHEDULE_REALTIME = 0x8; // Try to select realtime scheduling for callback thread.
static const RtAudioStreamFlags RTAUDIO_ALSA_USE_DEFAULT = 0x10; // Use the "default" PCM device (ALSA only).
static const RtAudioStreamFlags RTAUDIO_JACK_DONT_CONNECT = 0x20; // Do not automatically connect ports (JACK only).

/*! \typedef typedef unsigned int RtAudioInstanceFlags;
    \brief Flags for an instance of RtAudio, given to its constructor.

    - \e RTAUDIO_NO_GLOBAL_CHANGES: Leave the three things below alone.

    By default, an instance changes some things that belong to the whole
    process or to the user.  This is right for an application, but a
    plug-in or a library must leave them to its host.  If the
    RTAUDIO_NO_GLOBAL_CHANGES flag is set:

    - CoreAudio: The run loop on which the system tells what has changed
      stays the same (\c kAudioHardwarePropertyRunLoop).  If nobody has
      set it, it is the one of the main thread, which must run then.
      If openStream() is called there and must wait for another sample
      rate of the device, it lets the listeners run that were added to
      CoreAudio without a queue, also those of the host.  They must not
      use this instance then.  If the host has chosen the run loop of
      another thread, do not call openStream() on that one.
    - Jack: The function that gets the messages of the Jack library
      stays the same (\c jack_set_error_function).  If nobody has set
      it, the library prints them to stderr.
    - PulseAudio: The PulseAudio library does not start a server.  If
      none runs there are no devices, and a warning.  The system can
      still start one by itself when a program connects.

    A stream still changes its device as without the flag, for example
    the sample rate.  Other APIs do not look at the flag: DirectSound
    asks Windows for a finer timer, and ALSA gives back the
    configuration that its library keeps.
*/
typedef unsigned int RtAudioInstanceFlags;
static const RtAudioInstanceFlags RTAUDIO_NO_GLOBAL_CHANGES = 0x1; // Leave some settings of the process and the user alone.

/*! \typedef typedef unsigned long RtAudioStreamStatus;
    \brief RtAudio stream status (over- or underflow) flags.

    Notification of a stream over- or underflow is indicated by a
    non-zero stream \c status argument in the RtAudioCallback function.
    The stream status can be one of the following two options,
    depending on whether the stream is open for output and/or input:

    - \e RTAUDIO_INPUT_OVERFLOW:   Input data was discarded because of an overflow condition at the driver.
    - \e RTAUDIO_OUTPUT_UNDERFLOW: The output buffer ran low, likely producing a break in the output sound.

    A status says that the sound was probably broken here, or shortly before.
    The number of statuses is not a count of the gaps, with any API, and a
    status does not say how long a gap was.  With ALSA and ASIO, the system can
    give one without a gap.  PipeWire never gives a status, so there it is not
    known if the sound was broken.

    With two CoreAudio devices, \e RTAUDIO_OUTPUT_UNDERFLOW also says that
    the input came too late, so that the callback gets silence instead of it.

    With WASAPI, a status can come some callbacks after the gap, because the
    system tells it only when the sound after it is played.  If several
    callbacks in a row take too long, there can be fewer or more statuses than
    gaps.  Rarely, there is none for all of these gaps, or one without a gap.
    If not the callback but the whole system was late, there can be more than
    one for a gap, and rarely none.
*/
typedef unsigned int RtAudioStreamStatus;
static const RtAudioStreamStatus RTAUDIO_INPUT_OVERFLOW = 0x1;    // Input data was discarded because of an overflow condition at the driver.
static const RtAudioStreamStatus RTAUDIO_OUTPUT_UNDERFLOW = 0x2;  // The output buffer ran low, likely causing a gap in the output sound.

//! RtAudio callback function prototype.
/*!
   All RtAudio clients must create a function of type RtAudioCallback
   to read and/or write data from/to the audio stream.  When the
   underlying audio system is ready for new input or output data, this
   function will be invoked.

   \param outputBuffer For output (or duplex) streams, the client
          should write \c nFrames of audio sample frames into this
          buffer.  This argument should be recast to the datatype
          specified when the stream was opened.  For input-only
          streams, this argument will be NULL.

   \param inputBuffer For input (or duplex) streams, this buffer will
          hold \c nFrames of input audio sample frames.  This
          argument should be recast to the datatype specified when the
          stream was opened.  For output-only streams, this argument
          will be NULL.

   \param nFrames The number of sample frames of input or output
          data in the buffers.  The actual buffer size in bytes is
          dependent on the data type and number of channels in use.

   \param streamTime The number of seconds that have elapsed since the
          stream was started.

   \param status If non-zero, this argument indicates a data overflow
          or underflow condition for the stream.  The particular
          condition can be determined by comparison with the
          RtAudioStreamStatus flags.

   \param userData A pointer to optional data provided by the client
          when opening the stream (default = NULL).

   \return
   To continue normal stream operation, the RtAudioCallback function
   should return a value of zero.  To stop the stream and drain the
   output buffer, the function should return a value of one.  To abort
   the stream immediately, the client should return a value of two.
 */

typedef std::function<int(void* outputBuffer, void* inputBuffer,
                          unsigned int nFrames,
                          double streamTime,
                          RtAudioStreamStatus status,
                          void* userData)> RtAudioCallback;

enum RtAudioErrorType {
  RTAUDIO_NO_ERROR = 0,      /*!< No error. */
  RTAUDIO_WARNING,           /*!< A non-critical error. */
  RTAUDIO_UNKNOWN_ERROR,     /*!< An unspecified error type. */
  RTAUDIO_NO_DEVICES_FOUND,  /*!< No devices found on system. */
  RTAUDIO_INVALID_DEVICE,    /*!< An invalid device ID was specified. */
  RTAUDIO_DEVICE_DISCONNECT, /*!< A device in use was disconnected. */
  RTAUDIO_MEMORY_ERROR,      /*!< An error occurred during memory allocation. */
  RTAUDIO_INVALID_PARAMETER, /*!< An invalid parameter was specified to a function. */
  RTAUDIO_INVALID_USE,       /*!< The function was called incorrectly. */
  RTAUDIO_DRIVER_ERROR,      /*!< A system driver error occurred. */
  RTAUDIO_SYSTEM_ERROR,      /*!< A system error occurred. */
  RTAUDIO_THREAD_ERROR       /*!< A thread error occurred. */
};

//! RtAudio error callback function prototype.
/*!
    \param type Type of error.
    \param errorText Error description.

    #RTAUDIO_DEVICE_DISCONNECT is reported once for a stream whose device
    is gone, after the stream was closed.  With CoreAudio, WASAPI, ALSA,
    PulseAudio, PipeWire and Jack, the callback then runs on a thread of
    its own, never on the audio thread.  It may open another stream, or
    destroy the RtAudio object.  If another thread destroys the object at
    that moment, it waits until the callback has returned, so the callback
    must not wait for that thread.
 */
typedef std::function<void(RtAudioErrorType type,
                           const std::string &errorText )>
  RtAudioErrorCallback;

// **************************************************************** //
//
// RtAudio class declaration.
//
// RtAudio is a "controller" used to select an available audio i/o
// interface.  It presents a common API for the user to call but all
// functionality is implemented by the class RtApi and its
// subclasses.  RtAudio creates an instance of an RtApi subclass
// based on the user's API choice.  If no choice is made, RtAudio
// attempts to make a "logical" API selection.
//
// **************************************************************** //

class RtApi;

class RTAUDIO_DLL_PUBLIC RtAudio
{
 public:

  //! Audio API specifier arguments.
  enum Api {
    UNSPECIFIED,    /*!< Search for a working compiled API. */
    MACOSX_CORE,    /*!< Macintosh OS-X Core Audio API. */
    LINUX_ALSA,     /*!< The Advanced Linux Sound Architecture API. */
    UNIX_JACK,      /*!< The Jack Low-Latency Audio Server API. */
    LINUX_PULSE,    /*!< The Linux PulseAudio API. */
    LINUX_OSS,      /*!< The Linux Open Sound System API. */
    LINUX_PIPE,     /*!< The Linux PipeWire API. */
    WINDOWS_ASIO,   /*!< The Steinberg Audio Stream I/O API. */
    WINDOWS_WASAPI, /*!< The Microsoft WASAPI API. */
    WINDOWS_DS,     /*!< The Microsoft DirectSound API. */
    RTAUDIO_DUMMY,  /*!< A compilable but non-functional API. */
#if defined(__EMSCRIPTEN__)
    WEB_AUDIO,      /*!< Web Audio API via Emscripten Wasm AudioWorklet. */
#endif
    NUM_APIS        /*!< Number of values in this enum. */
  };

  //! The times at which the system moves the buffers of one callback.
  /*!
    Each value is in nanoseconds and comes from the system. If the system
    or the API gives none, its "has" member is false and the value is 0.
    That is usual in the first callbacks after a start, and after an
    underrun.

    The clock is that of std::chrono::steady_clock, so that
    time_since_epoch() in nanoseconds can be compared with it, except with
    CoreAudio:

    - CoreAudio: AudioTimeStamp::mHostTime, which the system gives to the
      callback. The clock is mach_absolute_time() or CLOCK_UPTIME_RAW. It
      stands still while the computer sleeps, and steady_clock does not.
    - WASAPI: IAudioClock::GetPosition() for the output and
      IAudioCaptureClient::GetBuffer() for the input. A conversion of the
      sample rate by RtAudio is included. After an underrun this clock is
      wrong, because it counts a part of the silence, and the time is absent
      until the output has started again. RtAudio does that during the
      silence, only if getStreamTimestamps() was called before it, so call
      it from the first callback on. The silence gets longer by about a
      period of the device. If the silence is over too soon, or RtAudio
      cannot tell if there was any, the time is absent until the next
      underrun or start, or until the output has been only zeros for longer
      than the buffer of the device and two periods. With a duplex stream,
      what waits in RtAudio must be only zeros as well. RtAudio then starts
      the output again. No sound is cut, but this silence gets some
      milliseconds shorter or longer. The time is always absent if the
      buffer of the device is not longer than two periods. A virtual cable
      can have a delay that it does not report.
    - ALSA: snd_pcm_status(), with the time at which the pointer of the
      device was read last, and the frames between it and the application.
    - JACK: jack_get_cycle_times() and the latency of the ports, which
      depends on what they are connected to. If JACK uses another clock,
      the difference is measured in each callback, to about 1 us.
    - PulseAudio: pa_stream_get_timing_info(). The library asks the server
      from time to time, at least every 1.5 s, and the frames between
      follow from the sample rate. The server gives the time of day, which
      is converted. The values jump if the time of day is set, until the
      server is asked again.
    - PipeWire: pw_stream_get_time_n(), with the clock of the graph.
      Versions before 1.4 are up to 0.5 ms off if they convert the sample
      rate, because they do not say exactly how long that takes.
    - DirectSound, ASIO, OSS and Web Audio give no values.

    Frame i of a buffer has the time of the buffer plus i / rate. One value
    alone is not exact to a frame with every API, because the drivers and
    servers read the clock of the device at moments of their own. Examples
    from test machines, not limits, as the distance from the best line
    through 400 callbacks: CoreAudio 0.02 ms, JACK 0.1 ms, PulseAudio
    0.3 ms, ALSA 1.2 ms, WASAPI 0.8 ms. PipeWire computes its values, so
    they show none. The same sound at the output and the input of two
    streams differed by up to 2 ms with WASAPI and PulseAudio.

    To place an event on an exact frame, count the frames of the callbacks
    and fit a line, time against frame, through the values of many
    callbacks. An event at the time t belongs to the frame at which the
    line has the value t. Note that:

    - The values of the first second after a start can still move. Leave
      them out as soon as there are later ones.
    - The slope is not exactly 1 / sampleRate. The clock of a device is
      often some 10 ppm off, and 100 ppm are 1 ms after 10 seconds.
    - The count has a gap where the system has lost or added sound, and
      few APIs report that in the status of the callback. So compare each
      value with the line. Begin a new line after an absent value, a status
      that is not 0, or another start, and when several values in a row are
      much further from the line than the ones before, all to one side.
    - An average removes only what changes. A latency that the system does
      not know, as that of a converter or a virtual cable, stays, and so
      does sound that is lost outside of what the system counts.
  */
  struct StreamTimestamps {
    bool hasOutputTime{false};        /*!< true if outputTime is valid. */
    unsigned long long outputTime{0}; /*!< When the first frame of the output buffer is played. With CoreAudio the latency of the device itself comes after that; the others include what the system knows of it. */
    bool hasInputTime{false};         /*!< true if inputTime is valid. */
    unsigned long long inputTime{0};  /*!< When the first frame of the input buffer was recorded. With CoreAudio the latency of the device itself came before that; the others include what the system knows of it. */
  };

  //! The public device information structure for returning queried values.
  /*!
    The \c ID member is a number that is only valid for one instance of
    RtAudio.  The \c uid member is the identifier that the system itself
    uses, so that an application can save it and find the same device
    later: after a restart, and after the device was unplugged and
    plugged in again.  It is only comparable within one API:

    - CoreAudio: the device UID.
    - WASAPI: the endpoint ID string (the input and the output of one
      device are two endpoints).
    - ALSA: the name of the PCM, with the ID of the card and not its number.
    - PulseAudio: the name of the sink, or of the source for a device
      without output.
    - PipeWire: the name of the node (\c node.name). A card has one for each
      of its outputs and inputs, and each of them is a device here.
    - Jack: the name of the client that has the ports.
    - ASIO: the class ID of the driver.
    - All others: empty, which means that there is no such identifier.
  */
  struct DeviceInfo {
    unsigned int ID{};              /*!< Device ID used to specify a device to RtAudio. */
    std::string name;               /*!< Character string device name. */
    unsigned int outputChannels{};  /*!< Maximum output channels supported by device. */
    unsigned int inputChannels{};   /*!< Maximum input channels supported by device. */
    unsigned int duplexChannels{};  /*!< Maximum simultaneous input/output channels supported by device. */
    bool isDefaultOutput{false};         /*!< true if this is the default output device. */
    bool isDefaultInput{false};          /*!< true if this is the default input device. */
    std::vector<unsigned int> sampleRates; /*!< Supported sample rates (queried from list of standard rates). */
    unsigned int currentSampleRate{};   /*!< Current sample rate, system sample rate as currently configured. */
    unsigned int preferredSampleRate{}; /*!< Preferred sample rate, e.g. for WASAPI the system sample rate. */
    RtAudioFormat nativeFormats{};  /*!< Bit mask of supported data formats. */
    std::string uid;                /*!< Identifier that the system gives to the device, in UTF-8 (empty if it gives none). */
  };

  //! The structure for specifying input or output stream parameters.
  struct StreamParameters {
    //std::string deviceName{};     /*!< Device name from device list. */
    unsigned int deviceId{};     /*!< Device id as provided by getDeviceIds(). */
    unsigned int nChannels{};    /*!< Number of channels. */
    unsigned int firstChannel{}; /*!< First channel index on device (default = 0). */
  };

  //! The structure for specifying stream options.
  /*!
    The following flags can be OR'ed together to allow a client to
    make changes to the default stream behavior:

    - \e RTAUDIO_NONINTERLEAVED:    Use non-interleaved buffers (default = interleaved).
    - \e RTAUDIO_MINIMIZE_LATENCY:  Attempt to set stream parameters for lowest possible latency.
    - \e RTAUDIO_HOG_DEVICE:        Attempt grab device for exclusive use.
    - \e RTAUDIO_SCHEDULE_REALTIME: Attempt to select realtime scheduling for callback thread.
    - \e RTAUDIO_ALSA_USE_DEFAULT:  Use the "default" PCM device (ALSA only).

    By default, RtAudio streams pass and receive audio data from the
    client in an interleaved format.  By passing the
    RTAUDIO_NONINTERLEAVED flag to the openStream() function, audio
    data will instead be presented in non-interleaved buffers.  In
    this case, each buffer argument in the RtAudioCallback function
    will point to a single array of data, with \c nFrames samples for
    each channel concatenated back-to-back.  For example, the first
    sample of data for the second channel would be located at index \c
    nFrames (assuming the \c buffer pointer was recast to the correct
    data type for the stream).

    Certain audio APIs offer a number of parameters that influence the
    I/O latency of a stream.  By default, RtAudio will attempt to set
    these parameters internally for robust (glitch-free) performance
    (though some APIs, like Windows DirectSound, make this difficult).
    By passing the RTAUDIO_MINIMIZE_LATENCY flag to the openStream()
    function, internal stream settings will be influenced in an attempt
    to minimize stream latency, though possibly at the expense of stream
    performance.

    If the RTAUDIO_HOG_DEVICE flag is set, RtAudio will attempt to
    open the input and/or output stream device(s) for exclusive use.
    Note that this is not possible with all supported audio APIs.
    With CoreAudio, the whole process gets the device.  It is given
    back when the last stream with this flag closes, except if the
    application had taken it by itself.  Two copies of RtAudio in one
    process do not know of each other: the copy that took the device
    first also gives it back.

    If the RTAUDIO_SCHEDULE_REALTIME flag is set, RtAudio will attempt 
    to select realtime scheduling (round-robin) for the callback thread.
    The \c priority parameter will only be used if the RTAUDIO_SCHEDULE_REALTIME
    flag is set. It defines the thread's realtime priority.

    If the RTAUDIO_ALSA_USE_DEFAULT flag is set, RtAudio will attempt to
    open the "default" PCM device when using the ALSA API. Note that this
    will override any specified input or output device id.

    The \c numberOfBuffers parameter can be used to control stream
    latency in the Windows DirectSound, Linux OSS, and Linux Alsa APIs
    only.  A value of two is usually the smallest allowed.  Larger
    numbers can potentially result in more robust stream performance,
    though likely at the cost of stream latency.  The value set by the
    user is replaced during execution of the RtAudio::openStream()
    function by the value actually used by the system.

    The \c streamName parameter can be used to set the client name
    when using the Jack API or the application name when using the
    Pulse API.  By default, the Jack client name is set to RtApiJack.
    However, if you wish to create multiple instances of RtAudio with
    Jack, each instance must have a unique client name. The default
    Pulse application name is set to "RtAudio."
  */
  struct StreamOptions {
    RtAudioStreamFlags flags{};      /*!< A bit-mask of stream flags (RTAUDIO_NONINTERLEAVED, RTAUDIO_MINIMIZE_LATENCY, RTAUDIO_HOG_DEVICE, RTAUDIO_ALSA_USE_DEFAULT). */
    unsigned int numberOfBuffers{};  /*!< Number of stream buffers. */
    std::string streamName;        /*!< A stream name (currently used only in Jack). */
    int priority{};                  /*!< Scheduling priority of callback thread (only used with flag RTAUDIO_SCHEDULE_REALTIME). */
  };

  //! A static function to determine the current RtAudio version.
  static std::string getVersion( void );

  //! A static function to determine the available compiled audio APIs.
  /*!
    The values returned in the std::vector can be compared against
    the enumerated list values.  Note that there can be more than one
    API compiled for certain operating systems.
  */
  static void getCompiledApi( std::vector<RtAudio::Api> &apis );

  //! Return the name of a specified compiled audio API.
  /*!
    This obtains a short lower-case name used for identification purposes.
    This value is guaranteed to remain identical across library versions.
    If the API is unknown, this function will return the empty string.
  */
  static std::string getApiName( RtAudio::Api api );

  //! Return the display name of a specified compiled audio API.
  /*!
    This obtains a long name used for display purposes.
    If the API is unknown, this function will return the empty string.
  */
  static std::string getApiDisplayName( RtAudio::Api api );

  //! Return the compiled audio API having the given name.
  /*!
    A case insensitive comparison will check the specified name
    against the list of compiled APIs, and return the one that
    matches. On failure, the function returns UNSPECIFIED.
  */
  static RtAudio::Api getCompiledApiByName( const std::string &name );

  //! Return the compiled audio API having the given display name.
  /*!
    A case sensitive comparison will check the specified display name
    against the list of compiled APIs, and return the one that
    matches. On failure, the function returns UNSPECIFIED.
  */
  static RtAudio::Api getCompiledApiByDisplayName( const std::string &name );

  //! The class constructor.
  /*!
    The constructor attempts to create an RtApi instance.

    If an API argument is specified but that API has not been
    compiled, a warning is issued and an instance of an available API
    is created. If no compiled API is found, the routine will abort
    (though this should be impossible because RtDummy is the default
    if no API-specific preprocessor definition is provided to the
    compiler). If no API argument is specified and multiple API
    support has been compiled, the default order of use is JACK, ALSA,
    OSS (Linux systems) and ASIO, DS (Windows systems).

    An optional errorCallback function can be specified to
    subsequently receive warning and error messages.
  */
  RtAudio( RtAudio::Api api=UNSPECIFIED, RtAudioErrorCallback&& errorCallback=0 );

  //! A class constructor with flags for the instance.
  /*!
    Like the other constructor.  A plug-in or a library passes
    RTAUDIO_NO_GLOBAL_CHANGES (see \ref RtAudioInstanceFlags).
  */
  RtAudio( RtAudio::Api api, RtAudioErrorCallback&& errorCallback, RtAudioInstanceFlags flags );

  //! The destructor.
  /*!
    If a stream is running or open, it will be stopped and closed
    automatically.
  */
  ~RtAudio() { }

  //! Returns the audio API specifier for the current instance of RtAudio.
  RtAudio::Api getCurrentApi( void );

  //! A public function that queries for the number of audio devices available.
  /*!
    This function performs a system query of available devices each
    time it is called, thus supporting devices (dis)connected \e after
    instantiation. If a system error occurs during processing, a
    warning will be issued.
  */
  unsigned int getDeviceCount( void );

  //! A public function that returns a vector of audio device IDs.
  /*!
    The ID values returned by this function are used internally by
    RtAudio to identify a given device. The values themselves are
    arbitrary and do not correspond to device IDs used by the
    underlying API (nor are they index values). This function performs
    a system query of available devices each time it is called, thus
    supporting devices (dis)connected \e after instantiation. If no
    devices are available, the vector size will be zero. If a system
    error occurs during processing, a warning will be issued.
  */
  std::vector<unsigned int> getDeviceIds( void );

  //! A public function that returns a vector of audio device names.
  /*!
    This function performs a system query of available devices each
    time it is called, thus supporting devices (dis)connected \e after
    instantiation. If no devices are available, the vector size will
    be zero. If a system error occurs during processing, a warning will be issued.
  */
  std::vector<std::string> getDeviceNames( void );

  //! Return an RtAudio::DeviceInfo structure for a specified device ID.
  /*!
    Any device ID returned by getDeviceIds() is valid, unless it has
    been removed between the call to getDevceIds() and this
    function. If an invalid argument is provided, an
    RTAUDIO_INVALID_USE will be passed to the user-provided
    errorCallback function (or otherwise printed to stderr) and all
    members of the returned RtAudio::DeviceInfo structure will be
    initialized to default, invalid values (ID = 0, empty name, ...).
    If the specified device is the current default input or output
    device, the corresponding "isDefault" member will have a value of
    "true".
  */
  RtAudio::DeviceInfo getDeviceInfo( unsigned int deviceId );

  //! A function that returns the ID of the default output device.
  /*!
    If the underlying audio API does not provide a "default device",
    the first probed output device ID will be returned. If no devices
    are available, the return value will be 0 (which is an invalid
    device identifier).
  */
  unsigned int getDefaultOutputDevice( void );

  //! A function that returns the ID of the default input device.
  /*!
    If the underlying audio API does not provide a "default device",
    the first probed input device ID will be returned. If no devices
    are available, the return value will be 0 (which is an invalid
    device identifier).
  */
  unsigned int getDefaultInputDevice( void );

  //! A public function for opening a stream with the specified parameters.
  /*!
    An RTAUDIO_SYSTEM_ERROR is returned if a stream cannot be
    opened with the specified parameters or an error occurs during
    processing.  An RTAUDIO_INVALID_USE is returned if a stream
    is already open or any invalid stream parameters are specified.

    \param outputParameters Specifies output stream parameters to use
           when opening a stream, including a device ID, number of channels,
           and starting channel number.  For input-only streams, this
           argument should be NULL.  The device ID is a value returned by
           getDeviceIds().
    \param inputParameters Specifies input stream parameters to use
           when opening a stream, including a device ID, number of channels,
           and starting channel number.  For output-only streams, this
           argument should be NULL.  The device ID is a value returned by
           getDeviceIds().
    \param format An RtAudioFormat specifying the desired sample data format.
    \param sampleRate The desired sample rate (sample frames per second).
    \param bufferFrames A pointer to a value indicating the desired
           internal buffer size in sample frames.  The actual value
           used by the device is returned via the same pointer.  A
           value of zero can be specified, in which case the lowest
           allowable value is determined.
    \param callback A client-defined function that will be invoked
           when input data is available and/or output data is needed.
    \param userData An optional pointer to data that can be accessed
           from within the callback function.
    \param options An optional pointer to a structure containing various
           global stream options, including a list of OR'ed RtAudioStreamFlags
           and a suggested number of stream buffers that can be used to 
           control stream latency.  More buffers typically result in more
           robust performance, though at a cost of greater latency.  If a
           value of zero is specified, a system-specific median value is
           chosen.  If the RTAUDIO_MINIMIZE_LATENCY flag bit is set, the
           lowest allowable value is used.  The actual value used is
           returned via the structure argument.  The parameter is API dependent.

    If the input and the output are two devices with clocks of their own,
    one of them is always a little faster.  RtAudio does not correct that,
    so the sound of a duplex stream breaks after a while.  At 48000 Hz and
    50 ppm of difference, one buffer of 256 frames is too much or missing
    every 107 seconds.  To avoid it, use one device for both directions,
    devices that share a clock, or two streams and a conversion of the
    sample rate between them.  What happens otherwise, with examples
    measured at 48000 Hz with 256 frames:

    - ALSA: if the input is slower, the output is too late after a while.  If
      it is faster, it is heard later and later, until the buffers of both
      devices are full.  Then the stream begins again once, with a gap of two
      or three buffers, and the next callback gets a status.  Until the next
      gap the sound is whole.  With 1000 ppm there was a gap about every 3
      seconds if the input was slower, and every 25 seconds if it was faster;
      with 100 ppm, about every 30 and every 250 seconds.  If the output is too late sooner
      than 2000 ppm could make it, or again and again for another reason
      than single slow callbacks, the stream begins again with one more
      buffer of silence, as far as the device has room, and the latency is
      longer by that.  A device with two buffers has no room for it.
      Through the software mixers dmix and dsnoop this can also happen with
      one clock, mostly in the first seconds: some short gaps, each with a
      status, until there is enough silence.
    - PulseAudio: if the input is slower, the output runs empty at times. It
      had one gap of 105 ms in 40 seconds with 1000 ppm.  If the input is
      faster, it is heard later until the buffer of RtAudio is full, and then
      some of it is left out: about 100 frames every 2 seconds with 1000 ppm.
      The next callback gets a status each time.
    - WASAPI: if the input is slower, the output runs empty at times and
      begins again: 7 gaps of about 20 ms in 120 seconds with 1000 ppm, and 3
      with 300 ppm.  If it is faster, it is heard later until all buffers are
      full, and then some of it is lost: 8 times in 120 seconds with 1000 ppm.
      The callback gets a status each time.
    - CoreAudio: each time that the clocks differ by one buffer, the callback
      gets a buffer of silence if the input is slower, or one buffer of the
      input is left out if it is faster.  With 1000 ppm that is every 5
      seconds, and with 100 ppm every 53 seconds.  That callback gets a status.
    - PipeWire: the server converts the sample rate of one device to the clock
      of the other.  With 100 ppm in either direction nothing was lost in 37
      seconds.  With 500 ppm and more, which real devices do not have, some
      input was lost.
    - JACK: all ports have the clock of the server.
    - DirectSound was not measured, and does not correct it either.
    - OSS does not correct it either, and it is not known when it gives a
      status: it does so only if reading or writing fails, which need not
      happen when the sound has a gap.  On FreeBSD 15.0, RtAudio found no OSS
      device, so this could not be measured.
  */
  RtAudioErrorType openStream( RtAudio::StreamParameters *outputParameters,
                               RtAudio::StreamParameters *inputParameters,
                               RtAudioFormat format, unsigned int sampleRate,
                               unsigned int *bufferFrames, RtAudioCallback callback,
                               void *userData = NULL, RtAudio::StreamOptions *options = NULL );

  //! A function that closes a stream and frees any associated stream memory.
  /*!
    If a stream is not open, an RTAUDIO_WARNING will be passed to the
    user-provided errorCallback function (or otherwise printed to
    stderr).  The audio callback should not call this function.  With
    WASAPI, JACK, ALSA, PulseAudio and PipeWire it then does nothing and gives
    an RTAUDIO_WARNING.  With ASIO it waits one second at most for a callback
    that still runs: see waitForCallbackEnd().
  */
  void closeStream( void );

  //! A function that starts a stream.
  /*!
    An RTAUDIO_SYSTEM_ERROR is returned if an error occurs during
    processing. An RTAUDIO_WARNING is returned if a stream is not open
    or is already running. An RTAUDIO_DEVICE_DISCONNECT is returned if
    the device of the stream is gone, but not every API knows that here.
  */
  RtAudioErrorType startStream( void );

  //! Stop a stream, allowing any samples remaining in the output queue to be played.
  /*!
    An RTAUDIO_SYSTEM_ERROR is returned if an error occurs during
    processing.  An RTAUDIO_WARNING is returned if a stream is not
    open or is already stopped.
    The callback can still run when this function returns: see
    waitForCallbackEnd().
  */
  RtAudioErrorType stopStream( void );

  //! Stop a stream, discarding any samples remaining in the input/output queue.
  /*!
    An RTAUDIO_SYSTEM_ERROR is returned if an error occurs during
    processing.  An RTAUDIO_WARNING is returned if a stream is not
    open or is already stopped.
    The callback can still run when this function returns: see
    waitForCallbackEnd().
  */
  RtAudioErrorType abortStream( void );

  //! Waits after a stop until the audio callback no longer runs, but not longer than the given time.
  /*!
    With ALSA, PulseAudio, DirectSound and OSS, the callback can still run when
    stopStream() or abortStream() has returned.  After a quick start, its block
    and its result can become a part of the new run.  An application that frees
    or changes what its callback uses, or that starts the stream again, calls
    this function after the stop and from the same thread:

    \code
    audio.stopStream();
    if ( audio.waitForCallbackEnd( 200 ) ) audio.startStream();
    \endcode

    It returns true when no callback of the run that was stopped is running, and
    none can begin before the next start.  It returns false
    - when the time has passed, for example because the callback does not return.
      Then the callback can still run: do not free what it uses, and do not start
      the stream.  closeStream() and the destructor wait for it without a limit,
      except with ASIO (see below);
    - when the stream runs, because nobody has stopped it, or because another
      thread has started it again before this call;
    - at once in an audio callback, also in that of another stream (that of
      another stream is not known with Web Audio).

    The limit is that of this function only.  With CoreAudio, JACK, WASAPI,
    PipeWire and Web Audio, the stop itself waits for the callback, and with
    DirectSound stopStream() does for a stream with an output, but abortStream()
    does not.

    The function takes no lock.  Other threads can use the stream while it
    waits, but the RtAudio object must exist until it has returned.  If another
    thread starts the stream meanwhile, the answer is about the run before.  It
    looks once in each millisecond, or as often as the system can, and at least
    once.  The audio thread can be about to see the stop at that moment, so with
    a time of 0 the answer can be false although no callback comes any more.

    When the callback ends the stream with its result, isStreamRunning() returns
    false a little before all of that is done.  So call this function then as
    well, before the next start.

    With ASIO the function was only run with a stand-in for a driver.  It knows
    the callback of the application, but not what the driver still does after
    the stop.  There, closeStream() and the destructor wait one second at most
    for a callback that still runs after the driver has stopped.  After that
    they unload the driver and free the buffers, and the destructor the object,
    although the callback still uses them.  So if your callback can take longer,
    call stopStream() and this function first, and close or destroy the stream
    only when it has returned true.  That is not for the end of a process, where
    Windows can have ended the thread of the callback.  After a callback that
    has ended the stream they also wait for the thread that stops the driver, and
    for as long as the driver needs.  The limit of one second for the callback
    was tested with the stand-in too, and not with a real driver.
  */
  bool waitForCallbackEnd( unsigned int milliseconds );

  //! Retrieve the error message corresponding to the last error or warning condition.
  /*!
    This function can be used to get a detailed error message when a
    non-zero RtAudioErrorType is returned by a function. This is the
    same message sent to the user-provided errorCallback function.

    The returned string never changes, and exists as long as this
    object. So any thread can read it at any time, but call this
    function again after each error: a reference that was kept has the
    old message.

    Do not call it in an audio callback or in an error callback that
    runs on the audio thread. It allocates memory and can wait there. The
    error callback has the message as its argument, and always gets it.
    If another thread has an error at the same moment, a message of the
    audio thread can be missing here.
  */
  const std::string &getErrorText(void);

  //! Returns true if a stream is open and false if not.
  bool isStreamOpen( void ) const;

  //! Returns true if the stream is running and false if it is stopped or not open.
  bool isStreamRunning( void ) const;

  //! Returns the number of seconds of processed data since the stream was started.
  /*!
    The stream time is calculated from the number of sample frames
    processed by the underlying audio system, which will increment by
    units of the audio buffer size. It is not an absolute running
    time. If a stream is not open, the returned value may not be
    valid.
  */
  double getStreamTime( void );

  //! Set the stream time to a time in seconds greater than or equal to 0.0.
  void setStreamTime( double time );

  //! Returns the internal stream latency in sample frames.
  /*!
    The stream latency refers to delay in audio input and/or output
    caused by internal buffering by the audio system and/or hardware.
    For duplex streams, the returned value will represent the sum of
    the input and output latencies.  If a stream is not open, the
    returned value will be invalid.  If the API does not report
    latency, the return value will be zero.

    With CoreAudio, the latency of each direction is the sum of the
    buffer, the safety offset, the device latency and the stream latency.
    It is read when the stream is opened and again when it is started.

    With WASAPI, a duplex stream reports the frames that wait between the
    input and the output, and what WASAPI says about the devices, which can
    be nothing.  It is zero until the output begins.  So much waits that the
    output has no gap when one period of the input is left out and comes
    together with the next one: one period of the output and 2 ms for the
    error of the timers, two periods of the input, and the part of a buffer
    that cannot be given to the callback yet.  With periods
    of 10 ms at 48 kHz, that are 32 ms, and 5 ms more for a buffer of 256
    frames.  When the output has run empty, because a callback took too long,
    it begins again, maybe with another latency.  The few frames that a
    change of the sample rate keeps back are not included.  An output or an
    input alone reports zero.

    With ALSA, a duplex stream writes the output of a callback before it
    reads the next input, with one buffer of silence before the first one. So
    the input is heard two buffers later, and up to half a buffer more if the
    two devices do not start together.  If a plug-in gives two buffers of the
    input at once, or if the output of such devices would be only just in
    time, it is one buffer more.  Devices that do not start together give five
    buffers of input before the first callback, to find that out.
    What a plug-in keeps back is not included: dsnoop gives its input only at
    the end of its own periods, which can be more than one of them later.
    getStreamTimestamps() has this time.

    With JACK, it is the latency of the ports, which includes a period of the
    server for each direction.  If the server gets another buffer size while
    the stream is open, the stream keeps its own.  What has to wait for a full
    buffer then is included.

    With PipeWire, a duplex stream reports what the server says about both
    directions and what waits between them.  PipeWire can call the two
    directions in any order, so one cycle of the server is kept in reserve, and
    not less than the largest power of two in the buffer size that the stream
    has asked for, which the server counts in its own sample rate.  When an
    input is lost, silence takes its place, if the reserve holds four to 200
    cycles: it takes that long to tell it from one that is late.  Otherwise
    less waits from then on.  Silence also goes in when fewer frames wait than
    a cycle takes, because an input did not come, or came late, or because the
    server makes longer cycles than before.  Then the whole reserve is filled
    again, and it stays as large until the next silence or start, also when the
    cycles get shorter.  When the output misses a cycle, one more waits from
    then on.  When more than two cycles too much wait, each not shorter than
    that size, they are left out.  That is counted from the reserve, which
    longer cycles make larger only by what really waits.  So the latency can
    stay higher after a change of the cycle length, until frames are left out
    or the stream starts again, and the value that is reported here is the real
    one then.  The sound fades into silence and back in up to 5 ms.  The part
    of the input is zero until the first input comes.
  */
  long getStreamLatency( void );

  //! Returns the output part of getStreamLatency(), or zero if there is none.
  long getStreamOutputLatency( void );

  //! Returns the input part of getStreamLatency(), or zero if there is none.
  long getStreamInputLatency( void );

  //! Returns the times of the buffers of the current callback.
  /*!
    To be called from within the callback function, on its thread.  All
    values are absent if it is called from elsewhere.  The system is only
    asked in the first call of each callback.  The function does not wait
    or allocate.  With PulseAudio it takes the lock of the library for a
    moment.
  */
  RtAudio::StreamTimestamps getStreamTimestamps( void ) const;

  //! Returns actual sample rate in use by the (open) stream.
  /*!
    On some systems, the sample rate used may be slightly different
    than that specified in the stream parameters.  If a stream is not
    open, a value of zero is returned.
  */
  unsigned int getStreamSampleRate( void );

  //! Set a client-defined function that will be invoked when an error or warning occurs.
  /*!
    An error on the audio thread calls it on that thread. RtAudio
    allocates no memory for it there, and a message of more than 500
    characters is cut. Without such a function the message is written to
    std::cerr, also on the audio thread, which can wait for that. Another
    thread can call this function at any
    moment. A call that has already begun then goes on with the old
    function, which is freed later: by the next call of this function, or
    with this object.
  */
  void setErrorCallback( RtAudioErrorCallback errorCallback );

  //! Specify whether warning messages should be output or not.
  /*!
    The default behaviour is for warning messages to be output,
    either to a client-defined error callback function (if specified)
    or to stderr.
  */
  void showWarnings( bool value = true );

 protected:

  void openRtApi( RtAudio::Api api, const RtAudioErrorCallback& errorCallback = nullptr, RtAudioInstanceFlags flags = 0 );
  std::shared_ptr<RtApi> rtapi_;
};

} // namespace audio
} // namespace rt

// Operating system dependent thread functionality.
#if defined(_MSC_VER)

  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <windows.h>
  #include <process.h>
  #include <stdint.h>

namespace rt {
namespace audio {
  typedef uintptr_t ThreadHandle;
  typedef CRITICAL_SECTION StreamMutex;
} // namespace audio
} // namespace rt

#else

  // Using pthread library for various flavors of unix.
  #include <pthread.h>

namespace rt {
namespace audio {
  typedef pthread_t ThreadHandle;
  typedef pthread_mutex_t StreamMutex;
} // namespace audio
} // namespace rt

#endif

// Setup for "dummy" behavior if no apis specified.
#if !(defined(__WINDOWS_DS__) || defined(__WINDOWS_ASIO__) || defined(__WINDOWS_WASAPI__) \
      || defined(__LINUX_ALSA__) || defined(__LINUX_PULSE__) || defined(__UNIX_JACK__) \
      || defined(__LINUX_OSS__) || defined(__LINUX_PIPE__) || defined(__MACOSX_CORE__))

  #define __RTAUDIO_DUMMY__

#endif

namespace rt {
namespace audio {

// Tells the callback thread to go on. An atomic flag that can be copied,
// because CallbackInfo is.
struct RunningFlag {
  std::atomic<bool> value;
  RunningFlag( bool running = false ) : value( running ) {}
  RunningFlag( const RunningFlag &other ) : value( other.value.load() ) {}
  RunningFlag &operator=( const RunningFlag &other ) { value = other.value.load(); return *this; }
  RunningFlag &operator=( bool running ) { value = running; return *this; }
  operator bool() const { return value; }
};

// This global structure type is used to pass callback information
// between the private RtAudio stream structure and global callback
// handling functions.
struct CallbackInfo {
  void *object{};    // Used as a "this" pointer.
  ThreadHandle thread{};
  RtAudioCallback callback{};
  void *userData{};
  void *apiInfo{};   // void pointer for API specific callback information
  RunningFlag isRunning{};
  bool doRealtime{false};
  int priority{};
  bool deviceDisconnected{false};
};

// **************************************************************** //
//
// RtApi class declaration.
//
// Subclasses of RtApi contain all API- and OS-specific code necessary
// to fully implement the RtAudio API.
//
// Note that RtApi is an abstract base class and cannot be
// explicitly instantiated.  The class RtAudio will create an
// instance of an RtApi subclass (RtApiOss, RtApiAlsa,
// RtApiJack, RtApiCore, RtApiDs, or RtApiAsio).
//
// **************************************************************** //

#pragma pack(push, 1)
class S24 {

 protected:
  unsigned char c3[4];

 public:
  S24() {}

  S24& operator = ( const int& i ) {
    c3[0] = (unsigned char)(i & 0x000000ff);
    c3[1] = (unsigned char)((i & 0x0000ff00) >> 8);
    c3[2] = (unsigned char)((i & 0x00ff0000) >> 16);
    return *this;
  }

  S24( const double& d ) { *this = (int) d; }
  S24( const float& f ) { *this = (int) f; }
  S24( const signed short& s ) { *this = (int) s; }
  S24( const char& c ) { *this = (int) c; }

  int asInt() {
    int i = c3[0] | (c3[1] << 8) | (c3[2] << 16);
    if (i & 0x800000) i |= ~0xffffff;
    return i;
  }
};
#pragma pack(pop)

} // namespace audio
} // namespace rt

#if defined( HAVE_GETTIMEOFDAY )
  #include <sys/time.h>
#endif

#include <sstream>

namespace rt {
namespace audio {

class RTAUDIO_DLL_PUBLIC RtApi
{
public:

  RtApi();
  virtual ~RtApi();
  virtual RtAudio::Api getCurrentApi( void ) = 0;
  unsigned int getDeviceCount( void );
  std::vector<unsigned int> getDeviceIds( void );
  std::vector<std::string> getDeviceNames( void );
  RtAudio::DeviceInfo getDeviceInfo( unsigned int deviceId );
  virtual unsigned int getDefaultInputDevice( void );
  virtual unsigned int getDefaultOutputDevice( void );
  RtAudioErrorType openStream( RtAudio::StreamParameters *outputParameters,
                                 RtAudio::StreamParameters *inputParameters,
                                 RtAudioFormat format, unsigned int sampleRate,
                                 unsigned int *bufferFrames, RtAudioCallback callback,
                                 void *userData, RtAudio::StreamOptions *options );
  virtual void closeStream( void );
  virtual RtAudioErrorType startStream( void ) = 0;
  virtual RtAudioErrorType stopStream( void ) = 0;
  virtual RtAudioErrorType abortStream( void ) = 0;
  bool waitForCallbackEnd( unsigned int milliseconds );
  const std::string &getErrorText(void) const;
  long getStreamLatency( void );
  long getStreamOutputLatency( void ) const { return ( stream_.mode == OUTPUT || stream_.mode == DUPLEX ) ? (long) stream_.latency[0] : 0; }
  long getStreamInputLatency( void ) const { return ( stream_.mode == INPUT || stream_.mode == DUPLEX ) ? (long) stream_.latency[1] : 0; }
  virtual RtAudio::StreamTimestamps getStreamTimestamps( void ) const { return RtAudio::StreamTimestamps(); }
  unsigned int getStreamSampleRate( void );
  virtual double getStreamTime( void ) const { return stream_.streamTime; }
  virtual void setStreamTime( double time );
  bool isStreamOpen( void ) const { return stream_.state != STREAM_CLOSED; }
  bool isStreamRunning( void ) const { return stream_.state == STREAM_RUNNING; }
  void setErrorCallback( RtAudioErrorCallback errorCallback );
  void showWarnings( bool value ) { showWarnings_ = value; }


protected:

  struct StreamGuard;
  class StreamLock;
  class CallbackScope;
  class RunScope;
  class TimesScope;
  struct ErrorTexts;

  // The message that this thread prepares, in parts. No other thread uses it.
  // On the audio thread it has reserved memory, and what is too long is cut.
  class ErrorStream {
  public:
    explicit ErrorStream( ErrorTexts &texts ) : texts_( texts ) {}
    ErrorStream &operator<<( const char *text );
    ErrorStream &operator<<( const std::string &text );
    ErrorStream &operator<<( int number ) { return *this << (long long) number; }
    ErrorStream &operator<<( unsigned int number ) { return *this << (long long) number; }
    ErrorStream &operator<<( long long number );
    const std::string &str() const;

  private:
    ErrorTexts &texts_;
  };

  // The message of this thread, until error() has reported it. Each new one is
  // also kept for getErrorText().
  class ErrorText {
  public:
    explicit ErrorText( ErrorTexts &texts ) : texts_( texts ) {}
    ErrorText &operator=( const char *text );
    ErrorText &operator=( const std::string &text );
    operator const std::string &() const;
    bool empty() const;
    void clear(); // also the stream. For a message that error() does not get.

  private:
    ErrorTexts &texts_;
  };

  static const unsigned int MAX_SAMPLE_RATES;
  static const unsigned int SAMPLE_RATES[];

  enum { FAILURE, SUCCESS };

  enum StreamState {
    STREAM_STOPPED,
    STREAM_STOPPING,
    STREAM_RUNNING,
    STREAM_CLOSED = -50
  };

  enum StreamMode {
    OUTPUT,
    INPUT,
    DUPLEX,
    UNINITIALIZED = -75
  };

  // A protected structure used for buffer conversion.
  struct ConvertInfo {
    int channels;
    int inJump, outJump;
    RtAudioFormat inFormat, outFormat;
    std::vector<int> inOffset;
    std::vector<int> outOffset;
  };

  // A protected structure for audio streams.
  struct RtApiStream {
    unsigned int deviceId[2];  // Playback and record, respectively.
    void *apiHandle;           // void pointer for API specific stream handle information
    StreamMode mode;           // OUTPUT, INPUT, or DUPLEX.
    std::atomic<StreamState> state; // STOPPED, RUNNING, or CLOSED (read by the audio thread and by isStreamRunning())
    char *userBuffer[2];       // Playback and record, respectively.
    char *deviceBuffer;
    bool doConvertBuffer[2];   // Playback and record, respectively.
    bool userInterleaved;
    bool deviceInterleaved[2]; // Playback and record, respectively.
    bool doByteSwap[2];        // Playback and record, respectively.
    unsigned int sampleRate;
    unsigned int bufferSize;
    unsigned int nBuffers;
    unsigned int nUserChannels[2];    // Playback and record, respectively.
    unsigned int nDeviceChannels[2];  // Playback and record channels, respectively.
    unsigned int channelOffset[2];    // Playback and record, respectively.
    std::atomic<unsigned long> latency[2]; // Playback and record, respectively (written by the audio thread, read by any).
    RtAudioFormat userFormat;
    RtAudioFormat deviceFormat[2];    // Playback and record, respectively.
    StreamMutex mutex;
    CallbackInfo callbackInfo;
    ConvertInfo convertInfo[2];
    double streamTime;         // Number of elapsed seconds since the stream started.

#if defined(HAVE_GETTIMEOFDAY)
    struct timeval lastTickTimestamp;
#endif

    RtApiStream()
    :apiHandle(0), deviceBuffer(0) {} // { device[0] = std::string(); device[1] = std::string(); }
  };

  typedef S24 Int24;
  typedef signed short Int16;
  typedef signed int Int32;
  typedef float Float32;
  typedef double Float64;

  std::shared_ptr<ErrorTexts> errorTexts_;
  ErrorStream errorStream_;
  ErrorText errorText_;
  std::atomic<bool> showWarnings_;
  std::vector<RtAudio::DeviceInfo> deviceList_;
  unsigned int currentDeviceId_;
  RtApiStream stream_;
  std::shared_ptr<StreamGuard> guard_; // shared with the threads that can close the stream of a lost device
  bool usesWorker_ = false;  // the backend needs the worker thread of the guard

  /*!
    Protected, api-specific method that attempts to probe all device
    capabilities in a system. The function will not re-probe devices
    that were previously found and probed. This function MUST be
    implemented by all subclasses.  If an error is encountered during
    the probe, a "warning" message may be reported and the internal
    list of devices may be incomplete.
  */
  virtual void probeDevices( void );
  
  /*!
    Protected, api-specific method that attempts to open a device
    with the given parameters.  This function MUST be implemented by
    all subclasses.  If an error is encountered during the probe, a
    "warning" message is reported and FAILURE is returned. A
    successful probe is indicated by a return value of SUCCESS.
  */
  virtual bool probeDeviceOpen( unsigned int deviceId, StreamMode mode, unsigned int channels,
                                unsigned int firstChannel, unsigned int sampleRate,
                                RtAudioFormat format, unsigned int *bufferSize,
                                RtAudio::StreamOptions *options );

  //! Protected common methods to close the stream of a lost device and report RTAUDIO_DEVICE_DISCONNECT.
  void detachGuard( void );
  bool startWorker( void );
  static void runWorker( std::shared_ptr<StreamGuard> guard );
  static void reportLostDevice( std::shared_ptr<StreamGuard> guard, unsigned long stream );
  static void closeLostStream( StreamGuard &guard, unsigned long stream );
  void stopFromCallback( void );

  //! Protected common method that closes what is open after a failed probeDeviceOpen().
  RtAudioErrorType openFailed( void );

  //! A protected function used to increment the stream time.
  void tickStreamTime( void );

  //! Protected common method to clear an RtApiStream structure.
  void clearStreamInfo();

  //! Protected common error method to allow global control over error handling.
  RtAudioErrorType error( RtAudioErrorType type );

  /*!
    Protected method used to perform format, channel number, and/or interleaving
    conversions between the user and device buffers.
  */
  void convertBuffer( char *outBuffer, char *inBuffer, ConvertInfo &info );

  //! Protected common method used to perform byte-swapping on buffers.
  void byteSwapBuffer( char *buffer, unsigned int samples, RtAudioFormat format );

  //! Protected common method that returns the number of bytes for a given format.
  unsigned int formatBytes( RtAudioFormat format );

  //! Protected common method that sets up the parameters for buffer conversion.
  void setConvertInfo( StreamMode mode, unsigned int firstChannel );
};

// **************************************************************** //
//
// Inline RtAudio definitions.
//
// **************************************************************** //

inline RtAudio::Api RtAudio :: getCurrentApi( void ) { return rtapi_->getCurrentApi(); }
inline unsigned int RtAudio :: getDeviceCount( void ) { return rtapi_->getDeviceCount(); }
inline RtAudio::DeviceInfo RtAudio :: getDeviceInfo( unsigned int deviceId ) { return rtapi_->getDeviceInfo( deviceId ); }
inline std::vector<unsigned int> RtAudio :: getDeviceIds( void ) { return rtapi_->getDeviceIds(); }
inline std::vector<std::string> RtAudio :: getDeviceNames( void ) { return rtapi_->getDeviceNames(); }
inline unsigned int RtAudio :: getDefaultInputDevice( void ) { return rtapi_->getDefaultInputDevice(); }
inline unsigned int RtAudio :: getDefaultOutputDevice( void ) { return rtapi_->getDefaultOutputDevice(); }
inline void RtAudio :: closeStream( void ) { return rtapi_->closeStream(); }
inline RtAudioErrorType RtAudio :: startStream( void ) { return rtapi_->startStream(); }
inline RtAudioErrorType RtAudio :: stopStream( void )  { return rtapi_->stopStream(); }
inline RtAudioErrorType RtAudio :: abortStream( void ) { return rtapi_->abortStream(); }
inline bool RtAudio :: waitForCallbackEnd( unsigned int milliseconds ) { return rtapi_->waitForCallbackEnd( milliseconds ); }
inline const std::string &RtAudio::getErrorText(void) { return rtapi_->getErrorText(); }
inline bool RtAudio :: isStreamOpen( void ) const { return rtapi_->isStreamOpen(); }
inline bool RtAudio :: isStreamRunning( void ) const { return rtapi_->isStreamRunning(); }
inline long RtAudio :: getStreamLatency( void ) { return rtapi_->getStreamLatency(); }
inline long RtAudio :: getStreamOutputLatency( void ) { return rtapi_->getStreamOutputLatency(); }
inline long RtAudio :: getStreamInputLatency( void ) { return rtapi_->getStreamInputLatency(); }
inline RtAudio::StreamTimestamps RtAudio :: getStreamTimestamps( void ) const { return rtapi_->getStreamTimestamps(); }
inline unsigned int RtAudio :: getStreamSampleRate( void ) { return rtapi_->getStreamSampleRate(); }
inline double RtAudio :: getStreamTime( void ) { return rtapi_->getStreamTime(); }
inline void RtAudio :: setStreamTime( double time ) { return rtapi_->setStreamTime( time ); }
inline void RtAudio :: setErrorCallback( RtAudioErrorCallback errorCallback ) { rtapi_->setErrorCallback( errorCallback ); }
inline void RtAudio :: showWarnings( bool value ) { rtapi_->showWarnings( value ); }

} // namespace audio
} // namespace rt

#endif

#ifndef RTAUDIO_USE_NAMESPACE
using namespace rt::audio;
#endif

// Indentation settings for Vim and Emacs
//
// Local Variables:
// c-basic-offset: 2
// indent-tabs-mode: nil
// End:
//
// vim: et sts=2 sw=2
