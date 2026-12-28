/******************************************/
/*
  streamtimes.cpp

  Tests RtAudio::getStreamTimestamps(): the times
  follow each other by the length of a buffer, they
  are absent outside of the callback, and after a
  new start there is none from before the stop.
  Only silence is played, except for the last part.

  usage: streamtimes <api> [output uid] [input uid] [loop ms] [spread ms] [converted ms]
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
    converted ms = the same as loop ms, for the sample
      rates that are not the one of the device
      (default = loop ms)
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
#include <sstream>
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
#define ORIGINAL( name, type, parameters ) \
  static type ( *original ) parameters = reinterpret_cast<type ( * ) parameters>( dlsym( RTLD_NEXT, name ) )

// And for a device that moves by whole periods.
static std::atomic<bool> wholePeriods( false );
static const long PERIOD = 256;
static thread_local bool playback;
static bool isPlayback( void *pcm )
{
  ORIGINAL( "snd_pcm_stream", int, ( void * ) );
  return original( pcm ) == 0;
}
extern "C" int snd_pcm_status( void *pcm, void *status )
{
  ORIGINAL( "snd_pcm_status", int, ( void *, void * ) );
  playback = isPlayback( pcm );
  return noTimes ? -1 : original( pcm, status );
}
static long missingFrames( const void *status )
{
  ORIGINAL( "snd_pcm_status_get_avail", unsigned long, ( const void * ) );
  // The application is at the end of a period of the buffer.
  return wholePeriods ? (long) ( original( status ) % PERIOD ) : 0;
}
extern "C" unsigned long snd_pcm_status_get_avail( const void *status )
{
  ORIGINAL( "snd_pcm_status_get_avail", unsigned long, ( const void * ) );
  return original( status ) - missingFrames( status );
}
extern "C" long snd_pcm_status_get_delay( const void *status )
{
  ORIGINAL( "snd_pcm_status_get_delay", long, ( const void * ) );
  return original( status ) + ( playback ? missingFrames( status ) : -missingFrames( status ) );
}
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
static void checkSeries( const Record &times, bool input, unsigned int rate, bool monitor = false )
{
  const char *name = input ? "  input" : "  output";
  int first = -1, missing = 0, late = 0, from = 0;
  std::vector<double> x, y;
  std::vector<int> places, parts; // and the parts between times that are absent
  int part = 0;
  double frame = 0;
  Time begin = 0;
  bool ordered = true, plausible = true, zero = true;
  for ( int i=0; i<COUNT; i++ ) {
    const RtAudio::StreamTimestamps &stamp = times.stamps[i];
    const bool has = input ? stamp.hasInputTime : stamp.hasOutputTime;
    const Time time = input ? stamp.inputTime : stamp.outputTime;
    if ( !has ) zero = zero && time == 0;
    if ( has && first < 0 ) first = i;
    if ( !has && first >= 0 ) {
      ++missing;
      if ( api == RtAudio::WINDOWS_WASAPI && !input ) ++part; // the output can have had a gap
    }
    // A busy computer can miss a cycle of PipeWire. Its frames are lost, and the
    // next callback comes a cycle later, as does the time. The one after it can
    // come at once then, with the same time.
    if ( api == RtAudio::LINUX_PIPE && i > COUNT / 3 && ( times.called[i] - times.called[i-1] ) * 1e-9 > 1.7 * times.frames[i-1] / rate ) { ++late; ++part; from = i + 3; }
    // The clock of a device needs some time after the start.
    if ( has && i >= std::max( from, std::max( COUNT / 3, first + 50 ) ) ) {
      if ( !begin ) begin = time;
      else ordered = ordered && (double) time - (double) begin > y.back();
      x.push_back( frame / rate * 1e9 );
      places.push_back( i );
      parts.push_back( part );
      y.push_back( (double) ( (long long) ( time - begin ) ) );
      const double ahead = (double) (long long) ( time - times.called[i] );
      // A null sink of PipeWire plays the buffer in the cycle of the callback.
      const double least = api == RtAudio::LINUX_PIPE ? -1e9 * times.frames[i] / rate : 0;
      // The monitor of a null sink of PulseAudio gives the sound when it is played.
      const double latest = monitor ? 1e6 : 0;
      plausible = plausible && ( input ? ahead < latest && ahead > -2e8 : ahead > least && ahead < 2e8 );
    }
    frame += times.frames[i];
  }
  CHECK( zero );
  if ( !CHECK( x.size() > 100 ) ) return;
  CHECK( ordered );
  CHECK( plausible );
  // The best lines through them: their slope and the largest distance. The time
  // of the output of WASAPI is absent after a gap, and all that follows is later by an unknown time. So
  // each part has a line of its own, but the slope is the same.
  std::vector<double> mx( x.size() ), my( x.size() );
  for ( size_t from=0, to; from<x.size(); from=to ) {
    double sx = 0, sy = 0;
    for ( to=from; to<x.size() && parts[to] == parts[from]; to++ ) { sx += x[to]; sy += y[to]; }
    for ( size_t i=from; i<to; i++ ) { mx[i] = sx / ( to - from ); my[i] = sy / ( to - from ); }
  }
  double xx = 0, xy = 0;
  for ( size_t i=0; i<x.size(); i++ ) { xx += ( x[i] - mx[i] ) * ( x[i] - mx[i] ); xy += ( x[i] - mx[i] ) * ( y[i] - my[i] ); }
  if ( !CHECK( xx > 0 ) ) return;
  const double slope = xy / xx;
  double worst = 0;
  for ( size_t i=0; i<x.size(); i++ ) worst = std::max( worst, std::fabs( y[i] - my[i] - slope * ( x[i] - mx[i] ) ) );
  const RtAudio::StreamTimestamps &last = times.stamps[COUNT-1];
  // From one line to the next, the time can only become later, by a short gap.
  double step = 0;
  bool steps = true;
  for ( size_t i=1; i<x.size(); i++ ) {
    if ( parts[i] == parts[i-1] ) continue;
    const double by = my[i] - my[i-1] - slope * ( mx[i] - mx[i-1] );
    steps = steps && by > -2e6 && by < 1e8;
    step = std::max( step, by );
  }
  CHECK( steps );
  std::cout << name << ": buffers " << slope * 1e9 * times.frames[COUNT-1] / rate / 1e6 << " ms apart, " << 1e3 * times.frames[COUNT-1] / rate
            << " expected, at most " << worst / 1e3 << " us off; the last one "
            << ( (double) (long long) ( ( input ? last.inputTime : last.outputTime ) - times.called[COUNT-1] ) ) / 1e6
            << " ms from the callback; first time in callback " << first << ", " << missing << " missing after it";
  if ( late ) std::cout << ", " << late << " callbacks came a cycle late";
  if ( step > 0 ) std::cout << ", then up to " << step / 1e6 << " ms later";
  std::cout << std::endl;
  if ( !CHECK( std::fabs( slope - 1 ) < 0.003 && worst < 2e6 ) ) {
    std::cout << "  callback, ms from the callback, ms from the line:";
    for ( size_t i=0; i<x.size(); i+=std::max( (size_t) 1, x.size() / 100 ) ) {
      const int k = places[i];
      const Time time = input ? times.stamps[k].inputTime : times.stamps[k].outputTime;
      std::cout << " " << k << "," << (double) (long long) ( time - times.called[k] ) / 1e6 << "," << ( y[i] - my[i] - slope * ( x[i] - mx[i] ) ) / 1e6;
    }
    std::cout << std::endl;
  }
  CHECK( late <= 2 );
  // After an underrun, which happens on a busy test machine, the output of
  // WASAPI has to start again.
  CHECK( missing <= ( api == RtAudio::WINDOWS_WASAPI && !input ? 30 : 3 ) );
}

static bool openStream( RtAudio &audio, const std::string &outputUid, const std::string &inputUid, unsigned int &rate,
                        RtAudioCallback callback, void *data, unsigned int frames = 256 )
{
  RtAudio::StreamParameters output, input;
  const bool hasOutput = outputUid != "-", hasInput = inputUid != "-";
  if ( hasOutput ) output.deviceId = find( audio, outputUid, false );
  if ( hasInput ) input.deviceId = find( audio, inputUid, true );
  output.nChannels = input.nChannels = 2;
  if ( input.deviceId && audio.getDeviceInfo( input.deviceId ).inputChannels < 2 ) input.nChannels = 1;
  if ( rate == 0 ) rate = audio.getDeviceInfo( hasOutput ? output.deviceId : input.deviceId ).preferredSampleRate;
  RtAudio::StreamOptions options;
  options.numberOfBuffers = 4; // PulseAudio takes two seconds otherwise
  return CHECK( audio.openStream( hasOutput ? &output : NULL, hasInput ? &input : NULL, RTAUDIO_FLOAT32, rate, &frames,
                                  callback, data, &options ) == RTAUDIO_NO_ERROR );
}

// A busy computer can call a stream of PulseAudio so late that its server has
// nothing more to play. The sound is late from then on, and so are the times.
// On an idle computer two callbacks are up to 2.2 buffers apart; each series
// that failed on a busy one had a gap of 2.5 or more.
static double longestGap( const Record &times, unsigned int rate )
{
  double gap = 0;
  int first = 0; // the first call with a time; checkSeries() looks at all from there on
  while ( first < COUNT && !times.stamps[first].hasOutputTime && !times.stamps[first].hasInputTime ) first++;
  for ( int i=first+1; i<COUNT; i++ ) gap = std::max( gap, ( times.called[i] - times.called[i-1] ) * 1e-9 * rate / times.frames[i-1] );
  return gap;
}

// Returns false if it has to be done again, because of such a callback.
static bool testTimes( const std::string &outputUid, const std::string &inputUid, bool again )
{
  bool done = true;
  const bool output = outputUid != "-", input = inputUid != "-";
  std::cout << ( output && input ? "duplex" : output ? "output" : "input" ) << std::endl;
  RtAudio audio( api );
  Record *times = new Record;
  times->audio = &audio;
  unsigned int rate = 0;
  if ( openStream( audio, outputUid, inputUid, rate, record, times ) ) {
    for ( int start=0; start<2 && done; start++ ) {
      const Time begin = now();
      times->count = 0;
      if ( !CHECK( audio.startStream() == RTAUDIO_NO_ERROR ) ) break;
      CHECK( waitFor( [&] { return times->count > 10; } ) );
      const RtAudio::StreamTimestamps outside = audio.getStreamTimestamps();
      CHECK( !outside.hasOutputTime && !outside.hasInputTime && outside.outputTime == 0 && outside.inputTime == 0 );
      if ( !CHECK( waitFor( [&] { return times->count >= COUNT; }, 30000 ) ) ) break;
      CHECK( times->same );
      const int before = failures;
      if ( output ) checkSeries( *times, false, rate );
      if ( input ) checkSeries( *times, true, rate, inputUid.size() > 8 && inputUid.compare( inputUid.size() - 8, 8, ".monitor" ) == 0 );
      const double gap = longestGap( *times, rate );
      if ( failures > before && api == RtAudio::LINUX_PULSE && gap > 2.3 && again ) {
        std::cout << "  a callback came " << gap << " buffers after the one before: once more" << std::endl;
        failures = before;
        done = false;
      }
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
  return done;
}

// Such a series says nothing about the times. It is a failure when that happens
// three times, or when no callback was late.
static void testTimes( const std::string &outputUid, const std::string &inputUid )
{
  for ( int round=0; round<3; round++ ) if ( testTimes( outputUid, inputUid, round < 2 ) ) return;
}

// The callback sometimes takes longer than several buffers of the device. A
// sound that is written over before it is played has no time, so each time is
// later than the one before.
struct Stalls {
  RtAudio *audio;
  std::atomic<int> calls;
  int ms, given, wrong;
  Time last;
  Time called[1000], stamps[1000]; // for a failure
};

static int stall( void *output, void *, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Stalls *stalls = static_cast<Stalls *>( data );
  memset( output, 0, frames * 2 * sizeof( float ) );
  const RtAudio::StreamTimestamps stamp = stalls->audio->getStreamTimestamps();
  if ( stalls->calls < 1000 ) {
    stalls->called[stalls->calls] = now();
    stalls->stamps[stalls->calls] = stamp.outputTime;
  }
  if ( stamp.hasOutputTime ) {
    stalls->given++;
    if ( stamp.outputTime < stalls->last + 1000000 ) stalls->wrong++;
    stalls->last = stamp.outputTime;
  }
  if ( ++stalls->calls % 100 == 0 ) sleepMs( stalls->ms );
  return 0;
}

// The output of WASAPI has no time after a gap, until it can start again without
// another one. While only silence is played, that is soon, and it does not
// matter how long the callback took that made the gap.
static std::atomic<int> every( 40 ); // callbacks from one long one to the next, 0.2 s

static int silence( void *output, void *, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Stalls *stalls = static_cast<Stalls *>( data );
  memset( output, 0, frames * 2 * sizeof( float ) );
  const bool has = stalls->audio->getStreamTimestamps().hasOutputTime;
  const int call = stalls->calls++, stall = call / every - 1;
  if ( stall < 0 ) return 0;
  if ( call % every == every - 1 && !has ) stalls->wrong++;
  // From 20 to 36 ms, around the time that the buffer of the device lasts.
  if ( call % every == 0 ) std::this_thread::sleep_for( std::chrono::microseconds( 20000 + 1000 * ( stall % 17 ) ) );
  return 0;
}

static void testSilence( const std::string &outputUid, const std::string &inputUid )
{
  // One that has whole periods of the device shows the least about a gap.
  for ( unsigned int frames : { 256, 480, 960 } ) {
    if ( inputUid != "-" && frames != 256 ) break;
    RtAudio audio( api );
    static Stalls stalls;
    stalls.audio = &audio;
    stalls.calls = stalls.wrong = 0;
    every = 48000 / 5 / frames + 1;
    unsigned int rate = 0;
    if ( !openStream( audio, outputUid, inputUid, rate, silence, &stalls, frames ) || !CHECK( audio.startStream() == RTAUDIO_NO_ERROR ) ) return;
    CHECK( waitFor( [&] { return stalls.calls >= 52 * every; }, 60000 ) );
    audio.closeStream();
    std::cout << ( inputUid == "-" ? "output" : "output and input" ) << ", 51 callbacks of " << frames << " frames that take too long: " << stalls.wrong << " times without a time long after it" << std::endl;
    CHECK( stalls.wrong == 0 );
  }
}

static void testStalls( const std::string &outputUid, const std::string &inputUid )
{
  for ( int ms : { 19, 31, 105 } ) {
    RtAudio audio( api );
    static Stalls stalls;
    stalls.audio = &audio;
    stalls.calls = stalls.given = stalls.wrong = 0;
    stalls.last = 0;
    stalls.ms = ms;
    unsigned int rate = 0;
    if ( !openStream( audio, outputUid, inputUid, rate, stall, &stalls ) || !CHECK( audio.startStream() == RTAUDIO_NO_ERROR ) ) return;
    CHECK( waitFor( [&] { return stalls.calls >= 1000; }, 30000 ) );
    audio.closeStream();
    std::cout << ( inputUid == "-" ? "output" : "duplex" ) << ", callbacks of " << ms << " ms: " << stalls.given << " of " << stalls.calls
              << " have a time, " << stalls.wrong << " not after the one before" << std::endl;
    CHECK( stalls.given > 500 );
    if ( !CHECK( stalls.wrong == 0 ) ) {
      std::cout << "  callback, ms after the first one, ms to its time:";
      for ( int i=90; i<1000; i++ )
        if ( i % 100 > 96 || i % 100 < 12 )
          std::cout << " " << i << "," << (double) ( stalls.called[i] - stalls.called[0] ) / 1e6 << ","
                    << ( stalls.stamps[i] ? (double) (long long) ( stalls.stamps[i] - stalls.called[i] ) / 1e6 : 0 );
      std::cout << std::endl;
    }
  }
}

// With the default buffer of PulseAudio, which takes two seconds. The sound
// after a stop has no time until the server knows it.
static void testRestart( const std::string &uid )
{
  std::cout << "restart with a long buffer" << std::endl;
  RtAudio audio( api );
  Record *times = new Record;
  times->audio = &audio;
  RtAudio::StreamParameters output;
  output.deviceId = find( audio, uid, false );
  output.nChannels = 2;
  const unsigned int rate = 48000;
  unsigned int frames = 480;
  int round = 0;
  if ( CHECK( audio.openStream( &output, NULL, RTAUDIO_FLOAT32, rate, &frames, record, times ) == RTAUDIO_NO_ERROR ) ) {
    for ( int pause : { 20, 100, 300, 600, 0, 0, 1, 5, 20 } ) {
      const bool abort = ++round > 5;
      times->count = 0;
      if ( !CHECK( audio.startStream() == RTAUDIO_NO_ERROR ) || !CHECK( waitFor( [&] { return times->count >= COUNT; }, 30000 ) ) ) break;
      // Each value says when the first frame of all is played.
      double least = 1e18, most = -1e18, frame = 0;
      int given = 0;
      for ( int i=0; i<COUNT; i++ ) {
        const RtAudio::StreamTimestamps &stamp = times->stamps[i];
        if ( stamp.hasOutputTime ) {
          const double first = (double) (long long) ( stamp.outputTime - times->called[0] ) / 1e6 - frame / rate * 1e3;
          least = std::min( least, first );
          most = std::max( most, first );
          given++;
        }
        frame += times->frames[i];
      }
      std::cout << "  " << given << " of " << COUNT << " callbacks have a time; the first frame is played after " << least << " to " << most << " ms" << std::endl;
      CHECK( given > 100 );
      CHECK( most - least < 10 );
      CHECK( ( abort ? audio.abortStream() : audio.stopStream() ) == RTAUDIO_NO_ERROR );
      sleepMs( pause );
    }
  }
  audio.closeStream();
  delete times;
}

// ---- The same sound at both ends

struct Loop {
  RtAudio *player, *recorder;
  long frame, recorded;       // of the player, and of the recorder
  long sentFrame;             // of the last sound
  long interval;              // between two sounds
  float last;                 // sample of the recorder
  std::atomic<int> sent, heard;
  Time sentTime[1000], heardTime[1000];
  double heardFrame[1000];
  double rate;
  int part[1000];             // of the sounds sent: a new one begins where the time was absent
  int parts;
  bool hadTime;
  int stallEvery, calls;      // the recorder loses input, or with a negative number the player is late
  Loop() : player( NULL ), recorder( NULL ), frame( 0 ), recorded( 0 ), sentFrame( 0 ), interval( 12345 ), last( 0 ), sent( 0 ), heard( 0 ), rate( 0 ), parts( 0 ), hadTime( false ), stallEvery( 0 ), calls( 0 ) {}
};

static const long LENGTH = 1000;

// The level rises at the first frame of each interval, which is about 1/4 s.
static int play( void *output, void *, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Loop *loop = static_cast<Loop *>( data );
  const RtAudio::StreamTimestamps stamp = loop->player->getStreamTimestamps();
  if ( loop->hadTime && !stamp.hasOutputTime ) loop->parts++;
  loop->hadTime = stamp.hasOutputTime;
  float *samples = (float *) output;
  for ( unsigned int i=0; i<frames; i++, loop->frame++ ) {
    const long place = loop->frame % loop->interval;
    if ( place == 0 && stamp.hasOutputTime && loop->sent < 1000 ) {
      loop->sentTime[loop->sent] = stamp.outputTime + (Time) ( i / loop->rate * 1e9 );
      loop->part[loop->sent] = loop->parts;
      loop->sentFrame = loop->frame;
      loop->sent++;
    }
    samples[2*i] = samples[2*i+1] = place < LENGTH ? 0.4f : 0.0f;
  }
  if ( loop->stallEvery < 0 ) {
    loop->calls++;
    if ( loop->calls % -loop->stallEvery == 0 ) {
      // What still waits to be played gets later now, after its time was given,
      // and a virtual cable also moves what it has not yet passed on.
      if ( loop->sent > 0 && loop->frame - loop->sentFrame < 0.1 * loop->rate ) loop->sent--;
      const int stalls[3] = { 45, 25, 20 };
      sleepMs( stalls[( loop->calls / -loop->stallEvery - 1 ) % 3] );
    }
    // Before there are many values, and without an input before there is any.
    else if ( loop->calls == 20 || ( loop->calls == 7 && loop->player != loop->recorder ) ) sleepMs( 45 );
  }
  return 0;
}

static int hear( void *, void *input, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Loop *loop = static_cast<Loop *>( data );
  const RtAudio::StreamTimestamps stamp = loop->recorder->getStreamTimestamps();
  if ( !stamp.hasInputTime ) loop->last = 1; // the next frame may not be the one that follows
  for ( unsigned int i=0; i<frames; i++ ) {
    const float value = ( (const float *) input )[2*i];
    if ( value >= 0.2f && loop->last < 0.2f && stamp.hasInputTime && loop->heard < 1000 ) {
      // Where the level is half, also between two frames.
      const double place = i - ( value - 0.2 ) / ( value - loop->last ) + ( loop->last == 0 ? 0.5 : 0 );
      loop->heardTime[loop->heard] = stamp.inputTime + (Time) (long long) ( place / loop->rate * 1e9 );
      loop->heardFrame[loop->heard] = loop->recorded + place;
      loop->heard++;
    }
    loop->last = value;
  }
  loop->recorded += frames;
  // Longer than the buffer of the device.
  if ( loop->stallEvery > 0 && ++loop->calls % loop->stallEvery == 0 ) sleepMs( 35 );
  return 0;
}

static int playAndHear( void *output, void *input, unsigned int frames, double time, RtAudioStreamStatus status, void *data )
{
  hear( NULL, input, frames, time, status, data );
  return play( output, NULL, frames, time, status, data );
}

// With one stream for both, or two.
static void testLoop( const std::string &outputUid, const std::string &inputUid, unsigned int rate, double limitMs, double spreadMs, bool duplex, int stallEvery = 0, unsigned int frames = 256 )
{
  RtAudio player( api );
  Loop *loop = new Loop;
  loop->player = &player;
  loop->stallEvery = stallEvery;
  if ( rate == 0 ) rate = player.getDeviceInfo( find( player, outputUid, false ) ).preferredSampleRate;
  std::cout << "the same sound at both ends, " << ( duplex ? "duplex, " : "" ) << rate << " Hz" << ( stallEvery ? ", callbacks that take too long" : "" ) << std::endl;
  bool open = openStream( player, outputUid, duplex ? inputUid : "-", rate, duplex ? playAndHear : play, loop, frames );
  loop->rate = rate;
  if ( rate > 48000 ) loop->interval *= 2;
  RtAudio recorder( api );
  loop->recorder = duplex ? &player : &recorder;
  unsigned int sameRate = rate;
  if ( open && stallEvery < 0 ) {
    // The next start must not use what was measured in this one.
    CHECK( player.startStream() == RTAUDIO_NO_ERROR );
    sleepMs( 900 );
    CHECK( player.stopStream() == RTAUDIO_NO_ERROR );
    loop->frame = loop->recorded = loop->sentFrame = 0;
    loop->sent = loop->heard = loop->calls = 0;
    loop->last = 0;
  }
  if ( open && CHECK( player.startStream() == RTAUDIO_NO_ERROR ) && ( duplex || ( openStream( recorder, "-", inputUid, sameRate, hear, loop, frames ) &&
       CHECK( recorder.startStream() == RTAUDIO_NO_ERROR ) ) ) ) {
    sleepMs( 10000 );
    // With JACK the recorder is connected to the player itself, and hears it
    // before the sound card does.
    const double early = api == RtAudio::UNIX_JACK ? 1e3 * player.getStreamLatency() / rate : 0;
    if ( !duplex ) recorder.closeStream();
    player.closeStream();
    std::vector<double> late;
    // After a long underrun WASAPI starts again, and a virtual cable has another
    // delay after each start. So compare the sounds of one start.
    double spread = 0, least = 0, most = 0;
    int skipped = 0, before = -1, part = -1;
    std::ostringstream order; // for a failure: which of the three has changed
    for ( int i=0; i<loop->heard; i++ ) {
      double best = 1e18;
      int sound = 0;
      for ( int k=0; k<loop->sent; k++ ) {
        const double difference = (double) (long long) ( loop->heardTime[i] - loop->sentTime[k] );
        if ( std::fabs( difference ) < std::fabs( best ) ) {
          best = difference;
          sound = k;
        }
      }
      if ( loop->heardTime[i] <= loop->sentTime[0] + 2000000000ull ) continue;
      // Its callback had no time, and this is the sound before or after it.
      if ( std::fabs( best ) / 1e9 > 0.5 * loop->interval / rate ) {
        skipped++;
        continue;
      }
      // A gap can cut a sound in two, and only its beginning has the time.
      if ( sound == before ) continue;
      before = sound;
      late.push_back( best / 1e6 + early );
      if ( loop->part[sound] != part ) least = most = late.back();
      part = loop->part[sound];
      least = std::min( least, late.back() );
      most = std::max( most, late.back() );
      spread = std::max( spread, most - least );
      const double played = (double) ( loop->sentTime[sound] - loop->sentTime[0] ) / 1e6, sent = 1e3 * sound * loop->interval / rate;
      const double heard = (double) ( loop->heardTime[i] - loop->sentTime[0] ) / 1e6;
      order << "  " << late.back() << " = heard " << heard - 1e3 * loop->heardFrame[i] / rate << " + " << 1e3 * loop->heardFrame[i] / rate - sent
            << " - played " << played - sent << std::endl;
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
                << " ms, in the middle " << late[late.size()/2] << "; " << skipped << " without a time; apart in one start by up to " << spread << " ms" << std::endl;
      // One for each callback that took too long, and for two underruns of a
      // busy test machine.
      CHECK( skipped <= 2 + ( stallEvery < 0 ? loop->calls / -stallEvery : 0 ) );
      CHECK( std::fabs( late.front() ) <= limitMs && std::fabs( late.back() ) <= limitMs );
      if ( !CHECK( spread <= spreadMs ) )
        std::cout << "  ms; by the line of the input, the frames between and the line of the output:" << std::endl << order.str();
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
    std::this_thread::sleep_for( std::chrono::seconds( 190 ) );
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
#if defined(__linux__)
    if ( api == RtAudio::LINUX_ALSA ) {
      testLoop( output, input, 0, limit, spread, false, 37 );
      std::cout << "a device that moves by whole periods" << std::endl;
      wholePeriods = true;
      testLoop( output, input, 0, limit, spread, false );
      testLoop( output, input, 0, limit, spread, true );
      wholePeriods = false;
    }
#endif
    if ( api != RtAudio::UNIX_JACK && api != RtAudio::LINUX_ALSA )
      for ( unsigned int rate : { 44100, 32000 } ) testLoop( output, input, rate, argc > 6 ? atof( argv[6] ) : limit, spread, false );
    // Here the packets of WASAPI often end in the middle of a buffer.
    if ( api == RtAudio::WINDOWS_WASAPI ) {
      testLoop( output, input, 96000, limit, spread, false, 0, 100 );
      testLoop( output, input, 0, limit, spread, false, -300 );
      testLoop( output, input, 0, limit, spread, true, -300 );
    }
  }
  else {
    if ( output != "-" ) testTimes( output, "-" );
    if ( output != "-" && api == RtAudio::LINUX_PULSE ) testRestart( output );
    if ( input != "-" ) testTimes( "-", input );
    if ( output != "-" && input != "-" ) testTimes( output, input );
    if ( api == RtAudio::WINDOWS_WASAPI && output != "-" ) testSilence( output, "-" );
    if ( api == RtAudio::WINDOWS_WASAPI && output != "-" && input != "-" ) testSilence( output, input );
    if ( api == RtAudio::LINUX_ALSA && output != "-" ) testStalls( output, "-" );
    if ( api == RtAudio::LINUX_ALSA && output != "-" && input != "-" ) testStalls( output, input );
  }
  std::cout << ( failures ? "FAILED" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
