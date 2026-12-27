/******************************************/
/*
  alsalost.cpp

  Checks what RtAudio does when an ALSA device is gone, without a sound
  card: the functions below stand in front of those of the ALSA library.
  The device is its "null" plug-in, and from a chosen moment on every call
  on it gives -ENODEV, as the kernel does for a card that was unplugged.

  It also checks that no callback runs when the stream was stopped, and
  that threads and callbacks that use the same streams do not wait for
  each other.

  For the last tests they play a sound card with an output and an input,
  which can report an underrun or an overrun, and whose input can have a
  clock of its own.

  usage: alsalost [seconds]
    seconds = time for the calls at random (default = 5)
*/
/******************************************/

#include "RtAudio.h"
#include "rtaudio_c.h"

#include <alsa/asoundlib.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/resource.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

static std::atomic<bool> gone( false );
static std::atomic<bool> noInput( false );
static std::atomic<bool> slowOpen( false );
static std::atomic<bool> badDevice( false );
static std::atomic<bool> noThreads( false );
static std::atomic<int> opened( 0 );
static std::atomic<int> stops( 0 ); // calls that stop a device

template <typename Function> static Function next( const char *name )
{
  return reinterpret_cast<Function>( dlsym( RTLD_NEXT, name ) );
}

// A card whose two directions run with the steady clock at 48 kHz, for a duplex
// stream. As with RtAudio, a device that is not served in time goes on.
struct Card {
  typedef std::chrono::steady_clock Clock;
  struct Side {
    bool running, failed;
    Clock::time_point start;
    long place; // frames written or read since the start
  };
  std::mutex mutex;
  Side side[2];  // output, input
  bool linked;
  long buffer;   // frames of the buffer of a device
  long inputBuffer; // the same for the input, or zero for the same number
  long together; // the input comes in parts of so many frames
  long steps;    // the place of the output moves by so many frames
  int lateReads; // reads that return some milliseconds late: none, one, or two of 60
  long taken;    // frames that the output takes from the buffer before they are played
  double speed;  // of the clock of the input
  bool beat;     // the output takes a buffer in advance now and then
  int fail;      // the direction that fails with the next call, or -1
  long given;    // frames of the input since the card was made, which have these numbers
  int empty;     // times that the output came too late
  int damaged;   // times that newer input was written over what is read
  int begins;    // of the output
  int silences;  // buffers of silence
  long reads;    // so far
  long way;      // frames from the input to the output, of the last buffer
  Card() : linked( false ), buffer( 1024 ), inputBuffer( 0 ), together( 1 ), steps( 1 ), lateReads( 0 ), taken( 0 ), speed( 1 ), beat( false ), fail( -1 ), given( 0 ), empty( 0 ), damaged( 0 ), begins( 0 ), silences( 0 ), reads( 0 ), way( 0 ) { side[0] = side[1] = Side(); }

  long now( int i ) const
  {
    if ( !side[i].running ) return 0;
    const long frames = (long) ( std::chrono::duration<double>( Clock::now() - side[i].start ).count() * 48000 * ( i ? speed : 1 ) );
    if ( i ) return frames / together * together;
    // The beat begins and ends between two writes, not at the time of one.
    return frames / steps * steps + ( beat && ( frames + 64 ) / 256 % 48 > 45 ? 300 : taken );
  }
  void reset( int i )
  {
    for ( int k=0; k<2; k++ )
      if ( linked || k == i ) side[k] = Side();
  }
  void begin( int i )
  {
    const Clock::time_point time = Clock::now();
    if ( side[i].running ) return;
    if ( linked || i == 0 ) begins++;
    for ( int k=0; k<2; k++ )
      if ( linked || k == i ) { side[k].running = true; side[k].start = time; }
  }
  bool fails( int i )
  {
    if ( fail == i ) {
      fail = -1;
      for ( int k=0; k<2; k++ )
        if ( linked || k == i ) { side[k].running = false; side[k].failed = true; }
    }
    return side[i].failed;
  }
  snd_pcm_sframes_t transfer( int i, float *samples, long frames )
  {
    if ( i == 1 && lateReads && ++reads > 60 && ( lateReads == 1 ? reads == 79 : reads % 60 == 19 || reads % 60 == 39 ) ) {
      // The input is there, but the system does not wake this thread. Not at
      // the start, where one more buffer of silence would make up for it.
      std::this_thread::sleep_for( std::chrono::milliseconds( 12 + reads % 3 ) );
    }
    std::unique_lock<std::mutex> lock( mutex );
    if ( fails( i ) ) return -EPIPE;
    if ( i == 0 ) {
      const long waiting = side[0].place - now( 0 );
      if ( waiting < 0 ) empty++;
      if ( samples[0] == 0 ) silences++;
      else way = waiting + now( 1 ) - side[1].place + frames;
      side[0].place += frames;
    }
    begin( i );
    // Until the input is there, or the output has room.
    const long until = i ? side[1].place + frames : side[0].place - buffer;
    while ( now( i ) < until ) {
      lock.unlock();
      std::this_thread::sleep_for( std::chrono::microseconds( 100 ) );
      lock.lock();
      if ( !side[i].running ) return -EPIPE;
    }
    if ( i == 1 ) {
      if ( now( 1 ) - side[1].place > ( inputBuffer ? inputBuffer : buffer ) ) damaged++;
      side[1].place += frames;
      for ( long k=0; k<frames; k++ ) samples[2*k] = samples[2*k+1] = (float) ++given;
    }
    return frames;
  }
};
static std::atomic<Card *> card( nullptr );

extern "C" {

int snd_pcm_link( snd_pcm_t *one, snd_pcm_t *two )
{
  if ( card ) return card.load()->linked ? 0 : -EINVAL;
  static auto original = next<int ( * )( snd_pcm_t *, snd_pcm_t * )>( "snd_pcm_link" );
  return original( one, two );
}

snd_pcm_state_t snd_pcm_state( snd_pcm_t *pcm )
{
  if ( Card *c = card ) {
    std::lock_guard<std::mutex> lock( c->mutex );
    const Card::Side &side = c->side[snd_pcm_stream( pcm )];
    return side.failed ? SND_PCM_STATE_XRUN : side.running ? SND_PCM_STATE_RUNNING : SND_PCM_STATE_PREPARED;
  }
  static auto original = next<snd_pcm_state_t ( * )( snd_pcm_t * )>( "snd_pcm_state" );
  return original( pcm );
}

int snd_pcm_delay( snd_pcm_t *pcm, snd_pcm_sframes_t *frames )
{
  if ( Card *c = card ) {
    std::lock_guard<std::mutex> lock( c->mutex );
    const int i = snd_pcm_stream( pcm );
    if ( c->side[i].failed ) return -EPIPE;
    *frames = i ? c->now( 1 ) - c->side[1].place : c->side[0].place - c->now( 0 ) + c->taken;
    return 0;
  }
  static auto original = next<int ( * )( snd_pcm_t *, snd_pcm_sframes_t * )>( "snd_pcm_delay" );
  return original( pcm, frames );
}

snd_pcm_sframes_t snd_pcm_avail( snd_pcm_t *pcm )
{
  if ( Card *c = card ) {
    std::lock_guard<std::mutex> lock( c->mutex );
    const int i = snd_pcm_stream( pcm );
    if ( c->side[i].failed ) return -EPIPE;
    return i ? c->now( 1 ) - c->side[1].place : c->buffer - ( c->side[0].place - c->now( 0 ) );
  }
  static auto original = next<snd_pcm_sframes_t ( * )( snd_pcm_t * )>( "snd_pcm_avail" );
  return original( pcm );
}

int snd_pcm_get_params( snd_pcm_t *pcm, snd_pcm_uframes_t *buffer, snd_pcm_uframes_t *period )
{
  static auto original = next<int ( * )( snd_pcm_t *, snd_pcm_uframes_t *, snd_pcm_uframes_t * )>( "snd_pcm_get_params" );
  const int result = original( pcm, buffer, period );
  if ( Card *c = card ) *buffer = snd_pcm_stream( pcm ) == SND_PCM_STREAM_CAPTURE && c->inputBuffer ? c->inputBuffer : c->buffer;
  return result;
}

snd_pcm_type_t snd_pcm_type( snd_pcm_t *pcm )
{
  if ( card ) return SND_PCM_TYPE_HW;
  static auto original = next<snd_pcm_type_t ( * )( snd_pcm_t * )>( "snd_pcm_type" );
  return original( pcm );
}

int snd_ctl_open( snd_ctl_t **ctl, const char *name, int )
{
  *ctl = NULL;
  return strcmp( name, "default" ) == 0 ? 0 : -ENOENT;
}

int snd_ctl_close( snd_ctl_t * ) { return 0; }

int snd_card_next( int *card ) { *card = -1; return 0; }

int snd_pcm_open( snd_pcm_t **pcm, const char *, snd_pcm_stream_t stream, int mode )
{
  if ( gone || ( noInput && stream == SND_PCM_STREAM_CAPTURE ) ) return -ENODEV;
  if ( slowOpen ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
  static auto original = next<int ( * )( snd_pcm_t **, const char *, snd_pcm_stream_t, int )>( "snd_pcm_open" );
  const int result = original( pcm, "null", stream, mode );
  if ( result == 0 ) opened++;
  return result;
}

int snd_pcm_close( snd_pcm_t *pcm )
{
  static auto original = next<int ( * )( snd_pcm_t * )>( "snd_pcm_close" );
  opened--;
  return original( pcm );
}

static snd_pcm_sframes_t transfer( snd_pcm_uframes_t frames )
{
  std::this_thread::sleep_for( std::chrono::microseconds( 500 ) );
  if ( gone ) return -ENODEV;
  return (snd_pcm_sframes_t) frames;
}

snd_pcm_sframes_t snd_pcm_writei( snd_pcm_t *, const void *samples, snd_pcm_uframes_t frames )
{
  if ( Card *c = card ) return c->transfer( 0, static_cast<float *>( const_cast<void *>( samples ) ), frames );
  return transfer( frames );
}

snd_pcm_sframes_t snd_pcm_readi( snd_pcm_t *, void *samples, snd_pcm_uframes_t frames )
{
  if ( Card *c = card ) return c->transfer( 1, static_cast<float *>( samples ), frames );
  return transfer( frames );
}


int pthread_create( pthread_t *thread, const pthread_attr_t *attributes, void *( *function )( void * ), void *data )
{
  if ( noThreads ) return EAGAIN;
  static auto original = next<int ( * )( pthread_t *, const pthread_attr_t *, void *( * )( void * ), void * )>( "pthread_create" );
  return original( thread, attributes, function, data );
}

int snd_pcm_prepare( snd_pcm_t *pcm )
{
  if ( gone ) return -ENODEV;
  if ( badDevice ) return -EINVAL;
  if ( Card *c = card ) {
    std::lock_guard<std::mutex> lock( c->mutex );
    c->reset( snd_pcm_stream( pcm ) );
    return 0;
  }
  static auto original = next<int ( * )( snd_pcm_t * )>( "snd_pcm_prepare" );
  return original( pcm );
}

int snd_pcm_drain( snd_pcm_t *pcm )
{
  stops++;
  if ( gone ) return -ENODEV;
  if ( Card *c = card ) {
    std::lock_guard<std::mutex> lock( c->mutex );
    c->reset( snd_pcm_stream( pcm ) );
    return 0;
  }
  static auto original = next<int ( * )( snd_pcm_t * )>( "snd_pcm_drain" );
  return original( pcm );
}

int snd_pcm_drop( snd_pcm_t *pcm )
{
  stops++;
  if ( gone ) return -ENODEV;
  if ( Card *c = card ) {
    std::lock_guard<std::mutex> lock( c->mutex );
    c->reset( snd_pcm_stream( pcm ) );
    return 0;
  }
  static auto original = next<int ( * )( snd_pcm_t * )>( "snd_pcm_drop" );
  return original( pcm );
}

} // extern "C"

static int failures = 0;
static bool check( bool condition, int line, const char *text )
{
  if ( !condition ) { failures++; std::cout << "FAILED, line " << line << ": " << text << std::endl; }
  return condition;
}
#define CHECK( condition ) check( condition, __LINE__, #condition )

static void sleepMs( int ms ) { std::this_thread::sleep_for( std::chrono::milliseconds( ms ) ); }

template <typename Condition> static bool waitFor( Condition condition, int ms = 3000 )
{
  for ( int i=0; i<ms; i++ ) {
    if ( condition() ) return true;
    sleepMs( 1 );
  }
  return false;
}

struct Events {
  std::atomic<int> callbacks, lost, others, inside, sleep, result;
  std::atomic<bool> insideAtReport;
  std::string text;
  Events() : callbacks( 0 ), lost( 0 ), others( 0 ), inside( 0 ), sleep( 0 ), result( 0 ), insideAtReport( false ) {}

  RtAudioErrorCallback errors()
  {
    return [this]( RtAudioErrorType type, const std::string &message ) {
      if ( type != RTAUDIO_DEVICE_DISCONNECT ) { text = message; others++; return; }
      insideAtReport = inside > 0;
      lost++;
    };
  }
};

static int callback( void *, void *, unsigned int, double, RtAudioStreamStatus, void *data )
{
  Events *events = static_cast<Events *>( data );
  events->inside++;
  if ( events->sleep ) sleepMs( events->sleep );
  events->callbacks++;
  const int result = events->result;
  events->inside--;
  return result;
}

enum { OUTPUT = 1, INPUT = 2 };

static RtAudioErrorType open( RtAudio &audio, Events &events, int directions, const std::string &name = "" )
{
  RtAudio::StreamParameters output, input;
  output.deviceId = audio.getDefaultOutputDevice();
  output.nChannels = 2;
  input.deviceId = audio.getDefaultInputDevice();
  input.nChannels = 2;
  unsigned int frames = 256;
  RtAudio::StreamOptions options;
  options.streamName = name;
  return audio.openStream( directions & OUTPUT ? &output : NULL, directions & INPUT ? &input : NULL,
                           RTAUDIO_FLOAT32, 48000, &frames, callback, &events, &options );
}

static void checkLost( RtAudio &audio, Events &events )
{
  CHECK( waitFor( [&] { return events.lost > 0; } ) );
  CHECK( !audio.isStreamOpen() );
  CHECK( !events.insideAtReport );
  const int callbacks = events.callbacks;
  sleepMs( 50 );
  CHECK( events.callbacks == callbacks );
  CHECK( events.lost == 1 );
  CHECK( opened == 0 );
  gone = false;
}

static double cpuSeconds()
{
  struct rusage usage;
  getrusage( RUSAGE_SELF, &usage );
  return usage.ru_utime.tv_sec + usage.ru_stime.tv_sec + ( usage.ru_utime.tv_usec + usage.ru_stime.tv_usec ) / 1e6;
}

// The thread that reports a loss is there before it is needed.
static void testNoThreads()
{
  std::cout << "no more threads" << std::endl;
  for ( int directions = OUTPUT; directions <= ( OUTPUT | INPUT ); directions++ ) {
    Events events;
    RtAudio audio( RtAudio::LINUX_ALSA, events.errors() );
    audio.getDeviceIds();
    noThreads = true;
    CHECK( open( audio, events, directions ) == RTAUDIO_THREAD_ERROR );
    CHECK( !audio.isStreamOpen() );
    CHECK( opened == 0 );
    noThreads = false;
    CHECK( open( audio, events, directions ) == RTAUDIO_NO_ERROR );
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( waitFor( [&] { return events.callbacks > 5; } ) );
    events.others = 0;
    noThreads = true;
    gone = true;
    checkLost( audio, events );
    noThreads = false;
  }
}

static void testFailedStart()
{
  std::cout << "a start that fails" << std::endl;
  Events events;
  RtAudio audio( RtAudio::LINUX_ALSA, events.errors() );
  CHECK( open( audio, events, OUTPUT ) == RTAUDIO_NO_ERROR );
  CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
  CHECK( audio.stopStream() == RTAUDIO_NO_ERROR );
  // The start of a stream that was stopped prepares the device.
  badDevice = true;
  const RtAudioErrorType result = audio.startStream();
  badDevice = false;
  CHECK( result == RTAUDIO_SYSTEM_ERROR );
  CHECK( !audio.isStreamRunning() );
  CHECK( audio.isStreamOpen() );
  const double before = cpuSeconds();
  sleepMs( 300 );
  const double used = cpuSeconds() - before;
  std::cout << "  " << used * 1000 << " ms of CPU time in 300 ms" << std::endl;
  CHECK( used < 0.05 );
  const int callbacks = events.callbacks;
  CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
  CHECK( waitFor( [&] { return events.callbacks > callbacks + 5; } ) );
}

struct Stops {
  std::atomic<int> callbacks, inside, sleepUs;
  std::atomic<int> call, lateCall, result; // 1: stop, 2: abort; at the begin of a callback, at its end, and as its result
  // The callback and the application can meet before both stop the stream.
  std::atomic<int> meet;     // 0: the next callback waits, 1: it does, 2: the application stops the stream now, 3: no callback stops it
  std::atomic<int> insideRun; // the run in which the callback began that is inside, or 0
  std::atomic<int> run;      // starts of the stream so far
  std::atomic<bool> stopped; // from the end of stopStream() to the next start
  std::atomic<int> after;    // callbacks that ran then
  std::atomic<int> old;      // callbacks that began in one run and ended in the next one
  RtAudio *audio;
  Stops() : callbacks( 0 ), inside( 0 ), sleepUs( 0 ), call( 0 ), lateCall( 0 ), result( 0 ), meet( 2 ), insideRun( 0 ), run( 0 ), stopped( false ), after( 0 ), old( 0 ), audio( NULL ) {}
};

static int stopsCallback( void *, void *, unsigned int, double, RtAudioStreamStatus, void *data )
{
  Stops *test = static_cast<Stops *>( data );
  test->inside++;
  const int run = test->run;
  test->insideRun = run;
  int call = test->call.exchange( 0 );
  bool after = test->stopped;
  if ( call == 1 ) test->audio->stopStream();
  if ( call == 2 ) test->audio->abortStream();
  std::this_thread::sleep_for( std::chrono::microseconds( test->sleepUs ) );
  if ( test->stopped ) after = true;
  const bool mayStop = test->meet == 0 || test->meet == 2;
  if ( test->meet == 0 ) {
    test->meet = 1;
    while ( test->meet == 1 ) {}
  }
  call = mayStop ? test->lateCall.exchange( 0 ) : 0;
  if ( call == 1 ) test->audio->stopStream();
  if ( call == 2 ) test->audio->abortStream();
  const int result = mayStop ? test->result.exchange( 0 ) : 0;
  if ( after ) test->after++;
  if ( run != test->run ) test->old++;
  test->callbacks++;
  test->insideRun = 0;
  test->inside--;
  return result;
}

static bool openStops( RtAudio &audio, Stops &test, int directions )
{
  RtAudio::StreamParameters output, input;
  output.deviceId = audio.getDefaultOutputDevice();
  input.deviceId = audio.getDefaultInputDevice();
  output.nChannels = input.nChannels = 2;
  unsigned int frames = 256;
  test.audio = &audio;
  return audio.openStream( directions & OUTPUT ? &output : NULL, directions & INPUT ? &input : NULL,
                           RTAUDIO_FLOAT32, 48000, &frames, stopsCallback, &test ) == RTAUDIO_NO_ERROR;
}

// No callback runs when stopStream() or abortStream() has returned, and none of
// the time before a start runs after it. A callback that stops the stream does
// not wait for itself.
static void testStops()
{
  const auto quiet = []( RtAudioErrorType, const std::string & ) {};
  std::cout << "stops while a slow callback runs" << std::endl;
  for ( int i=0; i<12; i++ ) {
    const int directions = 1 + i % 3;
    const bool abort = i % 2 != 0;
    Stops test;
    RtAudio audio( RtAudio::LINUX_ALSA, quiet );
    CHECK( openStops( audio, test, directions ) );
    test.sleepUs = 30000;
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( waitFor( [&] { return test.inside > 0; } ) );
    CHECK( ( abort ? audio.abortStream() : audio.stopStream() ) == RTAUDIO_NO_ERROR );
    test.stopped = true;
    CHECK( test.inside == 0 );
    sleepMs( 50 );
    CHECK( test.after == 0 );
  }

  std::cout << "a start while the callback still runs that has stopped the stream" << std::endl;
  for ( int i=0; i<12; i++ ) {
    const bool start = i % 4 < 2;
    Stops test;
    RtAudio audio( RtAudio::LINUX_ALSA, quiet );
    CHECK( openStops( audio, test, OUTPUT ) );
    test.run = 1;
    test.sleepUs = 30000;
    test.call = 1 + i % 2;
    test.result = i / 4; // would stop the next run as well
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( waitFor( [&] { return test.call == 0 && !audio.isStreamRunning(); } ) );
    if ( !start ) { // it is stopped, but the callback still runs
      CHECK( audio.stopStream() == RTAUDIO_WARNING );
      CHECK( test.inside == 0 );
    }
    test.run = 2;
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( test.insideRun != 1 );
    const int callbacks = test.callbacks;
    CHECK( waitFor( [&] { return test.callbacks > callbacks + 3; } ) );
    CHECK( audio.isStreamRunning() );
  }

  std::cout << "two callbacks that stop the streams of each other" << std::endl;
  for ( int i=0; i<20; i++ ) {
    // Every other time the application stops both at the same time, and waits
    // for the callbacks when they do it.
    const bool waits = i % 2 != 0;
    struct Pair { RtAudio *one, *two; std::atomic<int> callbacks, both; std::atomic<bool> go; } pair = { NULL, NULL, { 0 }, { 0 }, { false } };
    RtAudio one( RtAudio::LINUX_ALSA, quiet ), two( RtAudio::LINUX_ALSA, quiet );
    pair.one = &one;
    pair.two = &two;
    for ( RtAudio *audio : { &one, &two } ) {
      RtAudio::StreamParameters output;
      output.deviceId = audio->getDefaultOutputDevice();
      output.nChannels = 2;
      unsigned int frames = 256;
      CHECK( audio->openStream( &output, NULL, RTAUDIO_FLOAT32, 48000, &frames, []( void *, void *, unsigned int, double, RtAudioStreamStatus, void *data ) {
        Pair *streams = static_cast<Pair *>( data );
        streams->both++;
        while ( !streams->go ) sleepMs( 1 );
        streams->one->stopStream();
        streams->two->stopStream();
        streams->callbacks++;
        return 0;
      }, &pair ) == RTAUDIO_NO_ERROR );
    }
    CHECK( one.startStream() == RTAUDIO_NO_ERROR );
    CHECK( two.startStream() == RTAUDIO_NO_ERROR );
    bool good = CHECK( waitFor( [&] { return pair.both == 2; } ) );
    std::atomic<int> stopped( 0 ), early( 0 );
    std::thread threads[2];
    if ( waits ) {
      for ( int k=0; k<2; k++ )
        threads[k] = std::thread( [&, k] {
          if ( ( k ? two : one ).stopStream() != RTAUDIO_NO_ERROR ) early++;
          if ( !pair.go ) early++;
          stopped++;
        } );
      good = CHECK( waitFor( [&] { return !one.isStreamRunning() && !two.isStreamRunning(); } ) ) && good;
      sleepMs( 20 );
    }
    pair.go = true;
    good = good && CHECK( waitFor( [&] { return pair.callbacks == 2 && ( !waits || stopped == 2 ); } ) );
    if ( !good ) {
      std::cout << "failed: the callbacks wait for each other" << std::endl;
      std::_Exit( 1 ); // nothing can close these streams
    }
    for ( std::thread &thread : threads )
      if ( thread.joinable() ) thread.join();
    CHECK( early == 0 );
    CHECK( !one.isStreamRunning() && !two.isStreamRunning() );
  }

  std::cout << "a callback that starts the stream again as soon as it is stopped" << std::endl;
  {
    struct Again { RtAudio *audio; std::atomic<bool> wait; std::atomic<int> callbacks, started; } again = { NULL, { false }, { 0 }, { 0 } };
    RtAudio audio( RtAudio::LINUX_ALSA, quiet );
    again.audio = &audio;
    RtAudio::StreamParameters output;
    output.deviceId = audio.getDefaultOutputDevice();
    output.nChannels = 2;
    unsigned int frames = 256;
    CHECK( audio.openStream( &output, NULL, RTAUDIO_FLOAT32, 48000, &frames, []( void *, void *, unsigned int, double, RtAudioStreamStatus, void *data ) {
      Again *test = static_cast<Again *>( data );
      if ( test->wait.exchange( false ) ) {
        test->callbacks++;
        while ( test->audio->isStreamRunning() ) {}
        if ( test->audio->startStream() == RTAUDIO_NO_ERROR ) test->started++;
      }
      return 0;
    }, &again ) == RTAUDIO_NO_ERROR );
    int runs = 0, twice = 0;
    for ( int i=0; i<500; i++ ) {
      const int callbacks = again.callbacks;
      again.wait = true;
      CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
      if ( !CHECK( waitFor( [&] { return again.callbacks > callbacks; } ) ) ) break;
      stops = 0;
      CHECK( ( i % 2 ? audio.stopStream() : audio.abortStream() ) == RTAUDIO_NO_ERROR );
      if ( audio.isStreamRunning() ) runs++;
      if ( stops != 1 ) twice++;
    }
    std::cout << "  " << runs << " of 500 streams ran after it, " << again.started << " starts in the middle of a stop" << std::endl;
    CHECK( runs == 0 && again.started == 0 );
    CHECK( twice == 0 );
  }

  std::cout << "many stops and starts" << std::endl;
  Stops test;
  RtAudio audio( RtAudio::LINUX_ALSA, quiet );
  CHECK( openStops( audio, test, OUTPUT ) );
  test.meet = 3;
  int ran = 0, twice = 0, failed = 0, both = 0;
  for ( int i=0; i<4000; i++ ) {
    test.sleepUs = i % 3 * 100;
    test.stopped = false;
    test.run++;
    stops = 0;
    if ( audio.startStream() != RTAUDIO_NO_ERROR ) failed++;
    std::this_thread::sleep_for( std::chrono::microseconds( i * 7 % 900 ) );
    // Every other time the callback stops the stream at the same moment.
    if ( i % 4 == 1 ) test.lateCall = 1 + i / 4 % 2;
    if ( i % 4 == 3 ) test.result = 1 + i / 4 % 2;
    if ( i % 2 ) {
      test.meet = 0;
      if ( !waitFor( [&] { return test.meet == 1; } ) ) failed++;
      test.meet = 2;
      for ( volatile int k=0; k < i / 4 % 40; k = k + 1 ) {}
    }
    const RtAudioErrorType result = i % 8 < 4 ? audio.stopStream() : audio.abortStream();
    test.stopped = true;
    if ( test.inside > 0 ) ran++;
    if ( result != RTAUDIO_NO_ERROR && ( i % 2 == 0 || result != RTAUDIO_WARNING ) ) failed++;
    if ( stops != 1 ) twice++;
    if ( i % 2 && test.lateCall == 0 && test.result == 0 && result == RTAUDIO_NO_ERROR ) both++;
    test.lateCall = test.result = 0;
    test.meet = 3;
  }
  sleepMs( 20 );
  std::cout << "  " << both << " stops at the same moment as the callback, " << ran << " times a callback still ran, " << test.after << " callbacks after a stop, " << test.old << " that reached the next start, "
            << twice << " times the device was not stopped once, " << failed << " results were wrong" << std::endl;
  CHECK( both > 100 ); // otherwise this has tested nothing
  CHECK( ran == 0 && test.after == 0 && test.old == 0 );
  CHECK( twice == 0 );
  CHECK( failed == 0 );
}

struct Gate {
  RtAudio *audio;
  std::atomic<bool> hold, stopInside, held, open;
  std::function<void()> work; // called once in a callback
  std::atomic<bool> call, called;
  std::atomic<int> callbacks, inside, result;
  Gate() : audio( NULL ), hold( false ), stopInside( false ), held( false ), open( false ), call( false ), called( false ), callbacks( 0 ), inside( 0 ), result( 0 ) {}

  static int callback( void *, void *, unsigned int, double, RtAudioStreamStatus, void *data )
  {
    Gate *gate = static_cast<Gate *>( data );
    gate->inside++;
    if ( gate->hold.exchange( false ) ) {
      if ( gate->stopInside ) gate->audio->stopStream();
      gate->held = true;
      while ( !gate->open ) {
        gate->doWork();
        sleepMs( 1 );
      }
    }
    gate->doWork();
    gate->callbacks++;
    gate->inside--;
    return gate->result.exchange( 0 );
  }
  void doWork()
  {
    if ( !call.exchange( false ) ) return;
    work();
    called = true;
  }
  // True if a callback has done it in a second.
  bool inCallback( const std::function<void()> &function )
  {
    work = function;
    called = false;
    call = true;
    return waitFor( [this] { return called.load(); }, 1000 );
  }
  RtAudioErrorType openStream()
  {
    RtAudio::StreamParameters output;
    output.deviceId = audio->getDefaultOutputDevice();
    output.nChannels = 2;
    unsigned int frames = 256;
    return audio->openStream( &output, NULL, RTAUDIO_FLOAT32, 48000, &frames, callback, this );
  }
};

// One thread waits for the callback in a stop or a start, and another one uses
// the stream in that time.
static void testCallsDuringWait()
{
  enum { START, STOP, ABORT, CLOSE, DESTROY, READ, REOPEN, LOSE };
  static const char *const waits[] = { "stopStream()", "abortStream()", "stopStream() of a stopped stream", "startStream()" };
  static const char *const calls[] = { "startStream()", "stopStream()", "abortStream()", "closeStream()", "the destructor", "isStreamRunning()", "a new stream", "a lost device" };
  std::cout << "calls while another thread waits for the callback" << std::endl;
  for ( int wait=0; wait<4; wait++ ) {
    for ( int call=START; call<=LOSE; call++ ) {
      const int before = failures;
      std::atomic<int> lost( 0 );
      Gate gate;
      std::unique_ptr<RtAudio> audio( new RtAudio( RtAudio::LINUX_ALSA, [&]( RtAudioErrorType type, const std::string & ) { if ( type == RTAUDIO_DEVICE_DISCONNECT ) lost++; } ) );
      gate.audio = audio.get();
      CHECK( gate.openStream() == RTAUDIO_NO_ERROR );
      gate.stopInside = wait >= 2;
      gate.hold = true;
      CHECK( audio->startStream() == RTAUDIO_NO_ERROR );
      CHECK( waitFor( [&] { return gate.held.load(); } ) );

      std::atomic<int> first( -1 ), second( -1 );
      RtAudio *stream = audio.get();
      std::thread one( [&first, stream, wait] {
        first = wait == 1 ? stream->abortStream() : wait == 3 ? stream->startStream() : stream->stopStream();
      } );
      CHECK( waitFor( [&] { return !stream->isStreamRunning(); } ) );
      sleepMs( 10 );
      if ( call == LOSE ) gone = true;
      std::thread two( [&] {
        RtAudioErrorType result = RTAUDIO_NO_ERROR;
        if ( call == START ) result = stream->startStream();
        else if ( call == STOP ) result = stream->stopStream();
        else if ( call == ABORT ) result = stream->abortStream();
        else if ( call == DESTROY ) audio.reset();
        else if ( call == READ ) CHECK( stream->isStreamOpen() && !stream->isStreamRunning() );
        else if ( call == CLOSE || call == REOPEN ) stream->closeStream();
        if ( call == REOPEN ) {
          result = gate.openStream();
          if ( result == RTAUDIO_NO_ERROR ) result = stream->startStream();
        }
        second = result;
      } );
      sleepMs( 10 );
      CHECK( first == -1 );
      CHECK( ( second != -1 ) == ( call == READ || call == LOSE ) );
      gate.open = true;
      if ( !CHECK( waitFor( [&] { return first != -1 && second != -1; } ) ) ) {
        std::cout << "failed: " << waits[wait] << " or " << calls[call] << " does not return" << std::endl;
        std::_Exit( 1 );
      }
      one.join();
      two.join();

      // The second one waits until the first one has returned, and does its
      // work then.
      CHECK( first == ( wait == 2 ? RTAUDIO_WARNING : wait == 3 && call == LOSE ? RTAUDIO_DEVICE_DISCONNECT : RTAUDIO_NO_ERROR ) );
      const bool started = wait == 3 && call != LOSE;
      const bool warns = started ? call == START : call == STOP || call == ABORT;
      CHECK( second == ( warns ? RTAUDIO_WARNING : RTAUDIO_NO_ERROR ) );
      if ( audio ) {
        const bool running = call == START || call == REOPEN || ( started && call == READ );
        CHECK( audio->isStreamRunning() == running );
        if ( running ) {
          const int callbacks = gate.callbacks;
          CHECK( waitFor( [&] { return gate.callbacks > callbacks + 3; } ) );
        }
        if ( call == LOSE ) {
          // Nobody notices that with a stopped stream until the next start.
          CHECK( ( wait == 3 ? (int) first : (int) audio->startStream() ) == RTAUDIO_DEVICE_DISCONNECT );
          CHECK( waitFor( [&] { return lost == 1 && !audio->isStreamOpen(); } ) );
          gone = false;
        }
      }
      if ( failures > before ) std::cout << "  " << waits[wait] << " waits, then " << calls[call] << ": " << first << ", " << second << std::endl;
    }
  }
  CHECK( opened == 0 );
}

// The same with calls of audio callbacks, which never wait.
static void testCallbacksDuringWait()
{
  std::cout << "calls of a callback while a thread waits for one" << std::endl;
  for ( int i=0; i<8; i++ ) {
    const bool other = i % 2 != 0, starts = i % 4 >= 2, stopInside = i >= 4; // starts: the thread waits in startStream()
    if ( starts && !stopInside ) continue;
    const auto quiet = []( RtAudioErrorType, const std::string & ) {};
    RtAudio audio( RtAudio::LINUX_ALSA, quiet ), second( RtAudio::LINUX_ALSA, quiet );
    Gate gate, helper;
    gate.audio = &audio;
    helper.audio = &second;
    CHECK( gate.openStream() == RTAUDIO_NO_ERROR );
    CHECK( helper.openStream() == RTAUDIO_NO_ERROR );
    CHECK( second.startStream() == RTAUDIO_NO_ERROR );
    gate.stopInside = stopInside;
    gate.hold = true;
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( waitFor( [&] { return gate.held.load(); } ) );
    std::atomic<int> first( -1 );
    std::thread one( [&] { first = starts ? audio.startStream() : audio.stopStream(); } );
    CHECK( waitFor( [&] { return !audio.isStreamRunning(); } ) );
    sleepMs( 20 );
    int results[3] = { -1, -1, -1 };
    CHECK( ( other ? helper : gate ).inCallback( [&] {
      results[0] = audio.stopStream();
      results[1] = audio.abortStream();
      results[2] = audio.startStream();
    } ) );
    for ( int result : results ) CHECK( result == RTAUDIO_WARNING );
    CHECK( first == -1 && !audio.isStreamRunning() );
    gate.open = true;
    one.join();
    CHECK( first == ( stopInside && !starts ? RTAUDIO_WARNING : RTAUDIO_NO_ERROR ) );
    CHECK( audio.isStreamRunning() == starts );
  }
}

// An audio callback stops a stream while another thread holds its lock. An
// error callback holds it here for as long as the test needs.
static void testNotedStops()
{
  enum { NOTHING, RESTART, REOPEN, STOP, CLOSE, DESTROY };
  static const char *const names[] = { "nothing", "a stop and a start", "a new stream", "a stop", "a close", "the destructor" };
  std::cout << "stops of a callback while another thread controls the stream" << std::endl;
  for ( int then=NOTHING; then<=DESTROY; then++ ) {
    for ( int by=0; by<5; by++ ) { // 0: other callback, 1: own callback, 2: its result 1, 3: its result 2, 4: all of them
      const int before = failures;
      std::atomic<bool> locked( false ), release( false );
      std::atomic<int> warnings( 0 ), errors( 0 );
      Gate gate, helper;
      std::unique_ptr<RtAudio> audio( new RtAudio( RtAudio::LINUX_ALSA, [&]( RtAudioErrorType type, const std::string & ) {
        if ( type != RTAUDIO_WARNING ) { errors++; return; }
        if ( warnings++ > 0 ) return;
        locked = true;
        while ( !release ) sleepMs( 1 );
        // The lock is still held, so the stop that was noted has not been done.
        if ( then == RESTART || then == STOP ) CHECK( gate.audio->stopStream() == RTAUDIO_NO_ERROR );
        if ( then == CLOSE || then == REOPEN ) gate.audio->closeStream();
        if ( then == REOPEN ) CHECK( gate.openStream() == RTAUDIO_NO_ERROR );
        if ( then == RESTART || then == REOPEN ) CHECK( gate.audio->startStream() == RTAUDIO_NO_ERROR );
      } ) );
      RtAudio second( RtAudio::LINUX_ALSA, []( RtAudioErrorType, const std::string & ) {} );
      gate.audio = audio.get();
      helper.audio = &second;
      CHECK( gate.openStream() == RTAUDIO_NO_ERROR );
      CHECK( helper.openStream() == RTAUDIO_NO_ERROR );
      CHECK( second.startStream() == RTAUDIO_NO_ERROR );
      CHECK( audio->startStream() == RTAUDIO_NO_ERROR );
      CHECK( waitFor( [&] { return gate.callbacks > 3; } ) );
      stops = 0;
      std::thread one( [&] { gate.audio->startStream(); } ); // the warning that it runs already
      CHECK( waitFor( [&] { return locked.load(); } ) );

      const auto stop = [&] { CHECK( gate.audio->stopStream() == RTAUDIO_NO_ERROR ); CHECK( gate.audio->abortStream() == RTAUDIO_NO_ERROR ); };
      if ( by == 2 || by == 3 ) gate.result = by - 1;
      else if ( by == 4 ) CHECK( gate.inCallback( [&] { stop(); gate.result = 1; } ) );
      else CHECK( ( by ? gate : helper ).inCallback( stop ) );
      if ( by == 2 || by == 3 ) CHECK( waitFor( [&] { return gate.result == 0; } ) );
      if ( by == 4 ) CHECK( helper.inCallback( stop ) );
      sleepMs( 5 ); // the last callback ends
      const int callbacks = gate.callbacks;
      sleepMs( 20 );
      CHECK( gate.callbacks == callbacks ); // none begins after the stop
      CHECK( stops == 0 );
      std::thread two;
      if ( then == DESTROY ) two = std::thread( [&] { audio.reset(); } );
      release = true;
      one.join();
      if ( two.joinable() ) two.join();
      if ( then == RESTART || then == REOPEN ) { // the new run goes on
        sleepMs( 30 );
        CHECK( audio->isStreamRunning() );
        const int now = gate.callbacks;
        CHECK( waitFor( [&] { return gate.callbacks > now + 3; } ) );
      }
      else if ( audio ) {
        CHECK( waitFor( [&] { return !audio->isStreamRunning(); } ) );
        sleepMs( 5 );
        CHECK( audio->isStreamOpen() == ( then != CLOSE ) );
      }
      if ( then == NOTHING || then == STOP || then == RESTART ) CHECK( stops == 1 );
      CHECK( warnings == 1 && errors == 0 );
      if ( then == NOTHING || then == STOP ) { // and it can be started again
        const int now = gate.callbacks;
        CHECK( audio->startStream() == RTAUDIO_NO_ERROR );
        CHECK( waitFor( [&] { return gate.callbacks > now + 3; } ) );
      }
      if ( failures > before ) std::cout << "  stopped by " << by << ", then " << names[then] << std::endl;
    }
  }
}

// The error callback of one stream stops another one, whose callback stops the
// first.
static void testStopInErrorCallback()
{
  std::cout << "a stop in the error callback of another stream" << std::endl;
  RtAudio *other = NULL;
  std::atomic<bool> done( false );
  Gate gate, first;
  RtAudio two( RtAudio::LINUX_ALSA, []( RtAudioErrorType, const std::string & ) {} );
  RtAudio one( RtAudio::LINUX_ALSA, [&]( RtAudioErrorType, const std::string & ) {
    if ( other ) CHECK( other->stopStream() == RTAUDIO_NO_ERROR );
    other = NULL;
  } );
  first.audio = &one;
  gate.audio = &two;
  CHECK( first.openStream() == RTAUDIO_NO_ERROR );
  CHECK( gate.openStream() == RTAUDIO_NO_ERROR );
  gate.hold = true;
  CHECK( one.startStream() == RTAUDIO_NO_ERROR );
  CHECK( two.startStream() == RTAUDIO_NO_ERROR );
  CHECK( waitFor( [&] { return gate.held.load(); } ) );
  other = &two;
  std::thread thread( [&] { one.startStream(); done = true; } );
  CHECK( waitFor( [&] { return !two.isStreamRunning(); } ) );
  CHECK( gate.inCallback( [&] { CHECK( one.stopStream() == RTAUDIO_NO_ERROR ); } ) );
  gate.open = true;
  if ( !CHECK( waitFor( [&] { return done.load(); } ) ) ) {
    std::cout << "failed: they wait for each other" << std::endl;
    std::_Exit( 1 );
  }
  thread.join();
  CHECK( waitFor( [&] { return !one.isStreamRunning(); } ) );
}

// Three threads and the callbacks of two streams use both at random.
static void testRandomCalls( double seconds )
{
  std::cout << "random calls of three threads for two streams, " << seconds << " s" << std::endl;
  struct Player {
    std::unique_ptr<RtAudio> audio;
    Player *other;
    std::mutex reopen;            // so that a stream is opened by one thread at a time
    std::atomic<int> inside, callbacks, begun, ended; // the last two: starts
    unsigned int random;
    Player() : other( NULL ), inside( 0 ), callbacks( 0 ), begun( 0 ), ended( 0 ), random( 1 ) {}

    void start() { begun++; audio->startStream(); ended++; }
    static int callback( void *, void *, unsigned int, double, RtAudioStreamStatus, void *data )
    {
      Player *player = static_cast<Player *>( data );
      player->inside++;
      player->callbacks++;
      player->random = player->random * 1103515245 + 12345;
      const unsigned int value = player->random >> 16;
      Player *which = value & 32 ? player : player->other;
      int result = 0;
      switch ( value % 32 ) {
      case 0: which->audio->stopStream(); break;
      case 1: which->audio->abortStream(); break;
      case 2: which->start(); break;
      case 3: which->audio->stopStream(); which->start(); break;
      case 4: result = 1; break;
      case 5: result = 2; break;
      case 6: std::this_thread::sleep_for( std::chrono::microseconds( value % 1000 ) ); break;
      }
      player->inside--;
      return result;
    }
    bool open()
    {
      RtAudio::StreamParameters output;
      output.deviceId = audio->getDefaultOutputDevice();
      output.nChannels = 2;
      unsigned int frames = 256;
      return audio->openStream( &output, NULL, RTAUDIO_FLOAT32, 48000, &frames, callback, this ) == RTAUDIO_NO_ERROR;
    }
  } players[2];
  std::atomic<int> errors( 0 ), late( 0 ), stopped( 0 ), alive( 3 );
  std::atomic<long> calls( 0 );
  for ( int i=0; i<2; i++ ) {
    players[i].audio.reset( new RtAudio( RtAudio::LINUX_ALSA, [&]( RtAudioErrorType type, const std::string & ) { if ( type != RTAUDIO_WARNING ) errors++; } ) );
    players[i].other = &players[1-i];
  }
  for ( Player &player : players ) CHECK( player.open() );
  const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>( seconds );
  std::vector<std::thread> threads;
  for ( int i=0; i<3; i++ )
    threads.push_back( std::thread( [&, i] {
      unsigned int random = 100 + i;
      while ( std::chrono::steady_clock::now() < end ) {
        random = random * 1103515245 + 12345;
        const unsigned int value = random >> 16;
        Player &player = players[value & 1];
        const int action = value / 2 % 16;
        if ( action < 7 ) player.start();
        else if ( action < 13 ) {
          const int ended = player.ended, begun = player.begun;
          if ( action < 10 ) player.audio->stopStream();
          else player.audio->abortStream();
          const int inside = player.inside;
          if ( begun == ended && begun == player.begun ) { // no start at the same time
            stopped++;
            if ( inside ) late++;
          }
        }
        else if ( action < 14 ) {
          std::lock_guard<std::mutex> lock( player.reopen );
          player.audio->closeStream();
          if ( !player.open() ) errors++;
        }
        else player.audio->isStreamRunning();
        calls++;
        std::this_thread::sleep_for( std::chrono::microseconds( value / 32 % 400 ) );
      }
      alive--;
    } ) );
  long last = -1;
  while ( alive > 0 && last != calls ) { // 5 s without a call are a deadlock
    last = calls;
    for ( int i=0; i<500 && alive > 0; i++ ) sleepMs( 10 );
  }
  if ( !CHECK( alive == 0 ) ) {
    std::cout << "failed: the calls wait for each other" << std::endl;
    std::_Exit( 1 );
  }
  for ( std::thread &thread : threads ) thread.join();
  for ( Player &player : players ) player.audio->closeStream();
  std::cout << "  " << calls << " calls, " << players[0].callbacks + players[1].callbacks << " callbacks, " << stopped << " stops without a start, " << late << " of them with a callback that still ran" << std::endl;
  CHECK( errors == 0 );
  CHECK( late == 0 );
  CHECK( stopped > 0 );
}

static std::atomic<int> cLost( 0 ), cErrors( 0 );
static void cError( rtaudio_error_t type, const char *text )
{
  if ( text == NULL || *text == 0 ) return;
  if ( type == RTAUDIO_ERROR_DEVICE_DISCONNECT ) cLost++;
  else cErrors++;
}

static int cCallback( void *, void *, unsigned int, double, rtaudio_stream_status_t, void * ) { return 0; }

static void testCErrors()
{
  std::cout << "error callback of the C functions" << std::endl;
  rtaudio_t audio = rtaudio_create( RTAUDIO_API_LINUX_ALSA );
  rtaudio_stream_parameters_t output = { rtaudio_get_default_output_device( audio ), 2, 0 }, none = { 12345, 2, 0 };
  unsigned int frames = 256;
  CHECK( rtaudio_open_stream( audio, &none, NULL, RTAUDIO_FORMAT_FLOAT32, 48000, &frames, cCallback, NULL, NULL, cError ) != RTAUDIO_ERROR_NONE );
  CHECK( cErrors == 1 );
  CHECK( cLost == 0 );
  CHECK( rtaudio_open_stream( audio, &output, NULL, RTAUDIO_FORMAT_FLOAT32, 48000, &frames, cCallback, NULL, NULL, cError ) == RTAUDIO_ERROR_NONE );
  CHECK( rtaudio_start_stream( audio ) == RTAUDIO_ERROR_NONE );
  gone = true;
  CHECK( waitFor( [] { return cLost > 0; } ) );
  CHECK( !rtaudio_is_stream_open( audio ) );
  gone = false;
  // The next stream is opened without one.
  CHECK( rtaudio_open_stream( audio, &output, NULL, RTAUDIO_FORMAT_FLOAT32, 48000, &frames, cCallback, NULL, NULL, NULL ) == RTAUDIO_ERROR_NONE );
  CHECK( rtaudio_start_stream( audio ) == RTAUDIO_ERROR_NONE );
  gone = true;
  CHECK( waitFor( [&] { return !rtaudio_is_stream_open( audio ); } ) );
  sleepMs( 50 );
  CHECK( cLost == 1 );
  rtaudio_destroy( audio );
  gone = false;
  CHECK( opened == 0 );
}

static void testC()
{
  std::cout << "loss with the C functions" << std::endl;
  for ( int i = 0; i < 20; i++ ) {
    rtaudio_t audio = rtaudio_create( RTAUDIO_API_LINUX_ALSA );
    rtaudio_stream_parameters_t output = { rtaudio_get_default_output_device( audio ), 2, 0 };
    unsigned int frames = 256;
    CHECK( rtaudio_open_stream( audio, &output, NULL, RTAUDIO_FORMAT_FLOAT32, 48000, &frames, cCallback, NULL, NULL, NULL ) == RTAUDIO_ERROR_NONE );
    CHECK( rtaudio_start_stream( audio ) == RTAUDIO_ERROR_NONE );
    CHECK( rtaudio_stop_stream( audio ) == RTAUDIO_ERROR_NONE );
    gone = true;
    CHECK( rtaudio_start_stream( audio ) == RTAUDIO_ERROR_DEVICE_DISCONNECT );
    CHECK( rtaudio_error( audio ) != NULL );
    CHECK( rtaudio_error_type( audio ) == RTAUDIO_ERROR_DEVICE_DISCONNECT );
    // Without a pause, so that the report of the loss comes while the next
    // stream is opened. It is not the result of that.
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds( 3 );
    while ( rtaudio_is_stream_open( audio ) && std::chrono::steady_clock::now() < end ) {}
    CHECK( !rtaudio_is_stream_open( audio ) );
    gone = false;
    slowOpen = true;
    CHECK( rtaudio_open_stream( audio, &output, NULL, RTAUDIO_FORMAT_FLOAT32, 48000, &frames, cCallback, NULL, NULL, NULL ) == RTAUDIO_ERROR_NONE );
    CHECK( rtaudio_start_stream( audio ) == RTAUDIO_ERROR_NONE );
    slowOpen = false;
    CHECK( rtaudio_is_stream_open( audio ) );
    rtaudio_destroy( audio );
    CHECK( opened == 0 );
  }
}

struct Duplex {
  std::atomic<int> callbacks, old, silent, sleep, underflows, overflows;
  std::atomic<int> load;  // microseconds of each callback
  std::atomic<int> every; // one callback of so many is slow
  std::atomic<int> slow;  // microseconds that it takes, or up to half more
  float last;
  Duplex() : callbacks( 0 ), old( 0 ), silent( 0 ), sleep( 0 ), underflows( 0 ), overflows( 0 ), load( 0 ), every( 0 ), slow( 10000 ), last( 0 ) {}
};

// The input is silence, or newer than all of the callbacks before.
static int duplexCallback( void *output, void *input, unsigned int frames, double, RtAudioStreamStatus status, void *data )
{
  Duplex *duplex = static_cast<Duplex *>( data );
  if ( status & RTAUDIO_OUTPUT_UNDERFLOW ) duplex->underflows++;
  if ( status & RTAUDIO_INPUT_OVERFLOW ) duplex->overflows++;
  sleepMs( duplex->sleep.exchange( 0 ) );
  if ( duplex->load ) std::this_thread::sleep_for( std::chrono::microseconds( duplex->load ) );
  if ( duplex->every && duplex->callbacks % duplex->every == duplex->every - 1 ) std::this_thread::sleep_for( std::chrono::microseconds( duplex->slow + duplex->slow / 10 * ( duplex->callbacks / duplex->every % 6 ) ) );
  const float *in = static_cast<const float *>( input );
  float *out = static_cast<float *>( output );
  if ( in[0] == 0 ) duplex->silent++;
  else if ( in[0] <= duplex->last ) duplex->old++;
  duplex->last = std::max( duplex->last, in[2*frames-1] );
  for ( unsigned int i=0; i<2*frames; i++ ) out[i] = 1;
  duplex->callbacks++;
  return 0;
}

static bool openDuplex( RtAudio &audio, Duplex &duplex, unsigned int frames )
{
  RtAudio::StreamParameters output, input;
  output.deviceId = audio.getDefaultOutputDevice();
  input.deviceId = audio.getDefaultInputDevice();
  output.nChannels = input.nChannels = 2;
  const unsigned int wanted = frames;
  return audio.openStream( &output, &input, RTAUDIO_FLOAT32, 48000, &frames, duplexCallback, &duplex ) == RTAUDIO_NO_ERROR && frames == wanted;
}

// After an error, and after a start, the output has the same distance to the
// input as before, and does not run empty again.
static void testErrors( bool linked, long together )
{
  std::cout << "errors of a duplex stream, " << ( linked ? "linked" : together > 1 ? "not linked, two buffers at once" : "not linked" ) << std::endl;
  const long frames = 256;
  const double most = together > 1 ? 3.8 : 2.8; // buffers
  for ( int what = -1; what < 2; what++ ) { // a new start, an error of the output, one of the input
    // The threads of a busy computer can be late themselves.
    for ( int round = 1; ; round++ ) {
      Card simulated;
      simulated.linked = linked;
      simulated.together = together;
      card = &simulated;
      Duplex duplex;
      bool ok = true;
      {
        RtAudio audio( RtAudio::LINUX_ALSA, []( RtAudioErrorType, const std::string & ) {} );
        CHECK( openDuplex( audio, duplex, frames ) );
        CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
        CHECK( waitFor( [&] { return duplex.callbacks > 30; } ) );
        long way[2];
        int empty[2], silent[2];
        for ( int part = 0; part < 2; part++ ) {
          if ( part && what < 0 ) {
            CHECK( audio.stopStream() == RTAUDIO_NO_ERROR );
            CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
          }
          int before = duplex.callbacks;
          if ( part && what >= 0 ) {
            std::lock_guard<std::mutex> lock( simulated.mutex );
            simulated.fail = what;
          }
          if ( part ) CHECK( waitFor( [&] { return duplex.callbacks > before + 20; } ) );
          {
            std::lock_guard<std::mutex> lock( simulated.mutex );
            simulated.empty = 0;
          }
          duplex.silent = 0;
          before = duplex.callbacks;
          CHECK( waitFor( [&] { return duplex.callbacks > before + 50; } ) );
          std::lock_guard<std::mutex> lock( simulated.mutex );
          way[part] = simulated.way;
          empty[part] = simulated.empty;
          silent[part] = duplex.silent;
          if ( empty[part] || silent[part] || way[part] < 1.9 * frames || way[part] > most * frames ) ok = false;
        }
        audio.closeStream();
        if ( duplex.old ) ok = false;
        std::cout << "  " << ( what < 0 ? "new start" : what ? "input" : "output" ) << ": " << way[0] << " frames from the input to the output, then " << way[1] << "; the output came too late "
                  << empty[0] << " times, then " << empty[1] << "; " << duplex.old << " times an old input" << std::endl;
      }
      card = nullptr;
      if ( ok ) break;
      std::cout << "  not right in round " << round << std::endl;
      if ( !CHECK( round < 3 ) ) break;
    }
  }
}

// The output is ready with less than 1 ms left when the buffer is that short.
static void testShort()
{
  std::cout << "a duplex stream with 32 frames" << std::endl;
  int least = 1000;
  for ( int round = 0; round < 5 && least > 1; round++ ) {
    Card simulated;
    simulated.buffer = 128;
    card = &simulated;
    Duplex duplex;
    {
      RtAudio audio( RtAudio::LINUX_ALSA, []( RtAudioErrorType, const std::string & ) {} );
      CHECK( openDuplex( audio, duplex, 32 ) );
      CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
      CHECK( waitFor( [&] { return duplex.callbacks > 100; } ) );
    }
    card = nullptr;
    least = std::min( least, simulated.silences );
  }
  std::cout << "  " << least << " buffers of silence" << std::endl;
  CHECK( least == 1 );
}

// An output that takes nearly a buffer in advance would run empty all the time,
// so one more buffer of silence goes ahead.
static void testJustInTime()
{
  std::cout << "a duplex stream whose output is only just in time" << std::endl;
  for ( int round = 1; ; round++ ) { // as above
    Card simulated;
    simulated.taken = 240;
    card = &simulated;
    Duplex duplex;
    {
      RtAudio audio( RtAudio::LINUX_ALSA, []( RtAudioErrorType, const std::string & ) {} );
      CHECK( openDuplex( audio, duplex, 256 ) );
      CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
      CHECK( waitFor( [&] { return duplex.callbacks > 20; } ) );
      {
        std::lock_guard<std::mutex> lock( simulated.mutex );
        simulated.empty = 0;
      }
      CHECK( waitFor( [&] { return duplex.callbacks > 120; } ) );
    }
    card = nullptr;
    std::cout << "  " << simulated.silences << " buffers of silence, then the output came too late " << simulated.empty << " times" << std::endl;
    if ( simulated.silences == 2 && simulated.empty == 0 ) break;
    std::cout << "  not right in round " << round << std::endl;
    if ( !CHECK( round < 3 ) ) break;
  }
}

// The same, but it shows only when the stream has run for a while. After some
// gaps there is one more buffer of silence, and then no gap any more. A device
// with two buffers has no room for that. Then a new start would not help.
static void testBeat( bool linked, int load = 0, long buffer = 1024, long inputBuffer = 0 )
{
  std::cout << "a duplex stream whose output is too late now and then, " << ( linked ? "linked" : "not linked" ) << ", callbacks of " << load / 1000. << " ms, buffers of "
            << buffer << " and " << ( inputBuffer ? inputBuffer : buffer ) << " frames" << std::endl;
  for ( int round = 1; ; round++ ) { // as above
    Card simulated;
    simulated.linked = linked;
    simulated.beat = true;
    simulated.buffer = buffer;
    simulated.inputBuffer = inputBuffer;
    card = &simulated;
    Duplex duplex;
    duplex.load = load;
    {
      RtAudio audio( RtAudio::LINUX_ALSA, []( RtAudioErrorType, const std::string & ) {} );
      CHECK( openDuplex( audio, duplex, 256 ) );
      CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
      sleepMs( 3000 );
    }
    card = nullptr;
    std::cout << "  the output came too late " << simulated.empty << " times, " << duplex.underflows << " reports, " << simulated.begins << " starts" << std::endl;
    const bool room = buffer >= 3 * 256;
    if ( duplex.underflows >= simulated.empty - 1 && duplex.underflows <= simulated.empty + 1 &&
         ( room ? simulated.empty >= 1 && simulated.empty <= 12 && simulated.begins == 2 : simulated.empty > 12 && simulated.begins == 1 ) ) break;
    std::cout << "  not right in round " << round << std::endl;
    if ( !CHECK( round < 3 ) ) break;
  }
}

// With one clock, a stream does not begin again when callbacks are slow or this
// thread is late once, also if the places of the devices move in steps, as those
// of USB cards. If it is late again and again, more silence helps.
static void testLate( bool linked, long steps, long together, int reads, int frames = 256, long buffer = 1024, int slow = 10000 )
{
  std::cout << "a duplex stream " << ( reads == 0 ? "with slow callbacks" : reads == 1 ? "whose thread wakes up late once" : "whose thread wakes up late often" ) << ", " << ( linked ? "linked" : "not linked" )
            << ", steps of " << steps << " and " << together << " frames, " << buffer / frames << " buffers of " << frames << std::endl;
  for ( int round = 1; ; round++ ) { // as above
    Card simulated;
    simulated.linked = linked;
    simulated.steps = steps;
    simulated.together = together;
    simulated.lateReads = reads;
    simulated.buffer = buffer;
    card = &simulated;
    Duplex duplex;
    duplex.every = reads ? 0 : slow < 10000 ? 50 : 23;
    duplex.slow = slow;
    {
      RtAudio audio( RtAudio::LINUX_ALSA, []( RtAudioErrorType, const std::string & ) {} );
      CHECK( openDuplex( audio, duplex, frames ) );
      CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
      sleepMs( 3000 );
    }
    card = nullptr;
    std::cout << "  the output came too late " << simulated.empty << " times, " << duplex.underflows << " reports, " << simulated.begins << " starts, "
              << simulated.way << " frames from the input to the output" << std::endl;
    const bool told = duplex.underflows >= simulated.empty - 1;
    // 64 frames more for a start whose thread wakes up a little late.
    const bool near = simulated.way <= ( 2 + simulated.begins - 1 ) * frames + 2 * std::max( steps, together ) + 64;
    if ( told && near && ( reads == 0 ? simulated.empty >= 10 && simulated.begins == 1 : reads == 1 ? simulated.empty >= 1 && simulated.empty <= 2 && simulated.begins == 1
                                                                                          : simulated.empty >= 4 && simulated.empty <= 10 && simulated.begins >= 2 && simulated.begins <= 3 ) ) break;
    std::cout << "  not right in round " << round << std::endl;
    if ( !CHECK( round < 3 ) ) break;
  }
}

// With two clocks, what waits is used up, or its room, after a while. Then the
// stream begins again once, tells it, and has the whole reserve again.
static void testClocks( bool linked, double speed, long together = 1, long steps = 1 )
{
  std::cout << "a duplex stream whose input has a clock of " << speed << ", " << ( linked ? "linked" : "not linked" )
            << ", steps of " << steps << " and " << together << " frames" << std::endl;
  // Below 2000 ppm, where the reserve stays as it is.
  const double seconds = speed < 1 ? 12 : 6;
  for ( int round = 1; ; round++ ) { // as above
    Card simulated;
    simulated.linked = linked;
    simulated.speed = speed;
    simulated.together = together;
    simulated.steps = steps;
    card = &simulated;
    Duplex duplex;
    {
      RtAudio audio( RtAudio::LINUX_ALSA, []( RtAudioErrorType, const std::string & ) {} );
      CHECK( openDuplex( audio, duplex, 256 ) );
      CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
      sleepMs( (int) ( seconds * 1000 ) );
    }
    card = nullptr;
    // One buffer waits at the start, and there is room for five more in both.
    const double most = seconds * 48000 * std::abs( speed - 1 ) / ( speed < 1 ? 256 : 5 * 256 );
    const int gaps = simulated.begins - 1;
    std::cout << "  " << gaps << " new starts, by the clocks " << most << "; the output came too late " << simulated.empty << " times, the input was damaged "
              << simulated.damaged << " times; " << duplex.underflows << " and " << duplex.overflows << " reports" << std::endl;
    if ( gaps > most / 2 && gaps <= most * 1.3 + 1 && simulated.empty <= gaps + 1 && simulated.damaged == 0 &&
         duplex.underflows >= gaps - 1 && duplex.underflows <= gaps + 1 && duplex.overflows >= gaps - 1 && duplex.overflows <= gaps ) break;
    std::cout << "  not right in round " << round << std::endl;
    if ( !CHECK( round < 3 ) ) break;
  }
}

// The same if the callback begins to take most of its time after a while, always
// or now and then, so that the output is late much sooner, and there is no room
// for more silence. One callback of more than a buffer before that, too short to
// lose any input, must not count as the reason for all that comes later.
static void testLoad( bool linked, bool varies, int once = 0 )
{
  std::cout << "a duplex stream whose input has a clock of 0.9985 and whose callbacks get slower, " << ( linked ? "linked" : "not linked" )
            << ( varies ? ", one of six" : once ? ", after one of more than a buffer" : "" ) << std::endl;
  for ( int round = 1; ; round++ ) { // as above
    Card simulated;
    simulated.linked = linked;
    simulated.speed = 0.9985;
    simulated.buffer = 512;
    card = &simulated;
    Duplex duplex;
    {
      RtAudio audio( RtAudio::LINUX_ALSA, []( RtAudioErrorType, const std::string & ) {} );
      CHECK( openDuplex( audio, duplex, 256 ) );
      CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
      sleepMs( once ? 1500 : 1000 );
      if ( varies ) {
        duplex.slow = 2800;
        duplex.every = 6;
      }
      else {
        duplex.sleep = once;
        duplex.load = 3500;
      }
      sleepMs( 7000 );
    }
    card = nullptr;
    std::cout << "  the output came too late " << simulated.empty << " times, " << duplex.underflows << " reports, " << simulated.begins << " starts" << std::endl;
    if ( simulated.begins >= 2 && simulated.empty <= 100 && duplex.underflows >= simulated.empty - 1 ) break;
    std::cout << "  not right in round " << round << std::endl;
    if ( !CHECK( round < 3 ) ) break;
  }
}

// Devices that take and give several buffers at once need more silence than one
// buffer. The stream gets it after some gaps, if there is room.
static void testBlocks( long steps, long together )
{
  std::cout << "a duplex stream with steps of " << steps << " and " << together << " frames, 16 buffers of 64" << std::endl;
  for ( int round = 1; ; round++ ) { // as above
    Card simulated;
    simulated.steps = steps;
    simulated.together = together;
    card = &simulated;
    Duplex duplex;
    int before = 0;
    {
      RtAudio audio( RtAudio::LINUX_ALSA, []( RtAudioErrorType, const std::string & ) {} );
      CHECK( openDuplex( audio, duplex, 64 ) );
      CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
      sleepMs( 2000 );
      before = duplex.underflows;
      sleepMs( 1000 );
    }
    card = nullptr;
    std::cout << "  the output came too late " << simulated.empty << " times, " << duplex.underflows << " reports, " << duplex.underflows - before
              << " of them in the last second, " << simulated.begins << " starts" << std::endl;
    if ( duplex.underflows == before && simulated.empty >= 4 && simulated.begins >= 2 && simulated.begins <= 14 ) break;
    std::cout << "  not right in round " << round << std::endl;
    if ( !CHECK( round < 3 ) ) break;
  }
}

// A slow callback of a stream with one clock is told as well. The input that
// waits makes up for it, so the stream does not begin again, unless some of the
// input is lost.
static void testStall( int directions, int ms, bool lost )
{
  std::cout << "a callback of " << ms << " ms, directions " << directions << std::endl;
  for ( int round = 1; ; round++ ) { // as above
    Card simulated;
    card = &simulated;
    Duplex duplex;
    bool ok;
    {
      RtAudio audio( RtAudio::LINUX_ALSA, []( RtAudioErrorType, const std::string & ) {} );
      RtAudio::StreamParameters output, input;
      output.deviceId = audio.getDefaultOutputDevice();
      input.deviceId = audio.getDefaultInputDevice();
      output.nChannels = input.nChannels = 2;
      unsigned int frames = 256;
      static float unused[512];
      CHECK( audio.openStream( directions & OUTPUT ? &output : NULL, directions & INPUT ? &input : NULL, RTAUDIO_FLOAT32, 48000, &frames,
                               []( void *out, void *in, unsigned int count, double time, RtAudioStreamStatus status, void *data ) {
                                 return duplexCallback( out ? out : unused, in ? in : unused, count, time, status, data );
                               }, &duplex ) == RTAUDIO_NO_ERROR );
      CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
      CHECK( waitFor( [&] { return duplex.callbacks > 30; } ) );
      ok = duplex.underflows == 0 && duplex.overflows == 0;
      duplex.sleep = ms;
      const int before = duplex.callbacks;
      CHECK( waitFor( [&] { return duplex.callbacks > before + 50; } ) );
    }
    card = nullptr;
    std::cout << "  " << duplex.underflows << " and " << duplex.overflows << " reports; the output came too late " << simulated.empty
              << " times, the input was damaged " << simulated.damaged << " times; " << simulated.begins << " starts" << std::endl;
    ok = ok && ( duplex.underflows > 0 ) == ( ( directions & OUTPUT ) != 0 ) && ( duplex.overflows > 0 ) == ( ( directions & INPUT ) != 0 && lost );
    if ( directions == ( OUTPUT | INPUT ) ) ok = ok && simulated.begins == ( lost ? 2 : 1 );
    if ( ok ) break;
    std::cout << "  not right in round " << round << std::endl;
    if ( !CHECK( round < 3 ) ) break;
  }
}

int main( int argc, char *argv[] )
{
  for ( int directions = OUTPUT; directions <= ( OUTPUT | INPUT ); directions++ ) {
    std::cout << "loss while the stream runs, directions " << directions << std::endl;
    Events events;
    RtAudio audio( RtAudio::LINUX_ALSA, events.errors() );
    CHECK( open( audio, events, directions ) == RTAUDIO_NO_ERROR );
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( waitFor( [&] { return events.callbacks > 10; } ) );
    CHECK( events.lost == 0 );
    events.others = 0; // a duplex stream of the null plug-in cannot be linked
    gone = true;
    checkLost( audio, events );
    CHECK( events.others == 0 );
    // The same object opens the device again.
    CHECK( open( audio, events, directions ) == RTAUDIO_NO_ERROR );
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    const int callbacks = events.callbacks;
    CHECK( waitFor( [&] { return events.callbacks > callbacks + 10; } ) );
    audio.closeStream();
    CHECK( opened == 0 );
  }

  std::cout << "loss while the callback runs" << std::endl;
  for ( int result = 0; result <= 2; result++ ) {
    Events events;
    RtAudio audio( RtAudio::LINUX_ALSA, events.errors() );
    CHECK( open( audio, events, OUTPUT ) == RTAUDIO_NO_ERROR );
    events.sleep = 100;
    events.result = result;
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( waitFor( [&] { return events.inside > 0; } ) );
    gone = true;
    checkLost( audio, events );
  }

  std::cout << "loss of a stopped stream" << std::endl;
  {
    Events events;
    RtAudio audio( RtAudio::LINUX_ALSA, events.errors() );
    CHECK( open( audio, events, OUTPUT ) == RTAUDIO_NO_ERROR );
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( audio.stopStream() == RTAUDIO_NO_ERROR );
    gone = true;
    CHECK( audio.startStream() == RTAUDIO_DEVICE_DISCONNECT );
    checkLost( audio, events );
  }

  std::cout << "loss when the stream stops" << std::endl;
  for ( int abort = 0; abort < 2; abort++ ) {
    Events events;
    RtAudio audio( RtAudio::LINUX_ALSA, events.errors() );
    CHECK( open( audio, events, OUTPUT ) == RTAUDIO_NO_ERROR );
    events.sleep = 50;
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( waitFor( [&] { return events.inside > 0; } ) );
    gone = true;
    CHECK( ( abort ? audio.abortStream() : audio.stopStream() ) == RTAUDIO_DEVICE_DISCONNECT );
    checkLost( audio, events );
  }

  std::cout << "loss when the stream closes" << std::endl;
  for ( int round = 0; round < 200; round++ ) {
    Events events;
    {
      RtAudio audio( RtAudio::LINUX_ALSA, events.errors() );
      CHECK( open( audio, events, OUTPUT ) == RTAUDIO_NO_ERROR );
      CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
      std::thread unplug( [round] {
        std::this_thread::sleep_for( std::chrono::microseconds( round * 10 ) );
        gone = true;
      } );
      std::this_thread::sleep_for( std::chrono::microseconds( 2000 - round * 5 ) );
      if ( round % 2 && audio.isStreamOpen() ) audio.closeStream();
      unplug.join();
    }
    CHECK( events.lost <= 1 );
    CHECK( events.inside == 0 );
    CHECK( opened == 0 );
    gone = false;
  }

  testNoThreads();
  testFailedStart();
  testStops();
  testCallsDuringWait();
  testCallbacksDuringWait();
  testNotedStops();
  testStopInErrorCallback();
  testRandomCalls( argc > 1 ? atof( argv[1] ) : 5 );
  testCErrors();
  testC();

  std::cout << "loss while a duplex stream opens" << std::endl;
  {
    Events events;
    RtAudio audio( RtAudio::LINUX_ALSA, events.errors() );
    audio.getDeviceIds();
    noInput = true;
    CHECK( open( audio, events, OUTPUT | INPUT ) == RTAUDIO_SYSTEM_ERROR );
    CHECK( events.text.find( "won't open for input" ) != std::string::npos );
    CHECK( !audio.isStreamOpen() );
    CHECK( opened == 0 );
    noInput = false;
    CHECK( open( audio, events, OUTPUT | INPUT ) == RTAUDIO_NO_ERROR );
  }
  CHECK( opened == 0 );

  std::cout << "another stream from the error callback" << std::endl;
  {
    Events events;
    std::unique_ptr<RtAudio> audio;
    std::atomic<bool> reopened( false );
    audio.reset( new RtAudio( RtAudio::LINUX_ALSA, [&]( RtAudioErrorType type, const std::string & ) {
      if ( type != RTAUDIO_DEVICE_DISCONNECT ) return;
      gone = false;
      if ( open( *audio, events, OUTPUT ) == RTAUDIO_NO_ERROR && audio->startStream() == RTAUDIO_NO_ERROR )
        reopened = true;
    } ) );
    CHECK( open( *audio, events, OUTPUT ) == RTAUDIO_NO_ERROR );
    CHECK( audio->startStream() == RTAUDIO_NO_ERROR );
    gone = true;
    CHECK( waitFor( [&] { return reopened.load(); } ) );
    const int callbacks = events.callbacks;
    CHECK( waitFor( [&] { return events.callbacks > callbacks + 5; } ) );
  }
  CHECK( opened == 0 );

  std::cout << "destruction in the error callback" << std::endl;
  {
    Events events;
    RtAudio *audio = 0;
    std::atomic<bool> destroyed( false );
    audio = new RtAudio( RtAudio::LINUX_ALSA, [&]( RtAudioErrorType type, const std::string & ) {
      if ( type != RTAUDIO_DEVICE_DISCONNECT ) return;
      delete audio;
      destroyed = true;
    } );
    CHECK( open( *audio, events, OUTPUT ) == RTAUDIO_NO_ERROR );
    CHECK( audio->startStream() == RTAUDIO_NO_ERROR );
    gone = true;
    CHECK( waitFor( [&] { return destroyed.load(); } ) );
    CHECK( opened == 0 );
    gone = false;
  }

  testErrors( true, 1 );
  testErrors( false, 1 );
  testErrors( false, 512 );
  testShort();
  testJustInTime();
  testBeat( false );
  testBeat( true );
  testBeat( false, 3000 );
  testBeat( false, 0, 768, 512 );
  testBeat( false, 0, 512 );
  for ( int linked = 0; linked < 2; linked++ ) {
    testLate( linked, 1, 1, 1 );
    testLate( linked, 1, 1, 2 );
    testLate( linked, 48, 48, 1 );
    testLate( linked, 1, 1, 0 );
    testLate( linked, 1, 48, 0 );
    testLate( linked, 48, 48, 0 );
    testLate( linked, 256, 48, 0 );
    testLate( linked, 48, 48, 0, 64, 256, 2600 );
    testLate( linked, 48, 48, 0, 64 );
    testLoad( linked, false );
    testLoad( linked, true );
    testLoad( linked, false, 4 );
  }
  testBlocks( 512, 512 );
  testBlocks( 64, 320 );
  for ( int linked = 0; linked < 2; linked++ ) {
    testClocks( linked, 0.9985 );
    testClocks( linked, 1.02 );
  }
  testClocks( false, 0.9985, 512 );
  testClocks( false, 1.02, 512 );
  testClocks( true, 0.9985, 48, 48 );
  testClocks( true, 1.02, 48, 48 );
  testStall( OUTPUT | INPUT, 12, false );
  testStall( OUTPUT | INPUT, 40, true );
  testStall( OUTPUT, 40, false );
  testStall( INPUT, 40, true );

  std::cout << ( failures ? "failed" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
