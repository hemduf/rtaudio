/******************************************/
/*
  streamstops.cpp

  Tests the end of a stream: by the callback, by
  the application, and by both at the same time.
  It needs a device, but only plays silence,
  except for the last part.

  usage: streamstops <api> [seconds] [output uid] [input uid]
    api = the name of an API, as from audioprobe
    seconds = time for the random part (default = 5)
    output uid = the device, "" is the default one
    input uid = a device that records what the output
      plays, such as the monitor of a PulseAudio sink
      or a virtual cable. The test then looks for the
      end of the sound there. NEVER give a microphone:
      the signal is a strong ramp, and not for a
      real loudspeaker.
*/
/******************************************/

#include "RtAudio.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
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

template <typename Condition> static bool waitFor( Condition condition, int ms = 5000 )
{
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds( ms );
  while ( !condition() ) {
    if ( std::chrono::steady_clock::now() > end ) return false;
    sleepMs( 1 );
  }
  return true;
}

struct Events {
  std::atomic<int> callbacks, inside, errors, result, sleepUs;
  std::atomic<int> call;            // 1, 2 or 3: the callback calls stopStream(), abortStream() or closeStream()
  std::atomic<bool> closed;         // by the callback
  RtAudio *audio;
  std::string text;
  Events() : callbacks( 0 ), inside( 0 ), errors( 0 ), result( 0 ), sleepUs( 0 ), call( 0 ), closed( false ), audio( NULL ) {}

  RtAudioErrorCallback report()
  {
    return [this]( RtAudioErrorType type, const std::string &message ) {
      if ( type == RTAUDIO_WARNING ) return; // e.g. stopStream() when the callback was faster
      text = message;
      errors++;
    };
  }
};

static int silence( void *output, void *, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Events *events = static_cast<Events *>( data );
  events->inside++;
  if ( events->sleepUs ) std::this_thread::sleep_for( std::chrono::microseconds( events->sleepUs ) );
  if ( output ) memset( output, 0, frames * 2 * sizeof( float ) );
  events->audio->getStreamTimestamps();
  events->callbacks++;
  const int result = events->result, call = events->call.exchange( 0 );
  if ( call == 1 ) events->audio->stopStream();
  if ( call == 2 ) events->audio->abortStream();
  if ( call == 3 ) {
    events->audio->closeStream();
    events->audio->getStreamTimestamps(); // perhaps there is no stream now
    events->closed = true;
  }
  events->inside--;
  return result;
}

static RtAudio::Api api;
static std::string outputUid;

static unsigned int find( RtAudio &audio, const std::string &uid, bool input )
{
  if ( uid.empty() ) return input ? audio.getDefaultInputDevice() : audio.getDefaultOutputDevice();
  for ( unsigned int id : audio.getDeviceIds() ) {
    const RtAudio::DeviceInfo info = audio.getDeviceInfo( id );
    if ( info.uid == uid && ( input ? info.inputChannels : info.outputChannels ) > 0 ) return id;
  }
  return 0;
}

static RtAudioErrorType open( RtAudio &audio, Events &events, unsigned int frames = 256, bool interleaved = true )
{
  events.audio = &audio;
  RtAudio::StreamParameters output;
  output.deviceId = find( audio, outputUid, false );
  output.nChannels = 2;
  const unsigned int rate = audio.getDeviceInfo( output.deviceId ).preferredSampleRate;
  RtAudio::StreamOptions options;
  if ( !interleaved ) options.flags = RTAUDIO_NONINTERLEAVED;
  return audio.openStream( &output, NULL, RTAUDIO_FLOAT32, rate, &frames, &silence, &events, &options );
}

static void testRates()
{
  std::cout << "sample rates" << std::endl;
  Events events;
  RtAudio audio( api, events.report() );
  for ( int i=0; i<3; i++ ) {
    for ( unsigned int id : audio.getDeviceIds() ) {
      const std::vector<unsigned int> rates = audio.getDeviceInfo( id ).sampleRates;
      CHECK( std::set<unsigned int>( rates.begin(), rates.end() ).size() == rates.size() );
    }
  }
}

// The callback ends the stream, and the next start follows at once.
static void testCallbackStops()
{
  std::cout << "end by the callback" << std::endl;
  Events events;
  RtAudio audio( api, events.report() );
  if ( !CHECK( open( audio, events ) == RTAUDIO_NO_ERROR ) ) return;
  for ( int i=0; i<12; i++ ) {
    events.result = 0;
    events.callbacks = 0;
    if ( !CHECK( audio.startStream() == RTAUDIO_NO_ERROR ) ) return;
    CHECK( audio.isStreamRunning() );
    if ( !CHECK( waitFor( [&] { return events.callbacks > 4; } ) ) ) return;
    events.result = 1 + i % 2;
    CHECK( waitFor( [&] { return !audio.isStreamRunning(); } ) );
    if ( i % 4 < 2 ) sleepMs( 100 );
    if ( i % 4 == 1 ) {
      const int callbacks = events.callbacks;
      sleepMs( 50 );
      CHECK( events.callbacks == callbacks );
    }
    CHECK( audio.isStreamOpen() );
  }
  events.result = 0;
  events.callbacks = 0;
  CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
  CHECK( waitFor( [&] { return events.callbacks > 4; } ) );
  audio.closeStream();
  CHECK( !audio.isStreamOpen() );
  if ( !CHECK( events.errors == 0 ) ) std::cout << "  " << events.text << std::endl;
}

// The callback calls the functions itself, instead of giving a result. The
// stream ends the same way, and can be started again or closed.
static void testStopsInside()
{
  std::cout << "stops inside of the callback" << std::endl;
  Events events;
  for ( int i=0; i<6; i++ ) {
    RtAudio audio( api, events.report() );
    events.audio = &audio;
    if ( !CHECK( open( audio, events ) == RTAUDIO_NO_ERROR ) ) return;
    for ( int start=0; start<2; start++ ) {
      events.callbacks = 0;
      if ( !CHECK( audio.startStream() == RTAUDIO_NO_ERROR ) ) return;
      if ( !CHECK( waitFor( [&] { return events.callbacks > 4; } ) ) ) return;
      events.call = 1 + i % 2;
      if ( !CHECK( waitFor( [&] { return events.call == 0; } ) ) ) return;
      if ( start == 0 || i % 3 == 0 ) CHECK( waitFor( [&] { return !audio.isStreamRunning(); } ) );
    }
    if ( i < 4 ) { // otherwise the destructor does it
      audio.closeStream();
      CHECK( !audio.isStreamOpen() );
    }
  }
  if ( !CHECK( events.errors == 0 ) ) std::cout << "  " << events.text << std::endl;
}

struct Runs {
  std::atomic<int> inside, callbacks, run, old, call;
  std::atomic<bool> stopped;
  std::atomic<int> after;
  RtAudio *audio;
  Runs() : inside( 0 ), callbacks( 0 ), run( 0 ), old( 0 ), call( 0 ), stopped( false ), after( 0 ), audio( NULL ) {}
};

static int slowSilence( void *output, void *, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Runs *runs = static_cast<Runs *>( data );
  runs->inside++;
  const int run = runs->run;
  bool after = runs->stopped;
  const int call = runs->call.exchange( 0 );
  if ( call == 1 ) runs->audio->stopStream();
  if ( call == 2 ) runs->audio->abortStream();
  std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) );
  memset( output, 0, frames * 2 * sizeof( float ) );
  if ( runs->stopped ) after = true;
  if ( after ) runs->after++;
  if ( run != runs->run ) runs->old++; // it began before the last stop
  runs->callbacks++;
  runs->inside--;
  return 0;
}

// No callback runs when a stop has returned, and none of the time before it
// after the next start.
static void testNothingAfterStop()
{
  std::cout << "callbacks after a stop" << std::endl;
  Events events;
  Runs runs;
  RtAudio audio( api, events.report() );
  runs.audio = &audio;
  RtAudio::StreamParameters output;
  output.deviceId = find( audio, outputUid, false );
  output.nChannels = 2;
  unsigned int frames = 256;
  RtAudio::StreamOptions options;
  options.numberOfBuffers = 2; // a stop plays what waits
  if ( !CHECK( audio.openStream( &output, NULL, RTAUDIO_FLOAT32, audio.getDeviceInfo( output.deviceId ).preferredSampleRate, &frames, &slowSilence, &runs, &options ) == RTAUDIO_NO_ERROR ) ) return;
  const auto begin = std::chrono::steady_clock::now();
  int ran = 0;
  double longest = 0;
  for ( int i=0; i<200; i++ ) {
    const int callbacks = runs.callbacks;
    runs.stopped = false;
    runs.run++;
    if ( !CHECK( audio.startStream() == RTAUDIO_NO_ERROR ) ) return;
    if ( !CHECK( waitFor( [&] { return runs.callbacks > callbacks + 1; } ) ) ) return;
    std::this_thread::sleep_for( std::chrono::microseconds( i * 37 % 5000 ) );
    if ( i % 4 >= 2 ) { // the callback is faster, and still runs
      runs.call = 1 + i / 4 % 2;
      if ( !CHECK( waitFor( [&] { return !audio.isStreamRunning(); } ) ) ) return;
    }
    const auto stop = std::chrono::steady_clock::now();
    if ( i % 2 ) audio.abortStream();
    else audio.stopStream();
    runs.stopped = true;
    if ( runs.inside > 0 ) ran++;
    longest = std::max( longest, std::chrono::duration<double>( std::chrono::steady_clock::now() - stop ).count() );
  }
  sleepMs( 50 );
  std::cout << "  200 stops in " << std::chrono::duration<double>( std::chrono::steady_clock::now() - begin ).count() << " s, the longest took " << longest * 1000 << " ms, "
            << ran << " with a callback that still ran, " << runs.after << " callbacks after a stop, " << runs.old << " that reached the next start" << std::endl;
  CHECK( ran == 0 );
  CHECK( runs.after == 0 );
  CHECK( runs.old == 0 );
  if ( !CHECK( events.errors == 0 ) ) std::cout << "  " << events.text << std::endl;
}

// Two callbacks stop the streams of each other, while the application stops
// both and waits for the callbacks.
static void testStopsOfEachOther()
{
  if ( api != RtAudio::LINUX_ALSA && api != RtAudio::LINUX_PULSE ) return;
  std::cout << "two callbacks that stop the streams of each other" << std::endl;
  struct Pair { RtAudio *audio[2]; std::atomic<int> inside, done; std::atomic<bool> go; };
  for ( int i=0; i<6; i++ ) {
    Events events;
    Pair pair = { { NULL, NULL }, { 0 }, { 0 }, { false } };
    RtAudio one( api, events.report() ), two( api, events.report() );
    pair.audio[0] = &one;
    pair.audio[1] = &two;
    for ( RtAudio *audio : pair.audio ) {
      RtAudio::StreamParameters output;
      output.deviceId = find( *audio, outputUid, false );
      output.nChannels = 2;
      unsigned int frames = 256;
      if ( !CHECK( audio->openStream( &output, NULL, RTAUDIO_FLOAT32, 48000, &frames, []( void *samples, void *, unsigned int count, double, RtAudioStreamStatus, void *data ) {
        Pair *streams = static_cast<Pair *>( data );
        memset( samples, 0, count * 2 * sizeof( float ) );
        streams->inside++;
        while ( !streams->go ) sleepMs( 1 );
        streams->audio[0]->stopStream();
        streams->audio[1]->stopStream();
        streams->done++;
        return 0;
      }, &pair ) == RTAUDIO_NO_ERROR ) ) return;
    }
    CHECK( one.startStream() == RTAUDIO_NO_ERROR );
    CHECK( two.startStream() == RTAUDIO_NO_ERROR );
    CHECK( waitFor( [&] { return pair.inside == 2; } ) );
    std::vector<std::thread> threads;
    std::atomic<int> stopped( 0 );
    if ( i % 2 ) {
      for ( RtAudio *audio : pair.audio ) threads.push_back( std::thread( [&stopped, audio] { audio->stopStream(); stopped++; } ) );
      CHECK( waitFor( [&] { return !one.isStreamRunning() && !two.isStreamRunning(); } ) );
      sleepMs( 20 );
      CHECK( stopped == 0 );
    }
    pair.go = true;
    if ( !CHECK( waitFor( [&] { return pair.done == 2 && stopped == (int) threads.size(); } ) ) ) {
      std::cout << "FAILED: they wait for each other" << std::endl;
      std::_Exit( 1 ); // nothing can close these streams
    }
    for ( std::thread &thread : threads ) thread.join();
    CHECK( events.errors == 0 );
  }
}

// Where the callback cannot close its stream, that stream goes on.
static void testCloseInside()
{
  if ( api == RtAudio::LINUX_OSS || api == RtAudio::WINDOWS_ASIO || api == RtAudio::WINDOWS_DS ) return;
  std::cout << "closeStream() inside of the callback" << std::endl;
  Events events;
  RtAudio audio( api, events.report() );
  events.audio = &audio;
  if ( !CHECK( open( audio, events ) == RTAUDIO_NO_ERROR ) ) return;
  CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
  events.call = 3;
  CHECK( waitFor( [&] { return events.closed.load(); } ) );
  if ( api != RtAudio::MACOSX_CORE ) {
    const int callbacks = events.callbacks;
    CHECK( waitFor( [&] { return events.callbacks > callbacks + 4; } ) );
    CHECK( audio.isStreamRunning() );
  }
  if ( api != RtAudio::MACOSX_CORE ) audio.closeStream();
  CHECK( !audio.isStreamOpen() );
  CHECK( events.errors == 0 );
}

// Nothing of a stream that could not be opened stays behind.
static void testFailedOpen()
{
  std::cout << "open that fails" << std::endl;
  Events events;
  RtAudio audio( api, events.report() );
  RtAudio::StreamParameters output;
  output.deviceId = find( audio, outputUid, false );
  output.nChannels = 2;
  unsigned int frames = 256;
  const RtAudioErrorType result = audio.openStream( &output, NULL, RTAUDIO_FLOAT32, 100000000, &frames, &silence, &events );
  std::cout << "  result " << result << std::endl;
  // Some systems convert each rate.
  if ( result == RTAUDIO_NO_ERROR ) audio.closeStream();
  else CHECK( events.errors == 1 );
  CHECK( !audio.isStreamOpen() );
  CHECK( open( audio, events ) == RTAUDIO_NO_ERROR );
  audio.closeStream();
}

// All functions at random moments, while the callback ends the stream too.
static void testRandom( double seconds )
{
  std::cout << "random stops" << std::endl;
  std::mt19937 random( 1822 );
  int rounds = 0;
  const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>( seconds );
  while ( std::chrono::steady_clock::now() < end ) {
    Events events;
    {
      RtAudio audio( api, events.report() );
      for ( int opened=0; opened<3; opened++ ) {
        if ( !CHECK( open( audio, events, random() % 2 ? 128 : 1024, random() % 2 ) == RTAUDIO_NO_ERROR ) ) return;
        for ( int i=0; i<4; i++ ) {
          events.result = 0;
          events.sleepUs = random() % 4 == 0 ? random() % 8000 : 0;
          CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
          std::this_thread::sleep_for( std::chrono::microseconds( random() % 20000 ) );
          if ( random() % 3 ) events.result = 1 + random() % 2;
          std::this_thread::sleep_for( std::chrono::microseconds( random() % 10000 ) );
          const int action = random() % 4;
          if ( action == 0 ) audio.stopStream();
          else if ( action == 1 ) audio.abortStream();
          else if ( action == 2 ) break;
          if ( audio.isStreamRunning() ) audio.stopStream();
        }
        if ( opened == 2 && random() % 2 ) break; // the destructor ends it
        audio.closeStream();
        CHECK( !audio.isStreamOpen() );
        CHECK( events.inside == 0 );
        const int callbacks = events.callbacks;
        sleepMs( 5 );
        CHECK( events.callbacks == callbacks );
      }
    }
    CHECK( events.inside == 0 );
    const int callbacks = events.callbacks;
    sleepMs( 5 );
    CHECK( events.callbacks == callbacks );
    if ( !CHECK( events.errors == 0 ) ) std::cout << "  " << events.text << std::endl;
    ++rounds;
  }
  std::cout << "  " << rounds << " rounds" << std::endl;
}

#if defined(_WIN32)
static size_t usedMemory()
{
  PROCESS_MEMORY_COUNTERS_EX counters;
  K32GetProcessMemoryInfo( GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *) &counters, sizeof( counters ) );
  return counters.PrivateUsage;
}

// Each start needs a buffer of 256 kB here, and must not keep that of the
// start before. The other systems have a leak checker for this.
static void testMemory()
{
  std::cout << "memory of many starts" << std::endl;
  Events events;
  RtAudio audio( api, events.report() );
  if ( !CHECK( open( audio, events, 32768 ) == RTAUDIO_NO_ERROR ) ) return;
  size_t before = 0;
  for ( int i=0; i<130; i++ ) {
    if ( i == 30 ) before = usedMemory();
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    sleepMs( 5 );
    audio.stopStream();
  }
  const double grown = ( (double) usedMemory() - (double) before ) / 1e6;
  std::cout << "  " << grown << " MB more after 100 starts" << std::endl;
  CHECK( grown < 8 );
}
#endif

// ---- What the end of a stream sounds like

struct Signal {
  long total;                       // frames that the callback gives before it ends the stream
  int result;                       // with which it ends the stream
  std::atomic<long> given, recorded;
  std::atomic<bool> begin;          // silence is played until then
  std::atomic<bool> after;          // a buffer from after the end was heard
  std::vector<float> heard;
  std::atomic<size_t> count;
  RtAudio *player;                  // to be stopped by the callback with the result 3
  Signal( long frames, int end, RtAudio *audio ) : total( frames ), result( end ), given( 0 ), recorded( 0 ), begin( false ), after( false ), heard( 2 * frames ), count( 0 ), player( audio ) {}
};

// The level says which frame it is, also when the system changes the rate.
static int play( void *output, void *, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Signal *signal = static_cast<Signal *>( data );
  float *samples = (float *) output;
  if ( !signal->begin ) {
    memset( output, 0, frames * 2 * sizeof( float ) );
    return 0;
  }
  if ( signal->result == 3 && signal->given >= signal->total ) {
    // The buffer still has the last output, which must not be heard again.
    signal->player->abortStream();
    return 0;
  }
  for ( unsigned int i=0; i<frames; i++, signal->given++ )
    samples[2*i] = samples[2*i+1] = signal->given < signal->total ? 0.25f + 0.2f * signal->given / signal->total : -0.25f;
  return signal->given >= signal->total && signal->result < 3 ? signal->result : 0;
}

static int record( void *, void *input, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Signal *signal = static_cast<Signal *>( data );
  for ( unsigned int i=0; i<frames; i++ ) {
    const float value = ( (const float *) input )[2*i];
    if ( value > 0.2f && signal->count < signal->heard.size() ) signal->heard[signal->count++] = value;
    if ( value < -0.2f ) signal->after = true;
  }
  signal->recorded += frames;
  return 0;
}

// With the result 1, all that the callback has given is played, and then
// nothing else. With 2, the end may be cut, but nothing is played twice. With 3,
// the callback calls abortStream() and gives no output.
static void testEnd( const std::string &inputUid, int result )
{
  std::cout << "end of the sound, result " << result << std::endl;
  int complete = 0, disturbed = 0, late = 0;
  for ( int round=0; complete<5 && round<10; round++ ) {
    Events events;
    RtAudio player( api, events.report() );
    RtAudio::StreamParameters output, input;
    output.deviceId = find( player, outputUid, false );
    output.nChannels = input.nChannels = 2;
    const RtAudio::DeviceInfo device = player.getDeviceInfo( output.deviceId );
    const unsigned int rate = device.preferredSampleRate;
    unsigned int frames = 256, inputFrames = 256;
    Signal signal( ( 40 + round ) * 256, result, &player );
    if ( !CHECK( player.openStream( &output, NULL, RTAUDIO_FLOAT32, rate, &frames, &play, &signal ) == RTAUDIO_NO_ERROR ) ) return;
    // With JACK, the player can be the input.
    RtAudio recorder( api, events.report() );
    input.deviceId = find( recorder, inputUid, true );
    if ( !CHECK( recorder.openStream( NULL, &input, RTAUDIO_FLOAT32, rate, &inputFrames, &record, &signal ) == RTAUDIO_NO_ERROR ) ) return;
    if ( !CHECK( frames == 256 ) ) return;
    // The player is first, because some systems give no input before.
    CHECK( player.startStream() == RTAUDIO_NO_ERROR );
    CHECK( recorder.startStream() == RTAUDIO_NO_ERROR );
    CHECK( waitFor( [&] { return signal.recorded > (long) rate / 2; } ) );
    signal.begin = true;
    CHECK( waitFor( [&] { return !player.isStreamRunning(); } ) );
    sleepMs( 500 );
    recorder.closeStream();
    CHECK( signal.given == signal.total ); // no callback after the end
    CHECK( !signal.after );
    if ( !CHECK( events.errors == 0 ) ) std::cout << "  " << events.text << std::endl;

    // The edges are not exact where the system changes the rate, so the
    // sound is located by what is in the middle of it.
    const long heard = (long) signal.count, edge = 64;
    if ( !CHECK( heard > 1000 ) ) continue;
    const auto position = [&]( long i ) { return ( signal.heard[i] - 0.25 ) / 0.2 * signal.total; };
    const long first = std::lround( position( heard / 2 ) - heard / 2 );
    long wrong = 0, where = 0;
    for ( long i=edge; i<heard-edge; i++ )
      if ( std::fabs( position( i ) - first - i ) >= 4 && wrong++ == 0 ) where = i;
    const long missing = signal.total - first - heard;
    if ( result >= 2 ) {
      // Windows fades the sound out, so the level alone says nothing: a
      // part that is played again also rises like the first time. The
      // start is left out, because its edge can overshoot.
      long again = 0;
      double newest = position( heard / 2 );
      for ( long i=heard/2+1; i<heard; i++ ) {
        const double step = position( i ) - position( i-1 );
        if ( position( i ) < newest - 4 && step > 0.5 && step < 1.5 ) ++again;
        newest = std::max( newest, position( i ) );
      }
      std::cout << "  " << heard << " of " << signal.total << " frames, " << again << " played again" << std::endl;
      if ( CHECK( again <= 4 ) ) ++complete;
      continue;
    }
    std::cout << "  " << heard << " of " << signal.total << " frames, " << first << " missing at the start, " << missing
              << " at the end";
    if ( wrong ) std::cout << ", " << wrong << " others in the middle, from " << where << ": " << std::lround( position( where ) - first );
    std::cout << std::endl;
    // A busy machine can lose samples in the middle, and at the start of the
    // sound, because the stream runs before it. Such a round says nothing
    // about the end and is done again; all others must be right, and at
    // least half of all rounds. The start may be missing in two of them.
    // The loopback driver of Linux (snd-aloop) mixes up some of the last 200
    // frames or so when it drains, also for a program without RtAudio.
    const bool driver = api == RtAudio::LINUX_ALSA && device.name.find( "Loopback" ) != std::string::npos
                        && where >= heard - 256 && wrong <= 160;
    if ( std::labs( first ) > 4 ) ++late;
    if ( ( wrong && !driver ) || std::labs( first ) > 4 ) ++disturbed;
    else if ( CHECK( std::labs( missing ) <= 4 ) ) ++complete;
  }
  std::cout << "  " << complete << " rounds complete, " << disturbed << " with samples lost before the end" << std::endl;
  CHECK( complete == 5 );
  CHECK( late <= 2 );
}

int main( int argc, char *argv[] )
{
  if ( argc < 2 ) {
    std::cout << "usage: streamstops <api> [seconds] [output uid] [input uid]\n";
    return 2;
  }
  api = RtAudio::getCompiledApiByName( argv[1] );
  if ( api == RtAudio::UNSPECIFIED ) {
    std::cout << "no API " << argv[1] << std::endl;
    return 2;
  }
  const double seconds = argc > 2 ? atof( argv[2] ) : 5.0;
  if ( argc > 3 ) outputUid = argv[3];

  std::thread( [seconds] { // a hang is a failure
    std::this_thread::sleep_for( std::chrono::duration<double>( seconds + 90 ) );
    std::cout << "FAILED: hangs" << std::endl;
    std::_Exit( 1 );
  } ).detach();

  {
    Events events;
    RtAudio audio( api, events.report() );
    if ( find( audio, outputUid, false ) == 0 ) {
      std::cout << "No output device: skipped." << std::endl;
      return 77;
    }
  }

  testRates();
  testCallbackStops();
  testStopsInside();
  testNothingAfterStop();
  testStopsOfEachOther();
  testCloseInside();
  testFailedOpen();
  testRandom( seconds );
#if defined(_WIN32)
  testMemory();
#endif
  if ( argc > 4 ) {
    testEnd( argv[4], 1 );
    testEnd( argv[4], 2 );
    testEnd( argv[4], 3 );
  }

  std::cout << ( failures ? "FAILED" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
