/******************************************/
/*
  pipecycles.cpp

  Tests that a duplex stream of PipeWire has no gap
  when it starts while another program holds short
  cycles, and that program ends. The server then makes
  the cycles that the stream has asked for, which it
  counts in its own sample rate. The input must hear
  the output, as with streamtimes.sh. A very low level
  is played.

  The server can leave out an input when something is
  connected, which the test itself does just after the
  start. Less waits from there on, and the longer cycles
  can need a gap, as RtAudio.h says for
  getStreamLatency(). That says nothing about this test,
  so the round is done again. Only the server can prove
  it: the test looks at the buffers before RtAudio gets
  them. An input that RtAudio loses is a failure.

  usage: pipecycles [rate] [frames] [short] [rounds]
    rate, frames = of the stream (default = 44100, 480)
    short = the cycle of the other program (default = 128)
    rounds = how often (default = 4)
  Needs a server that has nothing else to do, and the
  program pw-metadata.
*/
/******************************************/

#include "RtAudio.h"

#include <pipewire/pipewire.h>
#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

static const float LEVEL = 0.001f;
typedef std::chrono::steady_clock Clock;

// What the server gives to the input. RtAudio calls these functions, and they
// call the ones of PipeWire. A stream each for the output and the input.
struct Watch {
  std::atomic<pw_stream *> stream;  // set last, the other one can run already
  pw_stream_events events;
  void ( *process )( void * );
  bool input;
  int calls;                        // of process since a buffer was taken
  bool counted;                     // the last one, as after a loss
  double due, shortest;             // when the next input begins, or 0, and the shortest one, in seconds
};
static Watch watches[2];
static int streams = 0;
static std::atomic<long> seen( 0 ), lost( 0 ); // inputs
static std::atomic<unsigned int> streamRate( 0 );

template <int N> static void process( void *data )
{
  watches[N].calls++;
  watches[N].process( data );
}

extern "C" void pw_stream_add_listener( pw_stream *stream, spa_hook *listener, const pw_stream_events *events, void *data )
{
  static const auto original = reinterpret_cast<decltype( &pw_stream_add_listener )>( dlsym( RTLD_NEXT, "pw_stream_add_listener" ) );
  const int n = streams++ % 2;
  Watch &watch = watches[n];
  if ( !n ) watches[1].stream = nullptr; // of the round before
  watch.stream = nullptr;
  watch.events = *events;
  watch.process = events->process;
  watch.events.process = n ? process<1> : process<0>;
  watch.input = watch.counted = false;
  watch.calls = 0;
  watch.due = watch.shortest = 0;
  watch.stream = stream;
  original( stream, listener, &watch.events, data );
}

extern "C" int pw_stream_connect( pw_stream *stream, enum pw_direction direction, uint32_t target, enum pw_stream_flags flags, const spa_pod **parameters, uint32_t count )
{
  static const auto original = reinterpret_cast<decltype( &pw_stream_connect )>( dlsym( RTLD_NEXT, "pw_stream_connect" ) );
  for ( Watch &watch : watches ) if ( watch.stream == stream ) watch.input = direction == PW_DIRECTION_INPUT;
  return original( stream, direction, target, flags, parameters, count );
}

static void given( Watch &watch, const pw_time &time, const spa_buffer &from )
{
  const double frames = from.datas[0].chunk->size / sizeof( float ) / ( from.n_datas > 1 ? 1 : 2 );
  const bool left = watch.calls > 1; // RtAudio did not take a buffer when it was there
  watch.calls = 0;
  if ( !frames || !time.rate.denom ) return;
  const double begin = (double) time.ticks * time.rate.num / time.rate.denom, length = frames / streamRate;
  watch.shortest = watch.due ? std::min( watch.shortest, length ) : length;
  seen++;
  // More time than the last input lasts: there was none in between. If the next
  // one comes at the same time, this one was only late.
  const bool again = watch.counted && watch.due - begin > 0.5 * watch.shortest;
  watch.counted = watch.due && begin - watch.due > 0.5 * watch.shortest && !left;
  if ( watch.counted ) lost++;
  if ( again ) lost--;
  watch.due = begin + length;
}

extern "C" pw_buffer *pw_stream_dequeue_buffer( pw_stream *stream )
{
  static const auto original = reinterpret_cast<decltype( &pw_stream_dequeue_buffer )>( dlsym( RTLD_NEXT, "pw_stream_dequeue_buffer" ) );
  pw_buffer *buffer = original( stream );
  pw_time time = {};
  for ( Watch &watch : watches ) {
    if ( buffer && watch.stream == stream && watch.input && pw_stream_get_time_n( stream, &time, sizeof( time ) ) == 0 ) given( watch, time, *buffer->buffer );
  }
  return buffer;
}

struct Test {
  std::atomic<long> heard, silences, longest, late;
  std::atomic<unsigned int> most;   // the longest cycle, in frames of the stream
  std::atomic<bool> counts;
  long silent;
  unsigned int rate, before;
  long calls;
  Clock::time_point last;
  Test() : heard( 0 ), silences( 0 ), longest( 0 ), late( 0 ), most( 0 ), counts( false ), silent( 0 ), rate( 0 ), before( 0 ), calls( 0 ) {}
};

static int callback( void *output, void *input, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Test *test = static_cast<Test *>( data );
  const float *in = static_cast<const float *>( input );
  float *out = static_cast<float *>( output );
  std::fill( out, out + 2 * frames, LEVEL );
  // The computer has missed a cycle. That makes a gap which says nothing.
  const Clock::time_point now = Clock::now();
  const double cycles = std::chrono::duration<double>( now - test->last ).count() * test->rate / std::max( frames, test->before );
  if ( ++test->calls > 20 && cycles > 1.7 ) test->late++;
  test->last = now;
  test->before = frames;
  if ( !test->counts ) return 0;
  test->most = std::max( test->most.load(), frames );
  for ( unsigned int i=0; i<frames; i++ ) {
    if ( std::fabs( in[2*i] ) > 0.5f * LEVEL ) {
      test->heard++;
      test->silent = 0;
      continue;
    }
    if ( ++test->silent == 1 ) test->silences++;
    test->longest = std::max( test->longest.load(), test->silent );
  }
  return 0;
}

static bool force( const std::string &frames )
{
  return std::system( ( "pw-metadata -n settings 0 clock.force-quantum " + frames + " > /dev/null 2>&1" ).c_str() ) == 0;
}

static void wait( double seconds ) { std::this_thread::sleep_for( std::chrono::duration<double>( seconds ) ); }

int main( int argc, char *argv[] )
{
  const unsigned int rate = argc > 1 ? (unsigned int) atoi( argv[1] ) : 44100, size = argc > 2 ? (unsigned int) atoi( argv[2] ) : 480;
  const std::string few = argc > 3 ? argv[3] : "128";
  const int rounds = argc > 4 ? atoi( argv[4] ) : 4;
  int good = 0, failures = 0, again = 0, wasLate = 0, wasLost = 0;
  streamRate = rate;
  // A round in which the computer was late, or the server left out an input, is
  // done again, but not for ever.
  for ( int i=0; i<3*rounds && good<rounds; i++ ) {
    Test test;
    test.rate = rate;
    seen = lost = 0;
    if ( !force( few ) ) return 1;
    RtAudio audio( RtAudio::LINUX_PIPE );
    RtAudio::StreamParameters output, input;
    output.deviceId = audio.getDefaultOutputDevice();
    input.deviceId = audio.getDefaultInputDevice();
    output.nChannels = input.nChannels = 2;
    unsigned int frames = size;
    if ( audio.openStream( &output, &input, RTAUDIO_FLOAT32, rate, &frames, callback, &test ) || audio.startStream() ) return 1;
    wait( 1.5 ); // until it is connected and heard
    test.counts = true;
    wait( 0.5 );
    const long before = audio.getStreamLatency();
    const unsigned int first = test.most;
    const long begun = test.silences;
    if ( !force( "0" ) ) return 1;
    wait( 1 );
    const long after = audio.getStreamLatency();
    audio.closeStream();
    wait( 0.5 ); // streamtimes.sh must see that it is gone before the next one comes
    std::cout << rate << " Hz, " << size << " frames: cycles of " << first << ", then " << test.most << "; latency " << before << ", then " << after << "; "
              << test.heard << " frames heard, " << begun << " gaps before the change and " << test.silences - begun << " after it (at most "
              << test.longest << " frames), " << test.late << " late callbacks, " << lost << " inputs left out by the server" << std::endl;
    if ( test.late || lost ) {
      again++;
      if ( lost ) wasLost++;
      if ( test.late ) wasLate++;
      continue;
    }
    good++;
    if ( !seen || begun || test.silences || test.heard < rate || test.most <= first ) {
      failures++;
      std::cout << "  FAILED: " << ( !seen ? "the test does not see the buffers of the server" : test.silences ? "the sound has a gap" : test.heard < rate ? "the sound is not heard" : "the server did not make longer cycles" ) << std::endl;
    }
  }
  std::cout << good << " rounds count, " << again << " were done again: the server left out an input in " << wasLost << ", the computer was late in " << wasLate << std::endl;
  if ( good < rounds ) std::cout << "FAILED: too many rounds were done again to tell" << std::endl;
  std::cout << ( failures || good < rounds ? "failed" : "passed" ) << std::endl;
  return failures || good < rounds ? 1 : 0;
}
