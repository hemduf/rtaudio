/******************************************/
/*
  streamtimes.cpp

  Tests RtAudio::getStreamTimestamps(): the times
  follow each other by the length of a buffer, they
  are absent outside of the callback, and after a
  new start there is none from before the stop.
  Only silence is played, except for the last part.

  usage: streamtimes <api> [output uid] [input uid] [loop ms] [spread ms]
    api = the name of an API, as from audioprobe
    output uid, input uid = the devices, "" is the
      default one, - is none (default = "" and -)
    loop ms = the input hears what the output plays,
      as a virtual cable or the monitor of a sink. The
      test then compares the time stamps of the same
      sound at both ends. They must not differ by
      more than this. NEVER give a microphone: the
      signal is not for a real loudspeaker.
    spread ms = the differences must not be further
      from each other, for a cable that has a delay
      of its own (default = loop ms)
*/
/******************************************/

#include "RtAudio.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <time.h>
#endif

typedef unsigned long long Time;

#if defined(__linux__)
static std::atomic<bool> noTimes( false );

// These stand in front of the functions of the libraries, for a system that
// gives no time.
#include <dlfcn.h>
#define IN_FRONT_OF( name, parameters, arguments ) \
  extern "C" int name parameters \
  { \
    static int ( *original ) parameters = reinterpret_cast<int ( * ) parameters>( dlsym( RTLD_NEXT, #name ) ); \
    return noTimes ? -1 : original arguments; \
  }
IN_FRONT_OF( snd_pcm_status, ( void *a, void *b ), ( a, b ) )
IN_FRONT_OF( jack_get_cycle_times, ( const void *a, uint32_t *b, uint64_t *c, uint64_t *d, float *e ), ( a, b, c, d, e ) )
extern "C" const void *pa_stream_get_timing_info( void *stream )
{
  static const void *( *original )( void * ) = reinterpret_cast<const void *( * )( void * )>( dlsym( RTLD_NEXT, "pa_stream_get_timing_info" ) );
  return noTimes ? NULL : original( stream );
}
IN_FRONT_OF( pw_stream_get_time_n, ( void *a, void *b, size_t c ), ( a, b, c ) )
#endif

static int failures = 0;
#define CHECK( condition ) check( ( condition ), #condition, __LINE__ )

static bool check( bool ok, const char *text, int line )
{
  if ( !ok ) {
    ++failures;
    std::cout << "FAILED, line " << line << ": " << text << std::endl;
  }
  return ok;
}

static void sleepMs( int ms ) { std::this_thread::sleep_for( std::chrono::milliseconds( ms ) ); }

template <typename Condition> static bool waitFor( Condition condition, int ms = 10000 )
{
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds( ms );
  while ( !condition() ) {
    if ( std::chrono::steady_clock::now() > end ) return false;
    sleepMs( 1 );
  }
  return true;
}

static RtAudio::Api api;

// The clock that the documentation of StreamTimestamps names.
static Time now()
{
#if defined(__APPLE__)
  if ( api == RtAudio::MACOSX_CORE ) return clock_gettime_nsec_np( CLOCK_UPTIME_RAW );
#endif
  return (Time) std::chrono::duration_cast<std::chrono::nanoseconds>( std::chrono::steady_clock::now().time_since_epoch() ).count();
}

static unsigned int find( RtAudio &audio, const std::string &uid, bool input )
{
  if ( uid.empty() ) return input ? audio.getDefaultInputDevice() : audio.getDefaultOutputDevice();
  for ( unsigned int id : audio.getDeviceIds() ) {
    const RtAudio::DeviceInfo info = audio.getDeviceInfo( id );
    if ( info.uid == uid && ( input ? info.inputChannels : info.outputChannels ) > 0 ) return id;
  }
  return 0;
}

static const int COUNT = 600;

struct Record {
  RtAudio *audio;
  std::atomic<int> count;
  RtAudio::StreamTimestamps stamps[COUNT];
  Time called[COUNT];
  unsigned int frames[COUNT];
  bool same;
  Record() : audio( NULL ), count( 0 ), same( true ) {}
};

static int record( void *output, void *, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Record *times = static_cast<Record *>( data );
  if ( output ) memset( output, 0, frames * 2 * sizeof( float ) );
  const int i = times->count;
  if ( i >= COUNT ) return 0;
  times->called[i] = now();
  times->stamps[i] = times->audio->getStreamTimestamps();
  const RtAudio::StreamTimestamps again = times->audio->getStreamTimestamps();
  times->same = times->same && again.outputTime == times->stamps[i].outputTime && again.inputTime == times->stamps[i].inputTime;
  times->frames[i] = frames;
  times->count = i + 1;
  return 0;
}

// The times of one direction against the number of frames.
static void checkSeries( const Record &times, bool input, unsigned int rate )
{
  const char *name = input ? "  input" : "  output";
  int first = -1, missing = 0;
  std::vector<double> x, y;
  double frame = 0;
  Time begin = 0;
  bool ordered = true, plausible = true, zero = true;
  for ( int i=0; i<COUNT; i++ ) {
    const RtAudio::StreamTimestamps &stamp = times.stamps[i];
    const bool has = input ? stamp.hasInputTime : stamp.hasOutputTime;
    const Time time = input ? stamp.inputTime : stamp.outputTime;
    if ( !has ) zero = zero && time == 0;
    if ( has && first < 0 ) first = i;
    if ( !has && first >= 0 ) ++missing;
    // The clock of a device needs some time after the start.
    if ( has && i >= std::max( COUNT / 3, first + 50 ) ) {
      if ( !begin ) begin = time;
      else ordered = ordered && (double) time - (double) begin > y.back();
      x.push_back( frame / rate * 1e9 );
      y.push_back( (double) ( (long long) ( time - begin ) ) );
      const double ahead = (double) (long long) ( time - times.called[i] );
      // A null sink of PipeWire plays the buffer in the cycle of the callback.
      const double least = api == RtAudio::LINUX_PIPE ? -1e9 * times.frames[i] / rate : 0;
      // The monitor of a null sink of PulseAudio gives the sound when it is played.
      const double latest = api == RtAudio::LINUX_PULSE ? 1e6 : 0;
      plausible = plausible && ( input ? ahead < latest && ahead > -3e9 : ahead > least && ahead < 3e9 );
    }
    frame += times.frames[i];
  }
  CHECK( zero );
  if ( !CHECK( x.size() > 100 ) ) return;
  CHECK( ordered );
  CHECK( plausible );
  // The best line through all of them: its slope and the largest distance.
  double mx = 0, my = 0, xx = 0, xy = 0;
  for ( size_t i=0; i<x.size(); i++ ) { mx += x[i] / x.size(); my += y[i] / x.size(); }
  for ( size_t i=0; i<x.size(); i++ ) { xx += ( x[i] - mx ) * ( x[i] - mx ); xy += ( x[i] - mx ) * ( y[i] - my ); }
  const double slope = xy / xx;
  double worst = 0;
  for ( size_t i=0; i<x.size(); i++ ) worst = std::max( worst, std::fabs( y[i] - my - slope * ( x[i] - mx ) ) );
  const RtAudio::StreamTimestamps &last = times.stamps[COUNT-1];
  std::cout << name << ": buffers " << slope * 1e9 * times.frames[COUNT-1] / rate / 1e6 << " ms apart, " << 1e3 * times.frames[COUNT-1] / rate
            << " expected, at most " << worst / 1e3 << " us off; the last one "
            << ( (double) (long long) ( ( input ? last.inputTime : last.outputTime ) - times.called[COUNT-1] ) ) / 1e6
            << " ms from the callback; first time in callback " << first << ", " << missing << " missing after it" << std::endl;
  if ( !CHECK( std::fabs( slope - 1 ) < 0.003 ) || worst > 5e6 ) {
    std::cout << "  callback, ms from the callback, ms from the line:";
    for ( size_t i=0; i<x.size(); i+=std::max( (size_t) 1, x.size() / 100 ) ) {
      const int k = COUNT - (int) x.size() + (int) i;
      const Time time = input ? times.stamps[k].inputTime : times.stamps[k].outputTime;
      std::cout << " " << k << "," << (double) (long long) ( time - times.called[k] ) / 1e6 << "," << ( y[i] - my - slope * ( x[i] - mx ) ) / 1e6;
    }
    std::cout << std::endl;
  }
  CHECK( missing <= 3 );
}

static bool openStream( RtAudio &audio, const std::string &outputUid, const std::string &inputUid, unsigned int &rate,
                        RtAudioCallback callback, void *data )
{
  RtAudio::StreamParameters output, input;
  const bool hasOutput = outputUid != "-", hasInput = inputUid != "-";
  if ( hasOutput ) output.deviceId = find( audio, outputUid, false );
  if ( hasInput ) input.deviceId = find( audio, inputUid, true );
  output.nChannels = input.nChannels = 2;
  if ( input.deviceId && audio.getDeviceInfo( input.deviceId ).inputChannels < 2 ) input.nChannels = 1;
  if ( rate == 0 ) rate = audio.getDeviceInfo( hasOutput ? output.deviceId : input.deviceId ).preferredSampleRate;
  unsigned int frames = 256;
  RtAudio::StreamOptions options;
  options.numberOfBuffers = 4; // PulseAudio takes two seconds otherwise
  return CHECK( audio.openStream( hasOutput ? &output : NULL, hasInput ? &input : NULL, RTAUDIO_FLOAT32, rate, &frames,
                                  callback, data, &options ) == RTAUDIO_NO_ERROR );
}

static void testTimes( const std::string &outputUid, const std::string &inputUid )
{
  const bool output = outputUid != "-", input = inputUid != "-";
  std::cout << ( output && input ? "duplex" : output ? "output" : "input" ) << std::endl;
  RtAudio audio( api );
  Record *times = new Record;
  times->audio = &audio;
  unsigned int rate = 0;
  if ( openStream( audio, outputUid, inputUid, rate, record, times ) ) {
    for ( int start=0; start<2; start++ ) {
      const Time begin = now();
      times->count = 0;
      if ( !CHECK( audio.startStream() == RTAUDIO_NO_ERROR ) ) break;
      CHECK( waitFor( [&] { return times->count > 10; } ) );
      const RtAudio::StreamTimestamps outside = audio.getStreamTimestamps();
      CHECK( !outside.hasOutputTime && !outside.hasInputTime && outside.outputTime == 0 && outside.inputTime == 0 );
      if ( !CHECK( waitFor( [&] { return times->count >= COUNT; }, 30000 ) ) ) break;
      CHECK( times->same );
      if ( output ) checkSeries( *times, false, rate );
      if ( input ) checkSeries( *times, true, rate );
      for ( const RtAudio::StreamTimestamps &stamp : times->stamps ) {
        CHECK( output || !stamp.hasOutputTime );
        CHECK( input || !stamp.hasInputTime );
        // Input that a system has kept since the stop has its own, older time.
        if ( stamp.hasOutputTime && !CHECK( stamp.outputTime >= begin ) ) break;
      }
#if defined(__linux__)
      if ( start == 0 ) {
        noTimes = true;
        sleepMs( 100 ); // a callback may have the times already
        times->count = 0;
        CHECK( waitFor( [&] { return times->count >= 50; } ) );
        noTimes = false;
        bool absent = true;
        for ( int i=0; i<50; i++ ) {
          const RtAudio::StreamTimestamps &stamp = times->stamps[i];
          absent = absent && !stamp.hasOutputTime && !stamp.hasInputTime && stamp.outputTime == 0 && stamp.inputTime == 0;
        }
        CHECK( absent );
      }
#endif
      CHECK( audio.stopStream() == RTAUDIO_NO_ERROR );
      sleepMs( 300 );
    }
    audio.closeStream();
  }
  delete times;
}

// ---- The same sound at both ends

struct Loop {
  RtAudio *player, *recorder;
  long frame;                 // of the player
  float last;                 // sample of the recorder
  std::atomic<int> sent, heard;
  Time sentTime[1000], heardTime[1000];
  double rate;
  Loop() : player( NULL ), recorder( NULL ), frame( 0 ), last( 0 ), sent( 0 ), heard( 0 ), rate( 0 ) {}
};

static const long INTERVAL = 12345, LENGTH = 1000;

// The level rises at the first frame of each interval.
static int play( void *output, void *, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Loop *loop = static_cast<Loop *>( data );
  const RtAudio::StreamTimestamps stamp = loop->player->getStreamTimestamps();
  float *samples = (float *) output;
  for ( unsigned int i=0; i<frames; i++, loop->frame++ ) {
    const long place = loop->frame % INTERVAL;
    if ( place == 0 && stamp.hasOutputTime && loop->sent < 1000 ) {
      loop->sentTime[loop->sent] = stamp.outputTime + (Time) ( i / loop->rate * 1e9 );
      loop->sent++;
    }
    samples[2*i] = samples[2*i+1] = place < LENGTH ? 0.4f : 0.0f;
  }
  return 0;
}

static int hear( void *, void *input, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Loop *loop = static_cast<Loop *>( data );
  const RtAudio::StreamTimestamps stamp = loop->recorder->getStreamTimestamps();
  for ( unsigned int i=0; i<frames; i++ ) {
    const float value = ( (const float *) input )[2*i];
    if ( value >= 0.2f && loop->last < 0.2f && stamp.hasInputTime && loop->heard < 1000 ) {
      // Where the level is half, also between two frames.
      const double place = i - ( value - 0.2 ) / ( value - loop->last ) + ( loop->last == 0 ? 0.5 : 0 );
      loop->heardTime[loop->heard] = stamp.inputTime + (Time) (long long) ( place / loop->rate * 1e9 );
      loop->heard++;
    }
    loop->last = value;
  }
  return 0;
}

static int playAndHear( void *output, void *input, unsigned int frames, double time, RtAudioStreamStatus status, void *data )
{
  hear( NULL, input, frames, time, status, data );
  return play( output, NULL, frames, time, status, data );
}

// With one stream for both, or two.
static void testLoop( const std::string &outputUid, const std::string &inputUid, unsigned int rate, double limitMs, double spreadMs, bool duplex )
{
  RtAudio player( api );
  Loop *loop = new Loop;
  loop->player = &player;
  if ( rate == 0 ) rate = player.getDeviceInfo( find( player, outputUid, false ) ).preferredSampleRate;
  std::cout << "the same sound at both ends, " << ( duplex ? "duplex, " : "" ) << rate << " Hz" << std::endl;
  bool open = openStream( player, outputUid, duplex ? inputUid : "-", rate, duplex ? playAndHear : play, loop );
  loop->rate = rate;
  RtAudio recorder( api );
  loop->recorder = duplex ? &player : &recorder;
  unsigned int sameRate = rate;
  if ( open && CHECK( player.startStream() == RTAUDIO_NO_ERROR ) && ( duplex || ( openStream( recorder, "-", inputUid, sameRate, hear, loop ) &&
       CHECK( recorder.startStream() == RTAUDIO_NO_ERROR ) ) ) ) {
    sleepMs( 10000 );
    // With JACK the recorder is connected to the player itself, and hears it
    // before the sound card does.
    const double early = api == RtAudio::UNIX_JACK ? 1e3 * player.getStreamLatency() / rate : 0;
    if ( !duplex ) recorder.closeStream();
    player.closeStream();
    std::vector<double> late;
    for ( int i=0; i<loop->heard; i++ ) {
      double best = 1e18;
      for ( int k=0; k<loop->sent; k++ ) {
        const double difference = (double) (long long) ( loop->heardTime[i] - loop->sentTime[k] );
        if ( std::fabs( difference ) < std::fabs( best ) ) best = difference;
      }
      if ( loop->heardTime[i] > loop->sentTime[0] + 2000000000ull ) late.push_back( best / 1e6 + early );
    }
    if ( late.size() <= 10 ) {
      std::cout << "  " << loop->frame << " frames played, " << loop->sent << " sounds sent, " << loop->heard << " heard; ms from the first one:";
      for ( int k=0; k<std::min( (int) loop->sent, 20 ); k++ ) std::cout << " " << (double) (long long) ( loop->sentTime[k] - loop->sentTime[0] ) / 1e6;
      std::cout << " heard";
      for ( int k=0; k<std::min( (int) loop->heard, 20 ); k++ ) std::cout << " " << (double) (long long) ( loop->heardTime[k] - loop->sentTime[0] ) / 1e6;
      std::cout << std::endl;
    }
    if ( CHECK( late.size() > 10 ) ) {
      std::sort( late.begin(), late.end() );
      std::cout << "  " << late.size() << " sounds; heard after they were played: " << late.front() << " to " << late.back()
                << " ms, in the middle " << late[late.size()/2] << std::endl;
      CHECK( std::fabs( late.front() ) <= limitMs && std::fabs( late.back() ) <= limitMs );
      CHECK( late.back() - late.front() <= spreadMs );
    }
  }
  delete loop;
}

int main( int argc, char *argv[] )
{
  if ( argc < 2 ) {
    std::cout << "usage: streamtimes <api> [output uid] [input uid] [loop ms]\n";
    return 2;
  }
  api = RtAudio::getCompiledApiByName( argv[1] );
  if ( api == RtAudio::UNSPECIFIED ) {
    std::cout << "no API " << argv[1] << std::endl;
    return 2;
  }
  const std::string output = argc > 2 ? argv[2] : "", input = argc > 3 ? argv[3] : "-";

  std::thread( [] { // a hang is a failure
    std::this_thread::sleep_for( std::chrono::seconds( 170 ) );
    std::cout << "FAILED: hangs" << std::endl;
    std::_Exit( 1 );
  } ).detach();

  {
    RtAudio audio( api );
    if ( ( output != "-" && find( audio, output, false ) == 0 ) || ( input != "-" && argc <= 4 && find( audio, input, true ) == 0 ) ) {
      std::cout << "No such device: skipped." << std::endl;
      return 77;
    }
  }

  if ( argc > 4 ) {
    // Also with a rate that is not the one of the device, where the system
    // or RtAudio converts it.
    const double limit = atof( argv[4] ), spread = argc > 5 ? atof( argv[5] ) : limit;
    testLoop( output, input, 0, limit, spread, false );
    if ( api != RtAudio::UNIX_JACK ) testLoop( output, input, 0, limit, spread, true );
    if ( api != RtAudio::UNIX_JACK && api != RtAudio::LINUX_ALSA ) testLoop( output, input, 44100, limit, spread, false );
  }
  else {
    if ( output != "-" ) testTimes( output, "-" );
    if ( input != "-" ) testTimes( "-", input );
    if ( output != "-" && input != "-" ) testTimes( output, input );
  }
  std::cout << ( failures ? "FAILED" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
