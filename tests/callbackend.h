/******************************************/
/*
  callbackend.h

  Tests RtAudio::waitForCallbackEnd() with any API,
  for streamstops.cpp and alsalost.cpp. It only plays
  silence.
*/
/******************************************/

#ifndef CALLBACKEND_H
#define CALLBACKEND_H

#include "RtAudio.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <thread>

namespace callbackend {

typedef std::chrono::steady_clock Clock;
static inline double since( Clock::time_point begin ) { return std::chrono::duration<double>( Clock::now() - begin ).count(); }
static inline void pause( int us ) { std::this_thread::sleep_for( std::chrono::microseconds( us ) ); }

static int faults = 0;
static inline bool check( bool ok, const char *text )
{
  if ( !ok ) {
    faults++;
    std::cout << "FAILED: " << text << std::endl;
  }
  return ok;
}

struct Stream {
  RtAudio audio;
  std::atomic<RtAudio *> other;       // its callback calls waitForCallbackEnd() of this one
  std::atomic<int> run;               // raised by the test before each start
  std::atomic<int> inside, callbacks; // of all runs
  std::atomic<int> begun;             // the same, counted when a callback begins
  std::atomic<int> of;                // the run in which the last callback began
  std::atomic<int> old;               // callbacks that began in one run and ended in the next one
  std::atomic<int> sleepUs, result, asked;
  std::atomic<int> held, alsoHeld;    // runs whose callback does not return

  explicit Stream( RtAudio::Api api ) : audio( api, []( RtAudioErrorType, const std::string & ) {} ), other( NULL ),
    run( 0 ), inside( 0 ), callbacks( 0 ), begun( 0 ), of( 0 ), old( 0 ), sleepUs( 0 ), result( 0 ), asked( -1 ), held( 0 ), alsoHeld( 0 ) {}

  static int callback( void *output, void *, unsigned int frames, double, RtAudioStreamStatus, void *data )
  {
    Stream *stream = static_cast<Stream *>( data );
    const int run = stream->run;
    stream->of = run;
    stream->begun++;
    stream->inside++;
    if ( output ) memset( output, 0, frames * 2 * sizeof( float ) );
    RtAudio *other = stream->other;
    if ( other && stream->asked < 0 ) {
      const Clock::time_point begin = Clock::now();
      const bool answer = other->waitForCallbackEnd( 5000 );
      stream->asked = answer || since( begin ) > 1 ? 1 : 0;
    }
    if ( stream->sleepUs ) pause( stream->sleepUs );
    while ( stream->held == run || stream->alsoHeld == run ) pause( 200 );
    if ( run != stream->run ) stream->old++;
    stream->callbacks++;
    const int result = stream->result;
    stream->inside--;
    return result;
  }

  // 0 is no device.
  bool open( unsigned int outputDevice, unsigned int inputDevice = 0 )
  {
    RtAudio::StreamParameters output, input;
    output.deviceId = outputDevice;
    input.deviceId = inputDevice;
    output.nChannels = input.nChannels = 2;
    unsigned int frames = 256;
    return audio.openStream( outputDevice ? &output : NULL, inputDevice ? &input : NULL, RTAUDIO_FLOAT32,
                             audio.getDeviceInfo( outputDevice ? outputDevice : inputDevice ).preferredSampleRate, &frames, callback, this ) == RTAUDIO_NO_ERROR;
  }

  bool start() { run++; return audio.startStream() == RTAUDIO_NO_ERROR; }

  bool calls( int more = 1 )
  {
    const int before = callbacks;
    return until( [&] { return callbacks >= before + more; } );
  }

  template<typename Condition> static bool until( Condition condition )
  {
    const Clock::time_point begin = Clock::now();
    while ( !condition() ) {
      if ( since( begin ) > 5 ) return false;
      pause( 200 );
    }
    return true;
  }
};

// At any moment of the callback.
static inline bool testStops( Stream &stream, const char *name, int stops )
{
  stream.sleepUs = 2000;
  int ran = 0, after = 0;
  double longest = 0;
  for ( int i=0; i<stops; i++ ) {
    if ( !check( stream.start() && stream.calls( 2 ), "the stream runs" ) ) return false;
    pause( i * 37 % 5000 );
    if ( i % 2 ) stream.audio.abortStream();
    else stream.audio.stopStream();
    if ( stream.inside ) ran++;
    const Clock::time_point begin = Clock::now();
    if ( !check( stream.audio.waitForCallbackEnd( 5000 ), "true after a stop" ) ) return false;
    longest = std::max( longest, since( begin ) );
    if ( stream.inside ) after++;
    const int callbacks = stream.callbacks;
    if ( i % 10 == 0 ) pause( 20000 );
    if ( callbacks != stream.callbacks ) after++;
  }
  std::cout << "  " << name << ", " << stops << " stops: after " << ran << " of them the callback still ran; after the wait " << after << ", and " << stream.old
            << " callbacks reached the next start; the longest wait took " << longest * 1000 << " ms" << std::endl;
  check( after == 0, "no callback after the wait" );
  check( stream.old == 0, "no callback reaches the next start" );
  return true;
}

// The callback ends the stream with its result while the application stops it,
// or just before that, or alone. Then the next start works.
static inline bool testResults( Stream &stream )
{
  double longest = 0;
  for ( int i=0; i<12; i++ ) {
    const int result = i % 2 + 1;
    const int when = i / 2 % 3;
    const bool aborts = i >= 6;
    stream.held = stream.run + 1;
    stream.result = result;
    if ( !check( stream.start() && Stream::until( [&] { return stream.inside > 0; } ), "the stream runs" ) ) return false;
    std::thread release( [&] { if ( when == 0 ) pause( 20000 ); stream.held = 0; } );
    if ( when == 1 ) Stream::until( [&] { return stream.inside == 0; } );
    if ( when == 2 ) check( Stream::until( [&] { return !stream.audio.isStreamRunning(); } ), "the callback ends the stream" );
    const Clock::time_point begin = Clock::now();
    if ( when != 2 ) {
      if ( aborts ) stream.audio.abortStream();
      else stream.audio.stopStream();
    }
    longest = std::max( longest, since( begin ) );
    release.join();
    const bool over = stream.audio.waitForCallbackEnd( 5000 );
    stream.result = 0;
    if ( !check( over, "true after the end of the stream" ) ) return false;
    if ( !check( stream.start(), "start after a callback that ended the stream" ) ) return false;
    // A late end of the last run would stop this one.
    if ( !check( stream.calls( 3 ), "callbacks after that start" ) ) return false;
    pause( 60000 );
    if ( !check( stream.calls( 2 ) && stream.audio.isStreamRunning(), "the stream still runs after that" ) ) return false;
    stream.audio.abortStream();
    stream.audio.waitForCallbackEnd( 5000 );
  }
  std::cout << "  the longest stop with a result of the callback took " << longest * 1000 << " ms" << std::endl;
  return true;
}

// "find" gives the number of the output device for an RtAudio object.
template<typename Find> int test( RtAudio::Api api, Find find, int stops = 200 )
{
  faults = 0;
  std::cout << "waitForCallbackEnd()" << std::endl;
  Stream stream( api );
  check( stream.audio.waitForCallbackEnd( 0 ), "true without a stream" );
  if ( !check( stream.open( find( stream.audio ) ), "open the stream" ) ) return faults;
  check( stream.audio.waitForCallbackEnd( 0 ), "true before the first start" );

  if ( !testStops( stream, "output", stops ) ) return faults;

  // The result of a callback is part of its run, and does not stop the next one.
  stream.sleepUs = 0;
  // A sink of PulseAudio that has no device needs two seconds to play the rest.
  for ( int i=0; i<stops / 5; i++ ) {
    stream.held = stream.run + 1;
    stream.result = i % 4 ? 2 : 1;
    if ( !check( stream.start() && Stream::until( [&] { return stream.inside > 0; } ), "the stream runs" ) ) return faults;
    std::thread release( [&] { pause( i * 41 % 3000 ); stream.held = 0; } );
    pause( i * 23 % 3000 );
    // Refused when the callback has just ended the stream itself.
    if ( stream.audio.abortStream() != RTAUDIO_NO_ERROR ) stream.audio.stopStream();
    const bool over = stream.audio.waitForCallbackEnd( 5000 );
    stream.result = 0;
    release.join();
    if ( !check( over, "true after a stop of a callback that ends the stream" ) ) return faults;
    if ( stream.audio.isStreamRunning() ) stream.audio.abortStream();
    if ( !check( stream.start() && stream.calls( 3 ) && stream.audio.isStreamRunning(), "the result of an old callback does not stop the next run" ) ) return faults;
    stream.audio.abortStream();
    stream.audio.waitForCallbackEnd( 5000 );
  }

  if ( !testResults( stream ) ) return faults;

  check( stream.start() && stream.calls(), "the stream runs" );
  Clock::time_point begin = Clock::now();
  check( !stream.audio.waitForCallbackEnd( 5000 ) && since( begin ) < 1, "false at once while the stream runs" );

  // Two callbacks, one of the stream itself and one of another stream. Only one
  // stream can be open with ASIO.
  if ( api != RtAudio::WINDOWS_ASIO ) {
    Stream second( api );
    if ( check( second.open( find( second.audio ) ), "open a second stream" ) ) {
      check( second.start() && second.calls(), "the second stream runs" );
      stream.other = &stream.audio;
      check( Stream::until( [&] { return stream.asked >= 0; } ) && stream.asked == 0, "false at once in the callback of the stream" );
      stream.audio.stopStream();
      check( stream.audio.waitForCallbackEnd( 5000 ), "true after a stop" );
      second.other = &stream.audio;
      check( Stream::until( [&] { return second.asked >= 0; } ), "the second stream goes on" );
      check( second.asked == 0, "false at once in the callback of another stream" );
      second.audio.stopStream();
      check( second.audio.waitForCallbackEnd( 5000 ), "true after a stop" );
      check( second.start() && second.calls( 3 ), "another stream starts while the first one is stopped" );
      second.audio.stopStream();
    }
  }
  return faults;
}

// The same stops for an input, alone and with an output. "input" gives its
// number, or 0 if there is none that may be opened.
template<typename Find, typename Input> int testInput( RtAudio::Api api, Find find, Input input, int stops = 40 )
{
  faults = 0;
  for ( int duplex=0; duplex<2; duplex++ ) {
    Stream stream( api );
    const unsigned int id = input( stream.audio );
    if ( id == 0 ) {
      std::cout << "  no input: skipped" << std::endl;
      return faults;
    }
    if ( !check( stream.open( duplex ? find( stream.audio ) : 0, id ), duplex ? "open a duplex stream" : "open an input stream" ) ) return faults;
    if ( !testStops( stream, duplex ? "duplex" : "input", stops ) ) return faults;
    if ( !testResults( stream ) ) return faults;
  }
  return faults;
}

// Another thread stops the stream while the callback does not return. Many
// systems wait for the callback before their stop returns, and set the state
// before that. The answer is never true before the callback is over, and no
// other one begins after it.
template<typename Find> int testStopElsewhere( RtAudio::Api api, Find find )
{
  faults = 0;
  std::cout << "waitForCallbackEnd() while another thread stops the stream" << std::endl;
  Stream stream( api );
  if ( !check( stream.open( find( stream.audio ) ), "open the stream" ) ) return faults;
  int early = 0, looks = 0;
  for ( int i=0; i<10; i++ ) {
    if ( !check( stream.start() && stream.calls( 2 ), "the stream runs" ) ) return faults;
    stream.held = stream.run.load();
    if ( !check( Stream::until( [&] { return stream.inside > 0; } ), "the callback is held" ) ) stream.held = 0;
    std::thread stop( [&] { if ( i % 2 ) stream.audio.abortStream(); else stream.audio.stopStream(); } );
    const Clock::time_point begin = Clock::now();
    while ( since( begin ) < 0.03 ) {
      const bool over = stream.audio.waitForCallbackEnd( 0 );
      if ( over && stream.inside ) early++;
      looks++;
      std::this_thread::yield();
    }
    stream.held = 0;
    stop.join();
    check( stream.audio.waitForCallbackEnd( 5000 ), "true after the stop of another thread" );
    check( stream.inside == 0, "no callback after the wait" );
  }
  std::cout << "  " << looks << " answers while the callback was held, " << early << " of them too early" << std::endl;
  check( early == 0, "not true while the callback runs" );
  int late = 0;
  for ( int i=0; i<40; i++ ) {
    if ( !check( stream.start() && stream.calls( 2 ), "the stream runs" ) ) return faults;
    std::atomic<bool> stopped( false );
    std::thread stop( [&] { pause( i * 211 % 7000 ); stream.audio.abortStream(); stopped = true; } );
    while ( !stream.audio.waitForCallbackEnd( 0 ) && !stopped ) std::this_thread::yield();
    if ( stream.audio.waitForCallbackEnd( 5000 ) ) {
      const int begun = stream.begun;
      pause( 1000 );
      stop.join();
      pause( 5000 );
      if ( begun != stream.begun ) late++;
    }
    else {
      stop.join();
      check( false, "true after the stop of another thread" );
    }
  }
  std::cout << "  " << late << " callbacks after the answer in 40 stops" << std::endl;
  check( late == 0, "no callback begins after the answer" );
  return faults;
}

// A callback that does not return, only for an API that can stop the stream
// then. Another thread starts or closes the stream during the wait.
template<typename Find> int testHeld( RtAudio::Api api, Find find )
{
  faults = 0;
  std::cout << "waitForCallbackEnd() with a callback that does not return" << std::endl;
  for ( int what=0; what<3; what++ ) {
    Stream stream( api );
    if ( !check( stream.open( find( stream.audio ) ) && stream.start() && stream.calls( 2 ), "the stream runs" ) ) return faults;
    stream.held = 1;
    check( Stream::until( [&] { return stream.inside > 0; } ), "the callback is held" );
    pause( 2000 );
    stream.audio.abortStream();
    Clock::time_point begin = Clock::now();
    check( !stream.audio.waitForCallbackEnd( 50 ) && since( begin ) >= 0.049 && since( begin ) < 1, "false after the limit" );
    begin = Clock::now();
    check( !stream.audio.waitForCallbackEnd( 0 ) && since( begin ) < 0.5, "false at once with no time" );
    std::atomic<int> answer( -1 );
    std::atomic<bool> begun( false );
    std::thread waits( [&] { begun = true; answer = stream.audio.waitForCallbackEnd( 5000 ); if ( stream.inside && stream.of == 1 ) answer = 2; } );
    Stream::until( [&] { return begun.load(); } );
    pause( 100000 );
    check( answer == -1, "it waits" );
    std::thread second;
    stream.alsoHeld = 2; // the answer is about the first run, and not about this one
    if ( what == 1 ) second = std::thread( [&] { stream.start(); } );
    if ( what == 2 ) second = std::thread( [&] { stream.audio.closeStream(); } );
    pause( 20000 );
    check( answer == -1, "it still waits" );
    stream.held = 0;
    begin = Clock::now();
    waits.join();
    check( since( begin ) < 2, "the answer comes soon" );
    stream.alsoHeld = 0;
    if ( second.joinable() ) second.join();
    check( answer == 1, "true when the callback of the stopped run is over" );
    if ( what == 1 ) check( stream.calls( 3 ) && stream.audio.isStreamRunning(), "the new run goes on" );
    if ( what == 2 ) check( !stream.audio.isStreamOpen() && stream.audio.waitForCallbackEnd( 0 ), "the stream is closed" );
  }
  return faults;
}

}

#endif
