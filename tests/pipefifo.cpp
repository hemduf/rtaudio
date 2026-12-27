/******************************************/
/*
  pipefifo.cpp

  Tests the buffer between the input and the output of
  a duplex stream of PipeWire, without a server. The
  test calls both sides in the order in which a server
  can do it, with the times of its cycles, so the load
  of the computer has no influence. The input numbers
  its frames. The sound may only be interrupted when
  too few frames wait, when the input of a cycle is
  lost, or when the output has missed a cycle, and
  the latency must be again what it was afterwards.
*/
/******************************************/

#ifndef PIPEFIFO_ALONE
#include "../RtAudio.cpp"
#endif

#include <cstdlib>
#include <iostream>
#include <random>
#include <string>
#include <utility>
#include <vector>

static int failures = 0;

typedef RtApiPipe::Fifo Fifo;

struct Test {
  std::string name;
  Fifo fifo;
  bool planar;
  double ratio;      // frames of the stream for each frame of the graph
  double graph;      // frames of the graph since the start, at the begin of this cycle
  double counted[2]; // the same of the stream, for both directions
  long number;       // of the last frame of the input
  long got;          // of the last frame that was put in and is not lost
  long heard;        // of the last frame that came out
  long waits;        // frames that were put in and did not come out
  long silence;      // frames of silence since the start of the sound
  int breaks;        // interruptions of the sound
  bool quiet, missed;
  std::vector<std::pair<long, long>> lost; // the first and the last frame of each part of the input that is lost
  std::vector<float> samples;
  long shown;        // failures

  Test( const std::string &text, unsigned int asked, bool noninterleaved, unsigned int rate = 48000 )
    : name( text ), planar( noninterleaved ), ratio( rate / 48000. ), graph( 48000 ), counted{ 0, 0 }, number( 0 ), got( 0 ), heard( 0 ), waits( 0 ), silence( 0 ), breaks( 0 ),
      quiet( true ), missed( false ), shown( 0 )
  {
    fifo.setup( 8 * 8192, sizeof( float ), 2, planar, rate, asked );
  }

  void check( bool ok, const char *text )
  {
    if ( ok ) return;
    failures++;
    if ( shown++ < 3 ) std::cout << "FAILED: " << name << ": " << text << " (at frame " << heard << ", " << waits << " wait, latency " << fifo.latency << ")" << std::endl;
  }

  pw_time time( double at ) const
  {
    pw_time result = {};
    result.now = (long long) ( at * 1e9 / 48000 );
    result.rate.num = 1;
    result.rate.denom = 48000;
    return result;
  }

  long count( int side, unsigned int cycle )
  {
    const long before = (long) counted[side];
    counted[side] += cycle * ratio;
    return (long) counted[side] - before;
  }

  // "cycles" is more than zero if the call comes so late that it gets the time of a later cycle.
  void input( unsigned int cycle, double later = 0 )
  {
    const long frames = count( 0, cycle );
    samples.resize( 2 * frames );
    for ( long i=0; i<frames; i++ ) {
      number++;
      samples[planar ? i : 2 * i] = (float) number;
      samples[planar ? frames + i : 2 * i + 1] = (float) -number;
    }
    spa_chunk chunk = {};
    spa_data data[2] = {};
    for ( int i=0; i<2; i++ ) {
      data[i].data = samples.data() + ( planar ? i * frames : 0 );
      data[i].chunk = &chunk;
    }
    spa_buffer buffer = {};
    buffer.n_datas = planar ? 2 : 1;
    buffer.datas = data;
    fifo.push( buffer, frames, time( graph + later ), 0 );
    waits += frames;
    got = number;
  }

  void loseInput( unsigned int cycle )
  {
    const long begin = number + 1;
    number += count( 0, cycle );
    if ( !lost.empty() && lost.back().second == begin - 1 ) lost.back().second = number;
    else lost.push_back( { begin, number } );
  }
  void missOutput( unsigned int cycle ) { count( 1, cycle ); missed = true; }

  bool wasLost( long first, long end ) const
  {
    for ( const std::pair<long, long> &part : lost ) if ( first == part.first && end == part.second ) return true;
    return false;
  }

  // At the place of the lost input, or up to one block later if that was played already.
  bool nearLost( long frames ) const
  {
    for ( const std::pair<long, long> &part : lost ) if ( heard >= part.first - 1 && heard <= part.second + frames ) return true;
    return false;
  }

  void output( unsigned int cycle )
  {
    const long frames = count( 1, cycle ), before = waits;
    fifo.pull( frames, time( graph ) );
    const float *block = reinterpret_cast<const float *>( fifo.block.data() );
    const long last = heard;
    for ( long i=0; i<frames; i++ ) {
      const long value = (long) block[planar ? i : 2 * i], other = (long) block[planar ? frames + i : 2 * i + 1];
      check( other == -value, "the channels belong together" );
      if ( value == 0 ) {
        if ( heard == 0 ) continue;
        if ( !quiet ) {
          breaks++;
          check( before < frames || nearLost( frames ), "silence although enough frames wait" );
        }
        quiet = true;
        silence++;
        continue;
      }
      if ( heard && value != heard + 1 ) {
        check( value > heard, "a frame comes twice" );
        if ( !quiet ) {
          breaks++;
          check( wasLost( heard + 1, value - 1 ) || ( missed && i == 0 ), "frames are left out" );
        }
      }
      quiet = false;
      heard = value;
      waits--;
    }
    if ( heard != last ) waits = std::min( waits, got - heard );
    missed = false;
  }

  void next( unsigned int cycle ) { graph += cycle; }

  // One cycle. The order is that of the calls.
  void run( unsigned int cycle, bool outputFirst )
  {
    if ( outputFirst ) output( cycle );
    input( cycle );
    if ( !outputFirst ) output( cycle );
    next( cycle );
  }
  void run( int cycles, unsigned int cycle, bool outputFirst ) { for ( int i=0; i<cycles; i++ ) run( cycle, outputFirst ); }

  bool near( double latency ) const { return std::fabs( fifo.latency - latency ) <= ( ratio == 1 ? 0 : 12 ); }
};

static void testAll( unsigned int asked, unsigned int cycle, bool first, bool planar )
{
  const std::string how = " (asked for " + std::to_string( asked ) + ", cycles of " + std::to_string( cycle ) + ( first ? ", output first)" : ", input first)" );
  const double latency = std::max( asked, cycle );
  {
    Test test( "regular" + how, asked, planar );
    test.run( 50, cycle, first );
    test.run( 50, cycle, !first ); // the order can change at any moment
    test.run( 50, cycle, first );
    test.check( test.breaks == 0, "no interruption" );
    test.check( test.near( latency ), "the latency" );
  }
  {
    // The input is late and already gets the time of the next cycle.
    Test test( "late input" + how, asked, planar );
    test.run( 20, cycle, first );
    test.output( cycle );
    test.next( cycle );
    test.input( cycle );
    test.output( cycle );
    test.check( test.near( latency ), "the latency stays" );
    test.input( cycle );
    test.next( cycle );
    test.run( 20, cycle, first );
    test.check( test.breaks == 0, "no interruption" );
    test.check( test.near( latency ), "the latency" );
  }
  {
    Test test( "late input, twice" + how, asked, planar );
    test.run( 20, cycle, first );
    for ( int i=0; i<2; i++ ) {
      test.output( cycle );
      test.next( cycle );
      test.input( cycle );
      test.output( cycle );
      test.input( cycle );
      test.next( cycle );
      test.run( 1, cycle, false );
    }
    test.run( 20, cycle, first );
    test.check( test.breaks == 0, "no interruption" );
    test.check( test.near( latency ), "the latency" );
  }
  {
    Test test( "lost input" + how, asked, planar );
    test.run( 20, cycle, first );
    test.loseInput( cycle );
    test.output( cycle );
    test.next( cycle );
    test.run( 20, cycle, first );
    test.check( test.breaks >= 1 && test.breaks <= ( latency > cycle ? 1 : 2 ), "one interruption" );
    test.check( test.silence == cycle, "as much silence as was lost" );
    test.check( test.near( latency ), "the latency" );
    test.run( 20, cycle, true ); // the reserve is there
    test.check( test.breaks <= 2, "the reserve is back" );
  }
  {
    // The input is so late that the reserve is not enough. The server does not
    // call it again for the cycles that are over.
    Test test( "input much too late" + how, asked, planar );
    test.run( 20, cycle, first );
    const int cycles = (int) ( latency / cycle ) + 2;
    for ( int i=0; i<cycles; i++ ) {
      if ( i > 0 ) test.loseInput( cycle );
      test.output( cycle );
      test.next( cycle );
    }
    test.input( cycle );
    test.run( 20, cycle, first );
    test.check( test.breaks == 1, "one interruption" );
    test.check( test.near( latency ), "the latency" );
  }
  {
    Test test( "missed output" + how, asked, planar );
    test.run( 20, cycle, first );
    test.input( cycle );
    test.missOutput( cycle );
    test.next( cycle );
    test.run( 1, cycle, first );
    test.check( test.near( latency ), "the latency is back at once" );
    test.run( 20, cycle, first );
    test.check( test.breaks == 1, "one interruption" );
    test.check( test.silence == 0, "no silence" );
    test.check( test.near( latency ), "the latency" );
  }
  {
    Test test( "missed cycle" + how, asked, planar );
    test.run( 20, cycle, first );
    test.loseInput( cycle );
    test.missOutput( cycle );
    test.next( cycle );
    test.run( 20, cycle, first );
    test.check( test.breaks == 1 && test.silence == 0, "one interruption without silence" );
    test.check( test.near( latency ), "the latency" );
  }
  for ( unsigned int other=32; other<=4096; other*=2 ) {
    if ( other == cycle ) continue;
    Test test( "cycles of " + std::to_string( other ) + how, asked, planar );
    test.run( 20, cycle, first );
    test.run( 20, other, first );
    test.check( test.breaks <= ( first && other > latency ), "no interruption without a reason" );
    const int breaks = test.breaks;
    test.run( 20, other, true ); // now the reserve is needed
    test.check( test.breaks <= ( other > latency ), "one interruption" );
    test.run( 20, other, false );
    test.run( 20, cycle, first );
    test.check( test.breaks <= breaks + ( other > latency && !first ), "none when it goes back" );
    test.check( test.near( std::max<double>( latency, other ) ), "the latency" );
  }
  if ( cycle > 32 ) {
    // The output misses the first cycle after they got shorter.
    Test test( "missed output after longer cycles" + how, asked, planar );
    test.run( 20, cycle, first );
    test.input( cycle / 2 );
    test.missOutput( cycle / 2 );
    test.next( cycle / 2 );
    test.run( 20, cycle / 2, first );
    test.check( test.breaks == 1, "one interruption" );
    test.check( test.near( latency ), "the latency" );
  }
  if ( 2 * cycle <= 4096 ) {
    // The output misses the last cycle before they get longer.
    Test test( "missed output before longer cycles" + how, asked, planar );
    test.run( 20, cycle, first );
    test.input( cycle );
    test.missOutput( cycle );
    test.next( cycle );
    test.run( 20, 2 * cycle, first );
    test.check( test.breaks <= 1, "one interruption" );
    test.check( test.fifo.latency <= std::max( latency, 2. * cycle ), "the latency" );
  }
}

// Faults and changes at random moments.
static void testRandom( unsigned int seed )
{
  std::mt19937 random( seed );
  const auto chance = [&]( int percent ) { return (int) ( random() % 100 ) < percent; };
  const unsigned int asked = 64u << random() % 5;
  Test test( "random " + std::to_string( seed ), asked, chance( 50 ), chance( 30 ) ? 44100 : 48000 );
  unsigned int cycle = asked, longest = asked;
  bool first = chance( 50 );
  test.run( 5, cycle, first );
  int reasons = 0;
  for ( int i=0; i<400; i++ ) {
    if ( chance( 20 ) ) first = !first;
    if ( chance( 2 ) ) {
      cycle = 32u << random() % 7;
      longest = std::max( longest, cycle );
      if ( cycle * test.ratio > test.fifo.latency ) reasons++; // the reserve is not enough for these
    }
    if ( !chance( 3 ) ) { test.run( cycle, first ); continue; }
    switch ( random() % 4 ) {
      case 0:
        test.output( cycle );
        test.next( cycle );
        test.input( cycle );
        test.output( cycle );
        test.input( cycle );
        test.next( cycle );
        reasons++; // only if there is nothing in reserve, because the cycles are longer now
        break;
      case 1:
        test.loseInput( cycle );
        test.output( cycle );
        test.next( cycle );
        reasons += 2;
        break;
      case 2:
        test.input( cycle );
        test.missOutput( cycle );
        test.next( cycle );
        reasons++;
        break;
      default:
        test.loseInput( cycle );
        test.missOutput( cycle );
        test.next( cycle );
        reasons++;
    }
    test.run( 6, cycle, first );
  }
  test.check( test.breaks <= reasons, "not more interruptions than reasons" );
  test.run( 8192 / cycle + 10, cycle, true ); // all that was lost is over
  const int breaks = test.breaks;
  test.run( 100, cycle, true );
  test.run( 100, cycle, false );
  test.check( test.breaks == breaks, "no interruption without a reason" );
  test.check( test.fifo.latency <= longest * test.ratio + 24, "the latency does not grow" );
}

int main( int argc, char *argv[] )
{
  const unsigned int seeds = argc > 1 ? (unsigned int) atoi( argv[1] ) : 300;
  for ( int planar=0; planar<2; planar++ )
    for ( int first=0; first<2; first++ ) {
      testAll( 256, 128, first != 0, planar != 0 );
      testAll( 256, 256, first != 0, planar != 0 );
      testAll( 256, 1024, first != 0, planar != 0 );
      testAll( 1024, 64, first != 0, planar != 0 );
    }
  for ( unsigned int seed=1; seed<=seeds; seed++ ) testRandom( seed );
  std::cout << ( failures ? "FAILED" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
