/******************************************/
/*
  pipefifo.cpp

  Tests the buffer between the input and the output of
  a duplex stream of PipeWire, without a server. The
  test calls both sides in the order in which a server
  can do it, with the times of its cycles, so the load
  of the computer has no influence. The input numbers
  its frames. Silence may only come when too few
  frames wait, and frames may only be left out after
  silence or after the output has missed a cycle. The
  latency may never be more than one cycle too large.
*/
/******************************************/

#ifndef PIPEFIFO_ALONE
#include "../RtAudio.cpp"
#endif

#include <algorithm>
#include <cmath>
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
  long heard;        // of the last frame that came out
  long silence;      // frames of silence since the start of the sound
  int breaks;        // interruptions of the sound
  bool quiet;
  int recent;        // for so many blocks, frames can be left out because the output has missed a cycle, or after silence
  unsigned int longest; // cycle since more waits than usual
  long usual;        // the latency that the cycles need, in frames of the graph
  int regular;       // cycles since more waited than usual
  bool noTime;       // the server gives none
  double loose;      // frames by which the times may be wrong
  double off;        // its times are not exact, but the same for both directions
  struct Input { long first, last; double time, given; };
  std::vector<Input> inputs;               // the time of each input, and the one that the buffer got
  std::vector<std::pair<long, long>> lost; // the first and the last frame of each part of the input that is lost
  std::vector<float> samples;
  long shown;        // failures

  Test( const std::string &text, unsigned int asked, bool noninterleaved, unsigned int rate = 48000 )
    : name( text ), planar( noninterleaved ), ratio( rate / 48000. ), graph( 48000 ), counted{ 0, 0 }, number( 0 ), heard( 0 ), silence( 0 ), breaks( 0 ),
      quiet( true ), recent( 0 ), longest( 0 ), usual( asked ), regular( 0 ), noTime( false ), loose( 0 ), off( 0 ), shown( 0 )
  {
    fifo.setup( 8 * 8192, sizeof( float ), 2, planar, rate, asked );
  }

  void check( bool ok, const char *text )
  {
    if ( ok ) return;
    failures++;
    if ( shown++ < 3 ) std::cout << "FAILED: " << name << ": " << text << " (at frame " << heard << ", latency " << fifo.latency << ")" << std::endl;
  }

  pw_time time( double at ) const
  {
    pw_time result = {};
    result.now = noTime ? 0 : (long long) ( ( at + off ) * 1e9 / 48000 );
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
    inputs.push_back( { number + 1, number + frames, graph, graph + later } );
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
    longest = std::max( longest, cycle );
  }

  void loseInput( unsigned int cycle )
  {
    const long begin = number + 1;
    number += count( 0, cycle );
    if ( !lost.empty() && lost.back().second == begin - 1 ) lost.back().second = number;
    else lost.push_back( { begin, number } );
  }
  void missOutput( unsigned int cycle ) { count( 1, cycle ); recent = 6; }

  bool wasLost( long first, long end ) const
  {
    for ( const std::pair<long, long> &part : lost ) if ( first == part.first && end == part.second ) return true;
    return false;
  }

  // The time of the first frame of a block must be that of its input. An input
  // that was late got a later one, which cannot be known before the next one
  // that is on time, or if one is lost before that.
  void checkTime( const Fifo::Mark &mark, long value, long place )
  {
    size_t i = inputs.size() - 1;
    while ( inputs[i].first > value ) i--;
    const double after = ( value - inputs[i].first - place ) / ratio, time = ( mark.time + mark.offset ) * 48e-6;
    size_t next = i;
    while ( next + 1 < inputs.size() && inputs[next].given > inputs[next].time && inputs[next+1].first == inputs[next].last + 1 ) next++;
    const bool late = inputs[next].given > inputs[next].time;
    check( std::fabs( time - ( late ? inputs[i].given : inputs[i].time ) - after ) < 2 + 3 * std::fabs( off ) + loose, "the time of the frames" );
  }

  // "later" is as for the input.
  void output( unsigned int cycle, double later = 0 )
  {
    const long frames = count( 1, cycle );
    const long before = waiting();
    longest = std::max( longest, cycle );
    usual = std::max<long>( usual, cycle );
    const Fifo::Mark mark = fifo.pull( frames, time( graph + later ) );
    const float *block = reinterpret_cast<const float *>( fifo.block.data() );
    bool timed = noTime;
    for ( long i=0; i<frames; i++ ) {
      const long value = (long) block[planar ? i : 2 * i], other = (long) block[planar ? frames + i : 2 * i + 1];
      check( other == -value, "the channels belong together" );
      if ( value == 0 ) {
        if ( heard == 0 ) continue;
        if ( !quiet ) {
          breaks++;
          check( before < frames, "silence although enough frames wait" );
        }
        quiet = true;
        silence++;
        continue;
      }
      if ( !timed ) checkTime( mark, value, i );
      timed = true;
      if ( heard && value != heard + 1 ) {
        check( value > heard, "a frame comes twice" );
        if ( !quiet ) {
          breaks++;
          check( wasLost( heard + 1, value - 1 ) || ( i == 0 && ( recent > 0 || before > ( usual + ( loose > 0 ? 0 : longest ) ) * ratio ) ), "frames are left out" );
        }
      }
      quiet = false;
      heard = value;
    }
    if ( recent > 0 ) recent--;
    if ( quiet ) recent = 5;
    check( fifo.latency <= ( usual + longest ) * ratio + 24, "the latency is more than one cycle too large" );
  }

  long waiting( void ) const
  {
    long frames = 0;
    for ( size_t i=inputs.size(); i>0 && inputs[i-1].last > heard; i-- ) frames += inputs[i-1].last - std::max( heard, inputs[i-1].first - 1 );
    return frames;
  }

  void next( unsigned int cycle )
  {
    graph += cycle;
    regular = waiting() > usual * ratio + 8 ? 0 : regular + 1;
    if ( regular > 3 ) longest = cycle; // not only because an input is late
  }

  // One cycle. The order is that of the calls.
  void run( unsigned int cycle, bool outputFirst )
  {
    if ( outputFirst ) output( cycle );
    input( cycle );
    if ( !outputFirst ) output( cycle );
    next( cycle );
  }
  void run( int cycles, unsigned int cycle, bool outputFirst ) { for ( int i=0; i<cycles; i++ ) run( cycle, outputFirst ); }

  void calls( const char *order, unsigned int cycle )
  {
    const std::string text( order );
    for ( size_t i=0; i<text.size(); i++ ) {
      const bool out = text[i] == 'o' || text[i] == 'O' || text[i] == 'x';
      if ( text[i] == '|' ) next( cycle );
      else if ( text[i] == 'x' ) missOutput( cycle );
      else if ( text[i] == 'l' ) loseInput( cycle );
      // This is the call of the cycle before, with the time of this one.
      else if ( text[i] == 'I' || text[i] == 'O' ) { graph -= cycle; if ( out ) output( cycle, cycle ); else input( cycle, cycle ); graph += cycle; }
      else if ( out ) output( cycle );
      else input( cycle );
    }
  }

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
    Test test( "lost input" + how, asked, planar );
    test.run( 20, cycle, first );
    test.loseInput( cycle );
    test.output( cycle );
    test.next( cycle );
    test.run( 20, cycle, first );
    test.check( test.breaks == 1, "one interruption" );
    test.check( test.near( latency ) || test.near( latency - cycle ), "the latency" );
    test.run( 20, cycle, true );
    test.check( test.breaks <= ( latency > cycle ? 1 : 2 ), "silence only when the reserve is needed" );
    test.run( 20, cycle, false );
    test.check( test.breaks <= ( latency > cycle ? 1 : 2 ), "the reserve is back" );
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
    test.calls( "Iio|", cycle );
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
    test.run( 3, cycle, first );
    test.check( test.near( latency ), "the latency is back at once" );
    test.run( 20, cycle, first );
    test.check( test.breaks == 1, "one interruption" );
    test.check( test.silence == 0, "no silence" );
    test.check( test.near( latency ), "the latency" );
    test.input( cycle );
    test.missOutput( cycle );
    test.next( cycle );
    test.off = -0.3 * cycle; // the time is not exact
    test.loose = cycle;
    test.run( 1, cycle, first );
    test.off = 0;
    test.run( 3, cycle, first );
    test.check( test.near( latency ), "the latency with an inexact time" );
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
  // Late calls, in the orders in which one or two threads can do them. "i" and "o"
  // are the input and the output, "I" and "O" the same when they are late and get
  // the time of the next cycle, "l" a lost input, "x" a missed output, and "|" is
  // the next cycle.
  // "less" is the number when no more than one cycle waits.
  const struct { const char *calls; int breaks, less; } orders[] = {
    { "o|Io|Ioi|", 0, 1 }, { "o|Io|Io|Ioi|", 0, 1 }, { "o|Ioi|", 0, 0 },
    { "i|Oio|", 0, 0 }, { "i|iOo|", 0, 0 }, { "|IiOo|", 0, 0 }, { "|OoIi|", 0, 1 }, { "|IOio|", 0, 0 }, { "i|Oi|Ooi|", 0, 0 }, { "i|Oi|iOo|", 0, 0 },
    { "x|Ioi|", 1, 1 }, { "x|Iio|", 1, 1 }, { "x|oIi|", 1, 1 }, { "x|Io|Iio|", 1, 1 }, { "ix|", 1, 1 }, { "ix|ix|", 1, 1 }, { "ix|io|ix|", 2, 2 }
  };
  for ( const auto &order : orders ) {
    Test test( std::string( "calls " ) + order.calls + how, asked, planar );
    test.run( 20, cycle, first );
    for ( int time=0; time<2; time++ ) { // none, and then again
      if ( time ) test.run( 20, cycle, first );
      test.breaks = 0;
      test.calls( order.calls, cycle );
      test.run( 4, cycle, first );
      test.check( test.breaks <= ( latency > cycle ? order.breaks : order.less ), "the interruptions" );
      test.check( test.near( latency ) || test.silence, "the latency is back" );
    }
    // A stream can run for days.
    for ( int i=0; i<200; i++ ) {
      test.calls( order.calls, cycle );
      test.run( i % 5, cycle, first );
    }
    test.run( 4, cycle, first );
    test.check( test.near( latency ) || test.silence, "the latency is back after all" );
  }
  if ( latency == cycle ) {
    // One cycle too much waits, and that is no reason for a gap when the cycles get shorter.
    Test test( "too much waits" + how, asked, planar );
    test.run( 20, cycle, first );
    test.calls( "o|oI|Io|Io|Io|Ioi|", cycle );
    test.run( 20, cycle, first );
    test.check( test.near( latency + cycle ), "the latency is one cycle too large" );
    test.recent = test.breaks = 0;
    test.run( 100, cycle / 8, first );
    test.check( test.breaks == 0, "no interruption" );
  }
  {
    // The input goes on until the buffer has no more room.
    Test test( "output stands still" + how, asked, planar );
    test.run( 20, cycle, first );
    for ( unsigned int frames=0; frames<9*8192; frames+=cycle ) {
      if ( test.waiting() + cycle > 8 * 8192 ) test.loseInput( cycle );
      else test.input( cycle );
      test.missOutput( cycle );
      test.next( cycle );
    }
    test.quiet = true; // it is interrupted anyway
    test.recent = 6;
    test.run( 20, cycle, first );
    test.check( test.near( latency ), "the latency" );
    test.check( test.waiting() <= latency + cycle, "nothing old waits" );
  }
  {
    Test test( "no times" + how, asked, planar );
    test.noTime = true;
    test.run( 50, cycle, first );
    test.run( 50, cycle, !first );
    test.run( 50, cycle, first );
    test.check( test.breaks == 0, "no interruption" );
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

// Every order of some cycles in which each call is on time, late or missing,
// written as above. "late" says which calls of the cycle before are still to come.
static void testOrders( const std::string &calls, int cycles, bool lateIn, bool lateOut, int lateOuts, unsigned int asked, unsigned int cycle, long &count )
{
  if ( cycles == 0 && !lateIn && !lateOut ) {
    for ( int first=0; first<2; first++ ) {
      Test test( "calls " + calls + " (asked for " + std::to_string( asked ) + ", cycles of " + std::to_string( cycle ) + ( first ? ", output first)" : ", input first)" ), asked, false );
      test.run( 4, cycle, first != 0 );
      test.calls( calls.c_str(), cycle );
      const bool lost = calls.find( 'l' ) != std::string::npos, missed = calls.find( 'x' ) != std::string::npos;
      test.run( 7, cycle, first != 0 );
      if ( !lost && !missed && test.silence == 0 ) test.check( test.breaks == 0 && test.near( test.usual ), "late calls change nothing" );
      count++;
      // One cycle too much can stay when the input is late four times in a row.
      if ( std::count( calls.begin(), calls.end(), '|' ) > 4 ) {
        test.check( test.fifo.latency <= test.usual + cycle, "the latency is at most one cycle too large" );
        continue;
      }
      test.check( test.fifo.latency <= test.usual, "the latency is back" );
      // An output that is late just after a missed one, or after silence, looks
      // like two missed ones. Then less waits, as after a lost input.
      test.check( lost || test.near( test.usual ) || ( ( missed || test.silence ) && test.near( test.usual - (double) cycle ) ), "the latency" );
    }
    return;
  }
  // The late calls of the last cycle still come.
  for ( int in=0; in<( cycles ? 3 : 1 ); in++ )
    for ( int out=0; out<( cycles ? 3 : 1 ); out++ ) {
      // An output that is late three times in a row cannot be told from a missed one.
      if ( out == 1 && lateOuts == 2 ) continue;
      const std::string ins = std::string( lateIn ? "I" : "" ) + ( in == 0 ? "i" : in == 2 ? "l" : "" ), outs = std::string( lateOut ? "O" : "" ) + ( out == 0 ? "o" : out == 2 ? "x" : "" );
      const size_t size = ins.size() + outs.size();
      for ( unsigned int places=0; places<1u<<size; places++ ) { // of the inputs
        std::string part;
        size_t a = 0, b = 0;
        for ( size_t i=0; i<size && a <= ins.size() && b <= outs.size(); i++ ) part += places >> i & 1 ? ins[a++] : outs[b++];
        if ( a != ins.size() || b != outs.size() ) continue;
        testOrders( calls + part + "|", cycles ? cycles - 1 : 0, in == 1, out == 1, out == 1 ? lateOuts + 1 : 0, asked, cycle, count );
      }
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
  const bool inexact = chance( 30 ), pauses = chance( 30 );
  test.run( 5, cycle, first );
  int reasons = 0;
  for ( int i=0; i<400; i++ ) {
    if ( chance( 20 ) ) first = !first;
    if ( chance( 2 ) ) {
      cycle = 32u << random() % 7;
      longest = std::max( longest, cycle );
      if ( cycle * test.ratio > test.fifo.latency ) reasons++; // the reserve is not enough for these
    }
    test.off = inexact ? cycle * ( random() % 41 / 100. - 0.2 ) : 0;
    test.loose = inexact ? longest : 0;
    if ( pauses && chance( 2 ) ) { // the server makes no cycle
      test.graph += random() % 5000;
      test.recent = 6;
    }
    if ( !chance( 3 ) ) { test.run( cycle, first ); continue; }
    switch ( random() % 4 ) {
      case 0: {
        static const char *late[] = { "o|Ioi|", "|IiOo|", "|IOoi|", "|OIio|", "i|Oio|", "i|iOo|", "x|Ioi|", "x|Iio|", "o|Io|Ioi|" };
        test.calls( late[random() % 9], cycle );
        reasons++; // only if there is nothing in reserve, because the cycles are longer now
        break;
      }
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
  test.off = 0;
  test.check( test.breaks <= reasons, "not more interruptions than reasons" );
  test.run( 8192 / cycle + 10, cycle, true ); // all that was lost is over
  const int breaks = test.breaks;
  test.run( 100, cycle, true );
  test.run( 100, cycle, false );
  test.check( test.breaks == breaks, "no interruption without a reason" );
  test.check( test.fifo.latency <= ( longest + cycle ) * test.ratio + 24, "the latency does not grow" );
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
  const int cycles = argc > 2 ? atoi( argv[2] ) : 3;
  long orders = 0;
  testOrders( "", cycles, false, false, 0, 256, 128, orders );
  testOrders( "", cycles, false, false, 0, 256, 256, orders );
  std::cout << orders << " orders of calls" << std::endl;
  for ( unsigned int seed=1; seed<=seeds; seed++ ) testRandom( seed );
  std::cout << ( failures ? "FAILED" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
