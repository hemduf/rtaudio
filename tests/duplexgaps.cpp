/******************************************/
/*
  duplexgaps.cpp

  Tests that the output of a duplex stream does not
  run empty, that the time from the input to the
  output stays the same, and that getStreamLatency()
  is a part of it. The times are those of
  RtAudio::getStreamTimestamps(): with WASAPI, the
  output has none after a gap. Only silence is
  played, except for the last part. With WASAPI and
  the loop, each gap must have a status, and each
  status a gap.

  usage: duplexgaps <api> [seconds] [streams] [frames] [stall ms] [loop|heard|-] [load %] [device ms]
    api = the name of an API, as from audioprobe
    seconds = the length of each stream (default = 4)
    streams = how many, one after the other (default = 10)
    frames = the size of the buffer (default = 256)
    stall ms = one callback in each second takes so
      long. The output can have a gap then, but no
      other one may follow it (default = 0)
    loop = the word "loop" if the input hears what the
      output plays, as a virtual cable. Each channel
      gets a very low level of its own then, and must
      arrive in its place. With the word "heard", it is
      the same, but nobody asks for the times, and only
      the sound tells the gaps.
    load % = the time that each callback takes, as a
      part of its buffer (default = 0). With 90 or more,
      which hardly keeps up, only the sound that comes
      through is counted. This needs the loop.
    device ms = the most that the devices can add to
      the latency without telling it (default = 10).
      It is 70 for the virtual cable VB-CABLE.
*/
/******************************************/

#include "RtAudio.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

typedef std::chrono::steady_clock Clock;

static const float LEVEL = 0.001f;

struct Gap { double time, without, stalled; }; // seconds after the start, without a callback before it, and since the last stall

struct Test {
  RtAudio audio;
  unsigned int rate;
  int stall;                  // milliseconds
  int load;                   // percent
  bool loop;
  double least, most;         // milliseconds from the input to the output, since the last stall
  double spread;              // the largest difference of them
  double absent;              // the longest time without output times, in seconds
  double more;                // the last one, less getStreamLatency()
  std::vector<Gap> gaps;
  double without[3];          // the last times between two callbacks, in seconds
  int expected;               // gaps after a callback that took too long
  int late;                   // gaps after a time without a callback that is longer than the output must last
  int lost;                   // times that the input went on later than it must
  long callbacks, times, first; // first: the callback that got the first time
  long heard, wrong;          // frames with the levels of the output, and with others
  float low[2], high[2];      // the least and the most of the wrong ones, of each channel
  bool had, waiting;
  bool stamps;                // ask for the times; without them, only the sound tells the gaps
  int silent;                 // frames of silence one after the other in the input
  int silences;               // times that this was 1 ms or more
  int excused;                // those that a long callback has made
  int longest;                // frames of the longest one
  double lateTime;            // when a callback last came after such a time, in seconds after the start, or less than 0
  unsigned long long next;    // when the input of the next callback begins, or 0
  Clock::time_point begin, stalled, last, lastTime;
  std::vector<double> silentAt, lostAt;       // seconds after the start: silence is heard, and input is missing
  std::vector<double> underflowAt, overflowAt; // the same for the status
  Test( RtAudio::Api api ) : audio( api ), rate( 48000 ), stall( 0 ), load( 0 ), loop( false ), stamps( true ) { clear(); }
  // Not while the callback runs.
  void clear( void )
  {
    least = 1e9;
    most = -1e9;
    more = 1e9;
    spread = absent = 0;
    gaps.clear();
    for ( std::vector<double> *list : { &silentAt, &lostAt, &underflowAt, &overflowAt } ) {
      list->clear();
      list->reserve( 10000 );
    }
    std::fill( without, without + 3, 0 );
    expected = late = lost = 0;
    callbacks = times = heard = wrong = 0;
    first = -1;
    low[0] = low[1] = 1;
    high[0] = high[1] = -1;
    had = waiting = false;
    silent = silences = excused = longest = 0;
    lateTime = -1;
    next = 0;
  }
};

static double seconds( Clock::time_point from, Clock::time_point to ) { return std::chrono::duration<double>( to - from ).count(); }

static void add( std::vector<double> &list, double time ) { if ( list.size() < list.capacity() ) list.push_back( time ); }

// How many of these times have none in the other list that is at most so much
// before it or after it.
static int without( const std::vector<double> &times, const std::vector<double> &others, double before, double after )
{
  int n = 0;
  for ( double time : times ) n += std::none_of( others.begin(), others.end(), [&]( double other ) { return other > time - before && other < time + after; } );
  return n;
}

static int callback( void *output, void *input, unsigned int frames, double, RtAudioStreamStatus status, void *data )
{
  Test *test = static_cast<Test *>( data );
  const float *in = static_cast<const float *>( input );
  float *out = static_cast<float *>( output );
  const Clock::time_point now = Clock::now();
  RtAudio::StreamTimestamps stamps;
  if ( test->stamps ) stamps = test->audio.getStreamTimestamps();
  if ( test->callbacks == 0 ) test->begin = test->lastTime = test->last = now;
  const double time = seconds( test->begin, now );
  if ( status & RTAUDIO_OUTPUT_UNDERFLOW ) add( test->underflowAt, time );
  if ( status & RTAUDIO_INPUT_OVERFLOW ) add( test->overflowAt, time );
  test->without[2] = test->without[1];
  test->without[1] = test->without[0];
  test->without[0] = seconds( test->last, now );
  // The callback comes with the input, which has periods of 10 ms. The output
  // lasts when one of them is left out, and 2 ms more. After a longer time the
  // system was late.
  const double most = 0.012 + 0.01 * std::ceil( 100. * frames / test->rate );
  if ( test->without[0] > most ) test->lateTime = seconds( test->begin, now );

  for ( unsigned int i=0; i<frames; i++ ) {
    out[2*i] = test->loop ? LEVEL : 0;
    out[2*i+1] = test->loop ? 2 * LEVEL : 0;
    if ( !test->loop ) continue;
    if ( std::fabs( in[2*i] ) + std::fabs( in[2*i+1] ) < 0.5f * LEVEL ) {
      // Before that, the end of the last stream can still be heard.
      if ( (double) test->callbacks * frames <= 0.5 * test->rate ) continue;
      test->longest = std::max( test->longest, ++test->silent );
      if ( test->silent == 8 ) add( test->silentAt, time );
      if ( test->silent == (int) test->rate / 1000 ) {
        test->silences++;
        // The gap is heard some time after it was made.
        if ( test->stall > 20 && seconds( test->stalled, now ) < 0.4 ) test->excused++;
        if ( !test->stamps && !test->stall && test->lateTime >= 0 && seconds( test->begin, now ) - test->lateTime < 0.3 ) test->late++;
      }
      continue;
    }
    test->silent = 0;
    // The system can convert the rate, which changes some frames at an edge.
    if ( std::fabs( in[2*i] - LEVEL ) < 0.2f * LEVEL && std::fabs( in[2*i+1] - 2 * LEVEL ) < 0.2f * LEVEL ) test->heard++;
    else {
      test->wrong++;
      for ( int c=0; c<2; c++ ) {
        test->low[c] = std::min( test->low[c], in[2*i+c] );
        test->high[c] = std::max( test->high[c], in[2*i+c] );
      }
    }
  }

  if ( test->had && !stamps.hasOutputTime ) {
    // The first gap after a stall is the one that it has made.
    if ( test->waiting && seconds( test->stalled, now ) < 0.2 ) test->expected++;
    else {
      const Gap gap = { seconds( test->begin, now ), *std::max_element( test->without, test->without + 3 ), test->stall ? seconds( test->stalled, now ) : 0 };
      if ( gap.without > most ) test->late++;
      else if ( test->gaps.size() < 1000 ) test->gaps.push_back( gap );
    }
    test->waiting = false;
    test->least = 1e9;
    test->most = -1e9;
  }
  // What the system could not keep during a stall is lost, and the rest is
  // heard that much sooner.
  if ( stamps.hasInputTime ) {
    if ( test->next && (long long) ( stamps.inputTime - test->next ) > 3000000 ) {
      test->lost++;
      add( test->lostAt, time );
      test->least = 1e9;
      test->most = -1e9;
    }
    test->next = stamps.inputTime + frames * 1000000000ull / test->rate;
  }
  test->had = stamps.hasOutputTime;
  test->last = now;
  test->absent = std::max( test->absent, seconds( test->lastTime, now ) );
  if ( stamps.hasOutputTime ) test->lastTime = now;
  if ( stamps.hasOutputTime && stamps.hasInputTime ) {
    const double way = (double) (long long) ( stamps.outputTime - stamps.inputTime ) / 1e6;
    test->more = way - 1e3 * test->audio.getStreamLatency() / test->rate;
    if ( test->times++ == 0 ) test->first = test->callbacks;
    test->least = std::min( test->least, way );
    test->most = std::max( test->most, way );
    test->spread = std::max( test->spread, test->most - test->least );
  }
  while ( test->load && seconds( now, Clock::now() ) < 0.01 * test->load * frames / test->rate ) {}
  if ( test->stall && ++test->callbacks % std::max( (long) ( test->rate / frames ), 1L ) == 0 ) {
    std::this_thread::sleep_for( std::chrono::milliseconds( test->stall ) );
    test->stalled = Clock::now();
    test->waiting = test->stall > 20; // shorter ones make no gap
  }
  else if ( !test->stall ) test->callbacks++;
  return 0;
}

int main( int argc, char *argv[] )
{
  if ( argc < 2 ) {
    std::cout << "usage: duplexgaps <api> [seconds] [streams] [frames] [stall ms] [loop|heard|-] [load %] [device ms]" << std::endl;
    return 1;
  }
  const RtAudio::Api api = RtAudio::getCompiledApiByName( argv[1] );
  const double length = argc > 2 ? atof( argv[2] ) : 4;
  const int streams = argc > 3 ? atoi( argv[3] ) : 10;
  const unsigned int size = argc > 4 ? (unsigned int) atoi( argv[4] ) : 256;
  int failures = 0, gaps = 0, late = 0;
  if ( api == RtAudio::UNSPECIFIED || length <= 0 || size == 0 ) {
    std::cout << "no such API, or a wrong number" << std::endl;
    return 1;
  }

  for ( int i=0; i<streams; i++ ) {
    Test test( api );
    test.stall = argc > 5 ? atoi( argv[5] ) : 0;
    test.stamps = argc <= 6 || std::string( argv[6] ) != "heard";
    test.loop = argc > 6 && ( std::string( argv[6] ) == "loop" || !test.stamps );
    test.load = argc > 7 ? atoi( argv[7] ) : 0;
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
    // Every second stream starts again while the device still plays the rest:
    // the first times must be right then, too.
    bool begins = true;
    if ( i % 2 ) {
      std::this_thread::sleep_for( std::chrono::milliseconds( 150 ) );
      if ( test.audio.stopStream() != RTAUDIO_NO_ERROR ) return 1;
      begins = test.gaps.empty();
      late += test.late;
      test.clear();
      if ( test.audio.startStream() != RTAUDIO_NO_ERROR ) return 1;
    }
    std::this_thread::sleep_for( std::chrono::duration<double>( length ) );
    const double latency = 1e3 * test.audio.getStreamLatency() / test.rate;
    test.audio.closeStream();

    std::cout << "stream " << i + 1 << ": " << test.callbacks << " callbacks of " << frames << " frames, " << test.gaps.size() << " gaps";
    for ( size_t k=0; k<std::min( test.gaps.size(), (size_t) 20 ); k++ ) {
      std::cout << ( k ? ", " : " at " ) << test.gaps[k].time << " s (" << 1e3 * test.gaps[k].without << " ms without a callback";
      if ( test.stall ) std::cout << ", " << 1e3 * test.gaps[k].stalled << " ms after a long one";
      std::cout << ")";
    }
    if ( test.late ) std::cout << ", and " << test.late << " after the system was late";
    if ( test.stall ) std::cout << ", and " << test.expected << " after callbacks of " << test.stall << " ms";
    if ( test.lost ) std::cout << ", input lost " << test.lost << " times";
    if ( test.load ) std::cout << ", load " << test.load << "%";
    std::cout << "; first time in callback " << test.first << "; latency " << latency << " ms, and " << test.more
              << " more by the times, which move by " << test.spread
              << "; without them for up to " << 1e3 * test.absent << " ms";
    if ( test.loop ) std::cout << "; " << test.heard << " frames heard, silent " << test.silences << " times (at most " << 1e3 * test.longest / test.rate << " ms), " << test.wrong << " wrong";
    if ( test.wrong ) std::cout << " (" << test.low[0] << " to " << test.high[0] << " and " << test.low[1] << " to " << test.high[1] << ")";
    std::cout << std::endl;

    gaps += (int) test.gaps.size();
    late += test.late;
    bool ok = true;
    const auto check = [&]( bool condition, const char *text ) { if ( !condition ) { ok = false; std::cout << "  FAILED: " << text << std::endl; } };
    const double given = test.callbacks * (double) frames;
    // A stream that hangs, or never begins, makes no gaps either.
    check( test.loop ? test.heard > 0.7 * given - 0.3 * test.rate : test.load < 90, "the sound comes through" );
    if ( test.loop ) check( test.wrong * 50 < test.heard, "each channel arrives in its place" );
    // A longer callback makes a gap. If that is about as long as the output
    // lasts, WASAPI does not say whether there was one, and the times are absent
    // until there surely is one. Then only the sound can tell the gaps.
    const bool maybe = api == RtAudio::WINDOWS_WASAPI && test.stall > 20 && test.stall < latency + 15;
    if ( test.load < 90 ) {
      check( begins && test.gaps.empty(), "no gaps" );
      check( !maybe || test.loop, "callbacks of this length need the loop" );
      check( test.excused <= length + 1, "one gap for each long callback" );
      check( test.late <= 1, "the system was late more than once" );
      check( test.stall || test.lost <= 1, "all input arrives" );
      check( given / test.rate > 0.8 * length - 0.5, "enough callbacks" );
      if ( test.loop ) check( test.silences <= test.excused + test.late + (int) test.gaps.size(), "the sound has no other gaps" );
      if ( test.loop ) check( test.longest < ( 0.15 + 1e-3 * test.stall ) * test.rate, "a gap is short" );
    }
    if ( test.load < 90 && test.loop && api == RtAudio::WINDOWS_WASAPI ) {
      // The silence is heard some time after it was made, and not at all if
      // the input was lost at that moment. Before half a second, the silence
      // before the sound is heard. The last one is perhaps not heard any more.
      std::vector<double> seen = test.silentAt, told;
      seen.insert( seen.end(), test.lostAt.begin(), test.lostAt.end() );
      for ( double time : test.underflowAt ) if ( time > 0.5 && time < test.callbacks * (double) frames / test.rate - 0.5 ) told.push_back( time );
      const int alone = without( told, seen, 0.5, 0.5 ), untold = without( test.silentAt, test.underflowAt, 0.5, 0.1 );
      std::cout << "  " << test.silentAt.size() << " times silence, " << untold << " without a status; " << test.underflowAt.size() << " underflows told, " << alone << " without silence";
      check( untold == 0, "a status for each gap of the output" );
      check( alone == 0, "no status without a gap of the output" );
      if ( test.stamps ) {
        const double range = 2.5 * frames / test.rate + 1e-3 * test.stall;
        const int lone = without( test.overflowAt, test.lostAt, range, range ), quiet = without( test.lostAt, test.overflowAt, range, range );
        std::cout << "; input lost " << test.lostAt.size() << " times, " << quiet << " without a status; " << test.overflowAt.size() << " overflows told, " << lone << " without a loss";
        check( quiet == 0, "a status for each loss of input" );
        check( lone == 0 && test.overflowAt.size() <= test.lostAt.size(), "no status without a loss of input" );
      }
      std::cout << std::endl;
    }
    if ( test.load < 90 && test.stamps ) {
      check( maybe ? test.times > 0 : test.times * 2 > test.callbacks, "enough times" );
      check( test.first >= 0 && ( maybe || test.absent < 0.3 + 1e-3 * test.stall ), "the output begins soon, also after a gap" );
      check( test.spread <= 3, "the way from the input to the output stays the same" );
      // The device can have parts that the system does not report. The time of
      // the plug-ins of ALSA can be a period older than the place that it is for.
      const double device = argc > 8 ? atof( argv[8] ) : 10, sooner = api == RtAudio::LINUX_ALSA ? std::max( 3., device ) : 3;
      check( latency > 0 && test.more > -sooner && test.more < device, "the latency fits the times" );
      // One more if the output was only just in time.
      const double buffer = 1e3 * frames / test.rate;
      if ( api == RtAudio::LINUX_ALSA && !test.stall ) check( latency > 1.9 * buffer && latency < 3.6 * buffer + 2, "ALSA has two buffers, or three" );
    }
    if ( !ok ) failures++;
  }
  std::cout << gaps << " gaps, and " << late << " after the system was late, in " << streams * length / 3600 << " hours; " << failures << " of " << streams << " streams failed" << std::endl;
  // One can happen on a busy computer, but not in many streams.
  if ( late > std::max( 1, streams / 100 ) ) {
    std::cout << "FAILED: the system was late too often to tell" << std::endl;
    failures++;
  }
  return failures ? 1 : 0;
}
