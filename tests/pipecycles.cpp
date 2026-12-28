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
  start, or when the computer is busy. Silence in its
  place is right: the time of the input goes on as if
  nothing had happened. After silence that is not needed
  it would be behind. If the reserve is shorter than four
  cycles, nothing takes the place of that input: its time
  jumps, and one cycle less waits. When frames are missing
  later, one gap is right, no longer than the reserve.

  usage: pipecycles [rate] [frames] [short] [rounds]
    rate, frames = of the stream (default = 44100, 480)
    short = the cycle of the other program (default = 128)
    rounds = how often (default = 4)
  Needs a server that has nothing else to do, and the
  program pw-metadata.
*/
/******************************************/

#include "RtAudio.h"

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

struct Test {
  RtAudio *audio;
  std::atomic<long> heard, silences, longest, late, jumps, filled;
  std::atomic<unsigned int> most;   // the longest cycle, in frames of the stream
  std::atomic<bool> counts;
  long silent;
  bool gap;                         // since that time
  unsigned int rate, before;
  long calls;
  unsigned long long time;          // of the last input, or 0
  long passed;                      // frames since then
  double behind;                    // frames by which that time went on by more, or less
  Clock::time_point last;
  Test() : audio( nullptr ), heard( 0 ), silences( 0 ), longest( 0 ), late( 0 ), jumps( 0 ), filled( 0 ), most( 0 ), counts( false ), silent( 0 ), gap( false ), rate( 0 ), before( 0 ), calls( 0 ), time( 0 ), passed( 0 ), behind( 0 ) {}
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
  // More time from one input to the next than the frames between them last: one is
  // lost. The same time, with silence between them: that is in the place of one.
  const RtAudio::StreamTimestamps times = test->audio->getStreamTimestamps();
  double more = 0;
  if ( times.hasInputTime ) {
    if ( test->time ) more = ( (double) times.inputTime - (double) test->time ) * 1e-9 * test->rate - test->passed;
    if ( more > 0.5 * test->before ) test->jumps++;
    else if ( more < -0.5 * test->before && !test->gap && test->behind > 0.5 * test->before ) test->jumps--; // it was only late
    else if ( test->gap && more + test->behind > -0.25 * std::min( test->before, frames ) ) test->filled++;
    test->time = times.inputTime;
    test->passed = 0;
    test->gap = false;
  }
  if ( !test->gap ) test->behind = more; // silence can begin in this block, before or after its input
  test->passed += frames;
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
    if ( ++test->silent == 1 ) {
      test->silences++;
      test->gap = true;
    }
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
  int good = 0, failures = 0, again = 0;
  // A round in which the computer was late is done again, but not for ever.
  for ( int i=0; i<3*rounds && good<rounds; i++ ) {
    Test test;
    test.rate = rate;
    if ( !force( few ) ) return 1;
    RtAudio audio( RtAudio::LINUX_PIPE );
    test.audio = &audio;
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
    const long begun = test.silences - test.filled;
    if ( !force( "0" ) ) return 1;
    wait( 1 );
    const long after = audio.getStreamLatency();
    audio.closeStream();
    wait( 0.5 ); // streamtimes.sh must see that it is gone before the next one comes
    const long gaps = test.silences - test.filled;
    std::cout << rate << " Hz, " << size << " frames: cycles of " << first << ", then " << test.most << "; latency " << before << ", then " << after << "; "
              << test.heard << " frames heard, " << begun << " gaps before the change and " << gaps - begun << " after it (at most "
              << test.longest << " frames), " << test.late << " late callbacks, " << test.jumps << " inputs lost without silence, " << test.filled << " with it" << std::endl;
    if ( test.late ) continue;
    // Each of them explains one gap, no longer than the reserve.
    const bool lost = gaps && gaps <= test.jumps && test.longest <= after + 8;
    // Four cycles are enough, unless another call was late, too. That is rare. A
    // cycle can be one frame longer with another rate.
    if ( lost && 4 * first <= test.most + 4 && again++ < 1 + rounds / 20 ) continue;
    good++;
    if ( ( gaps && !( lost && 4 * first > test.most + 4 ) ) || test.heard < rate || test.most <= first ) {
      failures++;
      std::cout << "  FAILED: " << ( gaps ? "the sound has a gap" : test.heard < rate ? "the sound is not heard" : "the server did not make longer cycles" ) << std::endl;
    }
  }
  if ( good < rounds ) std::cout << "FAILED: the system was late too often to tell" << std::endl;
  std::cout << ( failures || good < rounds ? "failed" : "passed" ) << std::endl;
  return failures || good < rounds ? 1 : 0;
}
