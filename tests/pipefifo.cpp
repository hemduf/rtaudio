/******************************************/
/*
  pipefifo.cpp

  Tests the buffer between the input and the output of
  a duplex stream of PipeWire, without a server. The
  test calls both sides in the order in which a server
  can do it, with the times of its cycles, so the load
  of the computer has no influence. The input numbers
  its frames. Silence may only come when too few
  frames wait, and frames may only be left out when at
  least as many were too much in each of the last eight
  cycles. The latency must be back after that.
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
#include <type_traits>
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
  unsigned int asked, latest, largest; // cycle: the last one, and the longest since the last change
  unsigned int came; // cycle of the last input that the buffer got
  long usual;        // the frames that must wait for the next cycle, in frames of the graph
  long due;          // inputs of the cycles until now that have not come yet, because they are late
  size_t blocks;     // of the output
  std::vector<std::pair<size_t, long>> added; // the frames that the output did not take, and after how many blocks
  std::vector<double> surplus; // frames that were too much at the end of each cycle, with those that are due
  std::vector<long> silences; // the silence until the end of each cycle
  long before;       // the silence before this part of it
  size_t since;      // cycles when the sound began again, the cycle changed or the last fault was
  bool dropped;      // the buffer was full, and all of it is old
  int cuts;          // how often frames were left out
  long cut;          // and how many
  bool noTime;       // the server gives none
  double loose;      // frames by which the times may be wrong
  double off;        // its times are not exact, but the same for both directions
  struct Input { long first, last; double time, given; };
  std::vector<Input> inputs;               // the time of each input, and the one that the buffer got
  std::vector<std::pair<long, long>> lost; // the first and the last frame of each part of the input that is lost
  std::vector<float> samples;
  long shown;        // failures

  Test( const std::string &text, unsigned int size, bool noninterleaved, unsigned int rate = 48000 )
    : name( text ), planar( noninterleaved ), ratio( rate / 48000. ), graph( 48000 ), counted{ 0, 0 }, number( 0 ), heard( 0 ), silence( 0 ), breaks( 0 ),
      quiet( true ), asked( size ), latest( size ), largest( size ), came( size ), usual( size ), due( 0 ), blocks( 0 ), before( 0 ), since( 0 ), dropped( false ), cuts( 0 ), cut( 0 ), noTime( false ), loose( 0 ), off( 0 ), shown( 0 )
  {
    fifo.setup( 8 * 8192, RTAUDIO_FLOAT32, sizeof( float ), 2, planar, rate, size );
    fifo.fade = 0; // the numbers of the frames must stay as they are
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
    // What has no room is lost.
    const size_t before = fifo.written;
    fifo.push( buffer, frames, time( graph + later ), 0 );
    if ( frames && fifo.written == before ) {
      inputs.pop_back();
      lost.push_back( { number - frames + 1, number } );
      dropped = true;
    }
    else came = cycle;
    due--;
    if ( later > 0 ) since = surplus.size();
  }

  void loseInput( unsigned int cycle )
  {
    const long begin = number + 1;
    number += count( 0, cycle );
    due--;
    since = surplus.size();
    if ( !lost.empty() && lost.back().second == begin - 1 ) lost.back().second = number;
    else lost.push_back( { begin, number } );
  }
  void missOutput( unsigned int cycle )
  {
    added.push_back( { blocks, count( 1, cycle ) } );
    since = surplus.size();
  }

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
    if ( mark.time == 0 && inputs.size() - i > 199 ) return; // only the last ones are known
    check( std::fabs( time - ( late ? inputs[i].given : inputs[i].time ) - after ) < 2 + 3 * std::fabs( off ) + loose, "the time of the frames" );
  }

  // "later" is as for the input.
  void output( unsigned int cycle, double later = 0 )
  {
    const long frames = count( 1, cycle );
    const long ready = waiting();
    usual = std::max<long>( usual, std::max( cycle, came ) );
    if ( cycle != latest ) since = surplus.size(); // it counts from the start again
    latest = cycle;
    if ( surplus.size() > since + 18 ) largest = cycle;
    largest = std::max( largest, cycle );
    const Fifo::Mark mark = fifo.pull( frames, time( graph + later ) );
    const float *block = reinterpret_cast<const float *>( fifo.block.data() );
    bool timed = noTime;
    for ( long i=0; i<frames; i++ ) {
      const long value = (long) block[planar ? i : 2 * i], other = (long) block[planar ? frames + i : 2 * i + 1];
      check( other == -value, "the channels belong together" );
      if ( value == 0 ) {
        if ( heard == 0 ) continue;
        if ( !quiet ) {
          before = silence;
          breaks++;
          check( ready < frames, "silence although enough frames wait" );
          usual = std::max<long>( asked, std::max( cycle, came ) ); // the reserve is new
        }
        quiet = true;
        silence++;
        continue;
      }
      if ( !timed ) checkTime( mark, value, i );
      timed = true;
      // The silence that was still to come has waited before the sound.
      if ( quiet ) for ( size_t k=surplus.size(); k>0 && silences[k-1] > before; k-- ) surplus[k-1] += silence - silences[k-1];
      if ( heard && value != heard + 1 ) {
        check( value > heard, "a frame comes twice" );
        if ( !quiet ) breaks++;
        if ( !wasLost( heard + 1, value - 1 ) && !dropped ) checkCut( value - 1 - heard - lostBetween( heard, value ), cycle );
      }
      quiet = dropped = false;
      heard = value;
    }
    if ( quiet ) { // an input that is late then comes in addition
      since = surplus.size();
      added.push_back( { blocks, 2 * frames } );
    }
    if ( later > 0 ) since = surplus.size();
    blocks++;
  }

  long lostBetween( long first, long end ) const
  {
    long frames = 0;
    for ( const std::pair<long, long> &part : lost ) if ( part.first > first && part.second < end ) frames += part.second - part.first + 1;
    return frames;
  }

  // The buffer sees eight blocks. A late block is also in the cycle before it.
  void checkCut( long frames, unsigned int cycle )
  {
    cuts++;
    cut += frames;
    check( frames >= (long) ( cycle * ratio ) - 8, "less than one cycle is left out" );
    check( surplus.size() >= 7, "frames are left out at the start" );
    for ( size_t i=1; i<=7 && i<=surplus.size(); i++ )
      check( surplus[surplus.size()-i] >= frames - 10 - loose, "frames are left out that were not too much for eight cycles" );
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
    due++;
    surplus.push_back( waiting() + due * cycle * ratio - usual * ratio );
    silences.push_back( silence );
    // What was added is out again after two times eight blocks, and less than one
    // cycle can stay, or one while the inputs are late.
    long more = 0;
    for ( size_t i=added.size(); i>0 && added[i-1].first + 17 > blocks; i-- ) more += added[i-1].second;
    if ( !noTime && !dropped ) check( fifo.latency < ( usual + ( surplus.size() > since + 18 ? 1 : 2 ) * largest ) * ratio + more + 10, "the latency is not back" );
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
    test.check( test.breaks <= 2 && test.cuts <= 1, "one interruption, and one when the latency goes back" );
    test.check( test.near( latency ), "the latency" );
  }
  {
    Test test( "missed output" + how, asked, planar );
    test.run( 20, cycle, first );
    test.input( cycle );
    test.missOutput( cycle );
    test.next( cycle );
    test.run( 7, cycle, first );
    test.check( test.cuts == 0, "eight cycles prove it" );
    test.run( first ? 3 : 2, cycle, first ); // the output knows one cycle later that the input came
    test.check( test.near( latency ), "the latency is back after them" );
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
    test.run( 10, cycle, first );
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
  const char *orders[] = {
    "o|Io|Ioi|", "o|Io|Io|Ioi|", "o|Ioi|", "i|Oio|", "i|iOo|", "|IiOo|", "|OoIi|", "|IOio|", "i|Oi|Ooi|", "i|Oi|iOo|",
    "x|Ioi|", "x|Iio|", "x|oIi|", "x|Io|Iio|", "ix|", "ix|ix|", "ix|io|ix|"
  };
  for ( const char *order : orders ) {
    Test test( std::string( "calls " ) + order + how, asked, planar );
    test.run( 20, cycle, first );
    const bool late = std::string( order ).find( 'x' ) == std::string::npos;
    for ( int time=0; time<2; time++ ) { // none, and then again
      test.breaks = test.cuts = test.silence = 0;
      test.calls( order, cycle );
      test.run( 20, cycle, first );
      // Silence is only needed when no more than one cycle is in reserve. If an
      // input was only late then, it is too much afterwards.
      test.check( !late || latency == cycle || test.breaks == 0, "late calls change nothing" );
      test.check( test.breaks <= 2, "the interruptions" );
      test.check( test.near( latency ) || test.silence, "the latency is back" );
    }
    // A stream can run for days.
    for ( int i=0; i<200; i++ ) {
      test.calls( order, cycle );
      test.run( i % 5, cycle, first );
    }
    test.run( 20, cycle, first );
    test.check( test.near( latency ) || test.silence, "the latency is back after all" );
  }
  {
    // One cycle too much waits, and that is no reason for a gap when the cycles
    // get shorter: it is counted in frames, and from the start again.
    Test test( "too much waits" + how, asked, planar );
    test.run( 20, cycle, first );
    test.calls( "ix|", cycle );
    test.run( 6, cycle, first );
    test.breaks = 0;
    test.run( 7, cycle / 2, first );
    test.check( test.breaks == 0, "no interruption before eight cycles" );
    test.run( 20, cycle / 2, first );
    test.check( test.cuts == 1 && test.near( latency ), "the latency is back" );
  }
  {
    // The input goes on until the buffer has no more room.
    Test test( "output stands still" + how, asked, planar );
    test.run( 20, cycle, first );
    for ( unsigned int frames=0; frames<9*8192; frames+=cycle ) {
      test.input( cycle );
      test.missOutput( cycle );
      test.next( cycle );
    }
    test.quiet = true; // it is interrupted anyway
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
    test.check( test.breaks == 1 && test.silence == 0, "one interruption" );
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
    test.check( test.breaks <= 2, "one interruption, and one when the latency goes back" );
    test.check( test.fifo.latency <= latency + 2 * cycle, "the latency" );
  }
}

// Every order of some cycles in which each call is on time, late or missing,
// written as above. "late" says which calls of the cycle before are still to come.
static void testOrders( const std::string &calls, int cycles, bool lateIn, bool lateOut, unsigned int asked, unsigned int cycle, long &count )
{
  if ( cycles == 0 && !lateIn && !lateOut ) {
    for ( int first=0; first<2; first++ ) {
      Test test( "calls " + calls + " (asked for " + std::to_string( asked ) + ", cycles of " + std::to_string( cycle ) + ( first ? ", output first)" : ", input first)" ), asked, false );
      test.run( 4, cycle, first != 0 );
      test.calls( calls.c_str(), cycle );
      const bool lost = calls.find( 'l' ) != std::string::npos, missed = calls.find( 'x' ) != std::string::npos;
      test.run( 20, cycle, first != 0 );
      if ( !lost && !missed && test.silence == 0 ) test.check( test.breaks == 0 && test.near( test.usual ), "late calls change nothing" );
      count++;
      test.check( test.fifo.latency <= test.usual, "the latency is back" );
      test.check( lost || test.silence || test.near( test.usual ), "the latency" );
    }
    return;
  }
  // The late calls of the last cycle still come.
  for ( int in=0; in<( cycles ? 3 : 1 ); in++ )
    for ( int out=0; out<( cycles ? 3 : 1 ); out++ ) {
      const std::string ins = std::string( lateIn ? "I" : "" ) + ( in == 0 ? "i" : in == 2 ? "l" : "" ), outs = std::string( lateOut ? "O" : "" ) + ( out == 0 ? "o" : out == 2 ? "x" : "" );
      const size_t size = ins.size() + outs.size();
      for ( unsigned int places=0; places<1u<<size; places++ ) { // of the inputs
        std::string part;
        size_t a = 0, b = 0;
        for ( size_t i=0; i<size && a <= ins.size() && b <= outs.size(); i++ ) part += places >> i & 1 ? ins[a++] : outs[b++];
        if ( a != ins.size() || b != outs.size() ) continue;
        testOrders( calls + part + "|", cycles ? cycles - 1 : 0, in == 1, out == 1, asked, cycle, count );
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
      test.since = test.surplus.size();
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
  test.check( test.breaks <= 2 * reasons, "not more interruptions than reasons" );
  test.run( 8192 / cycle + 20, cycle, true ); // all that was lost is over
  const int breaks = test.breaks;
  test.run( 100, cycle, true );
  test.run( 100, cycle, false );
  test.check( test.breaks == breaks, "no interruption without a reason" );
  test.check( test.fifo.latency < ( test.usual + cycle ) * test.ratio + 8, "the latency does not grow" );
}

// Orders in which an earlier rule left frames out that were needed: the times of
// one late call do not prove that too much waits.
static void testProof( void )
{
  {
    Test test( "a late output after late inputs", 256, false );
    test.run( 20, 256, false );
    test.calls( "o|oI|Io|Io|Io|Ioi|", 256 );
    test.run( 50, 256, false );
    test.check( test.cuts == 1 && test.near( 256 ), "only the input that came after the silence for it" );
    test.calls( "i|Oio|", 256 );
    test.run( 20, 256, false );
    test.check( test.cuts == 1 && test.near( 256 ), "nothing else is left out" );
  }
  {
    Test test( "a late output after shorter cycles", 128, false );
    test.run( 8, 128, false );
    test.calls( "ix|", 256 );
    test.run( 50, 256, false );
    test.check( test.cuts == 0 && test.near( 384 ), "less than one cycle too much stays" );
    test.run( 50, 128, false );
    test.check( test.cuts == 1 && test.near( 256 ), "until it is one, because they are shorter" );
    test.calls( "i|Oio|", 128 );
    test.run( 20, 128, false );
    test.check( test.cuts == 1 && test.near( 256 ), "nothing else is left out" );
  }
  {
    Test test( "an output that is held up", 256, false );
    test.run( 20, 256, false );
    test.calls( "i|ioo|", 256 );
    test.run( 20, 256, false );
    test.check( test.cuts == 0 && test.near( 256 ), "nothing is left out" );
  }
  {
    // Longer cycles need no silence when the input comes first, and what waits
    // for them stays afterwards. A pause of the server proves nothing.
    Test test( "a pause after longer cycles", 256, false );
    test.run( 20, 256, false );
    test.input( 1024 );
    test.output( 256 );
    test.next( 1024 );
    test.counted[1] += 768 * test.ratio; // so many frames of this cycle are not asked for
    test.run( 20, 1024, false );
    test.run( 20, 256, false );
    test.graph += 200;
    test.run( 30, 256, false );
    test.check( test.cuts == 0 && test.silence == 0, "nothing is left out" );
  }
  {
    Test test( "a late output after a missed one", 128, false );
    test.run( 20, 128, false );
    test.calls( "io|io|ix|i|iOo|io|io|io|oi|", 128 );
    test.run( 20, 128, true );
    test.check( test.cuts <= 1 && test.cut <= 128 && test.silence == 0, "one cycle is left out, and no silence follows" );
  }
  {
    Test test( "a late output long after a gap", 128, false );
    test.run( 20, 128, true );
    test.calls( "oi|oi|o|oI|Io|Io|Ioi|", 128 );
    test.run( 50, 128, true );
    const long cut = test.cut, silence = test.silence;
    test.calls( "i|Oio|oi|", 128 );
    test.run( 20, 128, true );
    test.check( test.cut == cut && test.silence == silence, "nothing is left out, and no silence follows" );
  }
  {
    // One of the cycles had nothing too much, because its input never came.
    Test test( "an input is lost between two missed outputs", 256, false );
    test.run( 20, 256, false );
    test.calls( "ix|io|lo|ix|", 256 );
    test.run( 7, 256, false );
    test.check( test.cuts == 0, "eight cycles prove it" );
    test.run( 3, 256, false );
    test.check( test.cuts == 1 && test.near( 256 ), "the latency is back" );
  }
}

// Both directions have cycles of their own, so the number of frames that wait
// goes up and down all the time. What is too much is what waits at the least.
static void testCycles( unsigned int in, unsigned int out, bool first )
{
  const std::string name = "input in cycles of " + std::to_string( in ) + ", output in cycles of " + std::to_string( out ) + ( first ? ", output first: " : ", input first: " );
  const unsigned int longer = std::max( in, out ), shorter = std::min( in, out );
  for ( unsigned int missed=0; missed<=3*longer; missed+=std::max( longer / 4, out ) ) {
    Fifo fifo;
    fifo.setup( 8 * 8192, RTAUDIO_FLOAT32, sizeof( float ), 1, false, 48000, 256 );
    fifo.fade = 0;
    std::vector<float> samples( in );
    long number = 0, heard = 0, cuts = 0, silence = 0, skip = 0, least = 0, settled = 0;
    double latency = 0;
    for ( long at=0; at<400L*longer; at+=shorter ) {
      if ( at == 100L * longer ) { settled = least; skip = missed; silence = 0; }
      if ( at % longer == 0 && ( at < 90L * longer || at > 100L * longer ) ) least = 1L << 30;
      for ( int side=0; side<2; side++ ) {
        const bool output = first == ( side == 0 );
        if ( at % ( output ? out : in ) ) continue;
        pw_time time = {};
        time.now = (long long) ( ( 48000 + at ) * 1e9 / 48000 );
        time.rate.num = 1;
        time.rate.denom = 48000;
        if ( !output ) {
          for ( float &value : samples ) value = (float) ++number;
          spa_chunk chunk = {};
          spa_data data = {};
          data.data = samples.data();
          data.chunk = &chunk;
          spa_buffer buffer = {};
          buffer.n_datas = 1;
          buffer.datas = &data;
          fifo.push( buffer, in, time, 0 );
          continue;
        }
        if ( skip > 0 ) { skip -= out; continue; }
        fifo.pull( out, time );
        for ( unsigned int i=0; i<out; i++ ) {
          const long value = (long) reinterpret_cast<const float *>( fifo.block.data() )[i];
          if ( value == 0 ) { silence++; continue; }
          if ( heard && value != heard + 1 ) {
            cuts++;
            if ( value <= heard || value - heard - 1 > missed || value - heard - 1 < longer ) { failures++; std::cout << "FAILED: " << name << value - heard - 1 << " frames are left out, " << missed << " were too much" << std::endl; }
          }
          heard = value;
        }
        latency = number - heard;
      }
      if ( number > heard ) least = std::min( least, number - heard );
    }
    // What was missed can stay if it is less than one of the longer cycles, and what is not known for sure.
    if ( silence || cuts > ( missed >= longer ) || latency > settled + 2 * longer + out ) {
      failures++;
      std::cout << "FAILED: " << name << missed << " frames missed, " << cuts << " times left out, " << silence << " frames of silence, " << latency << " wait, " << settled << " before" << std::endl;
    }
  }
}

static long allocations = 0;
void *operator new( std::size_t size ) { allocations++; void *place = std::malloc( size ? size : 1 ); if ( !place ) std::abort(); return place; }
void operator delete( void *place ) noexcept { std::free( place ); }
void operator delete( void *place, std::size_t ) noexcept { std::free( place ); }

template <typename Sample> static Sample make( double value ) { return (Sample) ( value * ( std::is_floating_point<Sample>::value ? 1. : std::pow( 2., 8 * sizeof( Sample ) - 1 ) - 1 ) ); }
template <> S24 make<S24>( double value ) { S24 sample; sample = (int) ( value * 8388607 ); return sample; }
template <typename Sample> static double get( Sample sample ) { return (double) sample / ( std::is_floating_point<Sample>::value ? 1. : std::pow( 2., 8 * sizeof( Sample ) - 1 ) - 1 ); }
template <> double get<S24>( S24 sample ) { return sample.asInt() / 8388607.; }

// Where frames are left out, and at both ends of silence, a loud tone goes over
// to the other place without a step that would click, and nothing is allocated.
template <typename Sample> static void testFades( RtAudioFormat format, const char *text, unsigned int cycle, bool planar )
{
  Fifo fifo;
  fifo.setup( 8 * 8192, format, sizeof( Sample ), 2, planar, 48000, cycle );
  const std::string name = std::string( "fades of " ) + text + ", cycles of " + std::to_string( cycle ) + ( planar ? ", planar" : "" );
  std::vector<Sample> samples( 2 * cycle );
  double last[2] = { 0, 0 }, worst = 0, cut = 0;
  long number = 0, silence = 0;
  const long before = allocations;
  for ( int i=0; i<3000; i++ ) {
    pw_time time = {};
    time.now = (long long) ( ( 48000. + (double) i * cycle ) * 1e9 / 48000 );
    time.rate.num = 1;
    time.rate.denom = 48000;
    const int part = i % 50;
    const bool lost = part == 20 || part == 21 || part == 22, missed = part == 40;
    for ( unsigned int k=0; k<cycle; k++, number++ ) {
      const double value = 0.99 * std::sin( number * 2 * 3.14159265358979 * 50 / 48000 );
      samples[planar ? k : 2 * k] = make<Sample>( value );
      samples[planar ? cycle + k : 2 * k + 1] = make<Sample>( -value );
    }
    if ( !lost ) {
      spa_chunk chunk = {};
      spa_data data[2] = {};
      for ( int k=0; k<2; k++ ) { data[k].data = samples.data() + ( planar ? k * cycle : 0 ); data[k].chunk = &chunk; }
      spa_buffer buffer = {};
      buffer.n_datas = planar ? 2 : 1;
      buffer.datas = data;
      fifo.push( buffer, cycle, time, 0 );
    }
    if ( missed ) continue;
    const size_t place = fifo.read;
    fifo.pull( cycle, time );
    if ( fifo.read - place > cycle ) cut++;
    const Sample *block = reinterpret_cast<const Sample *>( fifo.block.data() );
    for ( unsigned int k=0; k<cycle; k++ ) {
      const double left = get<Sample>( block[planar ? k : 2 * k] ), right = get<Sample>( block[planar ? cycle + k : 2 * k + 1] );
      worst = std::max( worst, std::max( std::fabs( left - last[0] ), std::fabs( right - last[1] ) ) );
      if ( left == 0 && last[0] == 0 ) silence++;
      last[0] = left;
      last[1] = right;
    }
  }
  const double tone = 0.99 * 2 * 3.14159265358979 * 50 / 48000, step = 2. / std::min( cycle, 240u ), exact = sizeof( Sample ) == 1 ? 2.1 / 127 : 1e-3;
  if ( worst > tone + step + exact || cut < 50 || silence < 60 || allocations != before ) {
    failures++;
    std::cout << "FAILED: " << name << ": a step of " << worst << ", " << tone + step + exact << " allowed; left out " << cut << " times, " << silence << " frames of silence, " << allocations - before << " allocations" << std::endl;
  }
}

static void testAllFades( void )
{
  const unsigned int cycles[] = { 64, 256, 1024 };
  for ( unsigned int cycle : cycles )
    for ( int planar=0; planar<2; planar++ ) {
      testFades<signed char>( RTAUDIO_SINT8, "8 bits", cycle, planar != 0 );
      testFades<Int16>( RTAUDIO_SINT16, "16 bits", cycle, planar != 0 );
      testFades<S24>( RTAUDIO_SINT24, "24 bits", cycle, planar != 0 );
      testFades<Int32>( RTAUDIO_SINT32, "32 bits", cycle, planar != 0 );
      testFades<float>( RTAUDIO_FLOAT32, "float", cycle, planar != 0 );
      testFades<double>( RTAUDIO_FLOAT64, "double", cycle, planar != 0 );
    }
}

// The buffer has room for eight of the longest cycles. What waits does not grow
// while the eight cycles are counted, so up to six too much are left out in the
// usual way. With more, there is no room for an input: then all that waits is
// old, and the sound begins again.
static void testRoom( void )
{
  for ( int missed=1; missed<=12; missed++ ) {
    Test test( "outputs of 8192 frames missed: " + std::to_string( missed ), 256, false );
    test.run( 20, 8192, false );
    for ( int i=0; i<missed; i++ ) test.calls( "ix|", 8192 );
    const bool full = missed > 6;
    if ( full ) test.quiet = true;
    test.run( 12, 8192, false );
    test.check( full != test.lost.empty(), "the room" );
    test.check( test.cuts == ( full ? 0 : 1 ) && test.near( 8192 ), "the latency is back" );
  }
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
  testProof();
  testRoom();
  testAllFades();
  const unsigned int pairs[][2] = { { 512, 256 }, { 256, 512 }, { 8192, 64 }, { 64, 8192 }, { 1024, 128 }, { 128, 1024 }, { 256, 256 } };
  for ( const unsigned int *pair : pairs ) for ( int first=0; first<2; first++ ) testCycles( pair[0], pair[1], first != 0 );
  const int cycles = argc > 2 ? atoi( argv[2] ) : 3;
  long orders = 0;
  testOrders( "", cycles, false, false, 256, 128, orders );
  testOrders( "", cycles, false, false, 256, 256, orders );
  std::cout << orders << " orders of calls" << std::endl;
  for ( unsigned int seed=1; seed<=seeds; seed++ ) testRandom( seed );
  std::cout << ( failures ? "FAILED" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
