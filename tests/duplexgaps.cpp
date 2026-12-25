/******************************************/
/*
  duplexgaps.cpp

  Tests that the output of a duplex stream does not
  run empty, that the time from the input to the
  output stays the same, and that getStreamLatency()
  is a part of it. The times are those of
  RtAudio::getStreamTimestamps(): with WASAPI, the
  output has none after a gap. Only silence is played.

  usage: duplexgaps <api> [seconds] [streams] [frames] [stall ms]
    api = the name of an API, as from audioprobe
    seconds = the length of each stream (default = 4)
    streams = how many, one after the other (default = 10)
    frames = the size of the buffer (default = 256)
    stall ms = one callback in each second takes so
      long. The output has a gap then, but no other
      one may follow it (default = 0)
*/
/******************************************/

#include "RtAudio.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

typedef std::chrono::steady_clock Clock;

struct Test {
  RtAudio audio;
  unsigned int rate;
  int stall;                  // milliseconds
  double least, most;         // milliseconds from the input to the output
  std::vector<double> gaps;   // seconds after the start
  int expected;               // gaps after a callback that took too long
  long callbacks, times;
  bool had;
  Clock::time_point begin, stalled;
  Test( RtAudio::Api api ) : audio( api ), rate( 48000 ), stall( 0 ), least( 1e9 ), most( -1e9 ), expected( 0 ), callbacks( 0 ), times( 0 ), had( false ) {}
};

static double seconds( Clock::time_point from, Clock::time_point to ) { return std::chrono::duration<double>( to - from ).count(); }

static int callback( void *output, void *, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Test *test = static_cast<Test *>( data );
  memset( output, 0, frames * 2 * sizeof( float ) );
  const Clock::time_point now = Clock::now();
  const RtAudio::StreamTimestamps stamps = test->audio.getStreamTimestamps();
  if ( test->callbacks++ == 0 ) test->begin = test->stalled = now;
  if ( test->had && !stamps.hasOutputTime ) {
    // The first gap after a stall is the one that it has made.
    if ( test->stalled != test->begin && seconds( test->stalled, now ) < 0.2 && test->expected >= 0 ) test->expected++;
    else if ( test->gaps.size() < 1000 ) test->gaps.push_back( seconds( test->begin, now ) );
    if ( test->stalled != test->begin ) test->stalled = test->begin;
  }
  test->had = stamps.hasOutputTime;
  if ( stamps.hasOutputTime && stamps.hasInputTime ) {
    const double way = (double) (long long) ( stamps.outputTime - stamps.inputTime ) / 1e6;
    test->times++;
    if ( test->stall == 0 ) {
      test->least = std::min( test->least, way );
      test->most = std::max( test->most, way );
    }
  }
  if ( test->stall && test->callbacks % (long) ( test->rate / frames ) == 0 ) {
    std::this_thread::sleep_for( std::chrono::milliseconds( test->stall ) );
    test->stalled = Clock::now();
  }
  return 0;
}

int main( int argc, char *argv[] )
{
  if ( argc < 2 ) {
    std::cout << "usage: duplexgaps <api> [seconds] [streams] [frames] [stall ms]" << std::endl;
    return 1;
  }
  const RtAudio::Api api = RtAudio::getCompiledApiByName( argv[1] );
  const double length = argc > 2 ? atof( argv[2] ) : 4;
  const int streams = argc > 3 ? atoi( argv[3] ) : 10;
  const unsigned int size = argc > 4 ? (unsigned int) atoi( argv[4] ) : 256;
  int failures = 0, gaps = 0;
  if ( api == RtAudio::UNSPECIFIED || length <= 0 || size == 0 ) {
    std::cout << "no such API, or a wrong number" << std::endl;
    return 1;
  }

  for ( int i=0; i<streams; i++ ) {
    Test test( api );
    test.stall = argc > 5 ? atoi( argv[5] ) : 0;
    RtAudio::StreamParameters output, input;
    output.deviceId = test.audio.getDefaultOutputDevice();
    input.deviceId = test.audio.getDefaultInputDevice();
    output.nChannels = input.nChannels = 2;
    if ( output.deviceId == 0 || input.deviceId == 0 ) {
      std::cout << "SKIPPED: no output or no input device" << std::endl;
      return 77;
    }
    unsigned int frames = size;
    if ( test.audio.openStream( &output, &input, RTAUDIO_FLOAT32, test.rate, &frames, callback, &test ) != RTAUDIO_NO_ERROR ||
         test.audio.startStream() != RTAUDIO_NO_ERROR ) return 1;
    std::this_thread::sleep_for( std::chrono::duration<double>( length ) );
    const double latency = 1e3 * test.audio.getStreamLatency() / test.rate;
    const double latencyIn = 1e3 * test.audio.getStreamInputLatency() / test.rate;
    test.audio.closeStream();

    std::cout << "stream " << i + 1 << ": " << test.callbacks << " callbacks of " << frames << " frames, " << test.gaps.size() << " gaps";
    for ( size_t k=0; k<std::min( test.gaps.size(), (size_t) 20 ); k++ ) std::cout << ( k ? ", " : " at " ) << test.gaps[k] << " s";
    if ( test.stall ) std::cout << ", and " << test.expected << " after callbacks of " << test.stall << " ms";
    else std::cout << "; from the input to the output " << test.least << " to " << test.most << " ms, reported " << latency << " ms, " << latencyIn << " of them for the input";
    std::cout << std::endl;
    gaps += (int) test.gaps.size();
    // A stream that hangs makes no gaps, but also few callbacks.
    const bool runs = test.callbacks * (double) frames / test.rate > 0.8 * length - 0.5;
    if ( !runs ) std::cout << "  too few callbacks" << std::endl;
    // The way stays the same. It can have parts that the system does not report.
    // With ALSA, RtAudio itself makes two buffers of it.
    const double longest = api == RtAudio::LINUX_ALSA ? 2e3 * frames / test.rate + 3 : 1e9;
    const bool way = test.stall || ( test.most - test.least <= 3 && test.most <= longest && latency > 0 && latency <= test.most + 3 );
    if ( !test.gaps.empty() || test.times * 2 < test.callbacks || !runs || !way ) failures++;
  }
  std::cout << gaps << " gaps in " << streams * length / 3600 << " hours; " << failures << " of " << streams << " streams failed" << std::endl;
  return failures ? 1 : 0;
}
