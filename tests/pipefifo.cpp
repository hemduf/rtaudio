/******************************************/
/*
  pipefifo.cpp

  Tests the buffer between the input and the output of
  a duplex stream of PipeWire, without a server. The
  test calls both sides in the order in which a server
  can do it, with the times of its cycles, so the load
  of the computer has no influence. The input numbers
  its frames. Silence may only begin when too few
  frames wait, or in the place of input that is lost
  and no longer than that. Frames may only be left out
  when more than two cycles too much wait. These cycles
  are not shorter than the stream has asked for.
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
typedef signed short Int16; // RtAudio has these only in its classes
typedef signed int Int32;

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
  bool filling;      // the silence is in the place of lost input
  long hole;         // and may still have so many frames
  int filled;        // how often silence took such a place
  static long guessed[2]; // how often it only looked like one: after a late input, or as many were late
  int breaks;        // interruptions of the sound
  bool quiet;
  unsigned int asked;
  unsigned int came; // cycle of the last input that the buffer got
  long usual;        // the largest reserve since the last silence or cut, in frames of the graph
  long most[2];      // frames that may wait after the last two outputs: the latency is that of both
  long due;          // inputs of the cycles until now that have not come yet, because they are late
  bool absent;       // the input of this cycle is lost
  bool dropped;      // the buffer was full, and all of it is old
  int cuts;          // how often frames were left out
  bool noTime;       // the server gives none
  double loose;      // frames by which the times may be wrong
  double off;        // its times are not exact, but the same for both directions
  struct Input { long first, last; double time, given; };
  std::vector<Input> inputs;               // the time of each input, and the one that the buffer got
  std::vector<std::pair<long, long>> lost; // the first and the last frame of each part of the input that is lost
  std::vector<float> samples;
  long shown;        // failures

  Test( const std::string &text, unsigned int size, bool noninterleaved, unsigned int rate = 48000 )
    : name( text ), planar( noninterleaved ), ratio( rate / 48000. ), graph( 48000 ), counted{ 0, 0 }, number( 0 ), heard( 0 ), silence( 0 ), filling( false ), hole( 0 ), filled( 0 ), breaks( 0 ),
      quiet( true ), asked( size ), came( size ), usual( size ), most{ size, size }, due( 0 ), absent( false ), dropped( false ), cuts( 0 ), noTime( false ), loose( 0 ), off( 0 ), shown( 0 )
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
  }

  void loseInput( unsigned int cycle )
  {
    const long begin = number + 1;
    absent = true;
    number += count( 0, cycle );
    due--;
    if ( !lost.empty() && lost.back().second == begin - 1 ) lost.back().second = number;
    else lost.push_back( { begin, number } );
  }
  void missOutput( unsigned int cycle ) { count( 1, cycle ); }

  bool wasLost( long first, long end ) const
  {
    for ( const std::pair<long, long> &part : lost ) if ( first == part.first && end == part.second ) return true;
    return false;
  }

  // The number of frames that are lost from this one on.
  long lostAt( long first ) const
  {
    for ( const std::pair<long, long> &part : lost ) if ( first == part.first ) return part.second - part.first + 1;
    return 0;
  }

  // The times cannot say it better in two cases, which need a reserve of more than
  // three cycles. An input is late and the next one is lost: that looks as if the
  // late one were lost and the next one on time. Or so many inputs in a row are
  // late that the reserve ends before one is on time.
  long looksLost( long first )
  {
    size_t i = 0;
    long late = due; // those that should have come before this cycle
    while ( i < inputs.size() && inputs[i].first != first ) i++;
    for ( ; i < inputs.size() && inputs[i].given > inputs[i].time; i++, late++ ) {
      const long next = lostAt( inputs[i].last + 1 );
      if ( next && fifo.latency <= 3. * came * ratio ) return 0;
      if ( next ) { guessed[0]++; return next; }
    }
    if ( i < inputs.size() || late < 4 || late * came * ratio < fifo.latency - exact() ) return 0;
    guessed[1]++;
    return (long) ( came * ratio );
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
    // What will wait when both directions have run in this cycle. Silence that is
    // still to come waits too. While it is silent anyway, the reserve can be new.
    const double left = ready + (double) fifo.silent + due * (double) cycle * ratio;
    // Longer cycles only make it larger if as much waits.
    usual = std::max( usual, std::min( unit( cycle ), (long) std::ceil( left / ratio ) ) );
    if ( quiet && !filling && left < unit( cycle ) * ratio ) usual = unit( cycle );
    if ( ready + (long) fifo.silent < frames ) filling = false; // the silence ends too early
    long ahead = 0; // silence that can still come in the place of lost input
    for ( const std::pair<long, long> &part : lost ) if ( part.first > heard + 1 && part.second < number ) ahead += part.second - part.first + 1;
    const bool whole = ready + ahead >= frames;
    const double surplus = left - usual * ratio;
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
          // Input that is lost here can have silence in its place, but no more than what is lost.
          hole = lostAt( heard + 1 );
          filling = ready >= frames || ( hole && whole );
          if ( filling && !hole ) hole = looksLost( heard + 1 );
          if ( filling ) filled++;
          check( !filling || hole, "silence although enough frames wait" );
          if ( !filling ) usual = unit( cycle ); // the reserve is new
        }
        if ( filling && hole == 0 && lostAt( heard + 1 ) ) hole = looksLost( heard + 1 + lostAt( heard + 1 ) ); // one more, after a late one
        if ( filling ) check( --hole >= ( ratio == 1 ? 0 : -1 ), "more silence than input was lost" );
        quiet = true;
        silence++;
        continue;
      }
      if ( !timed ) checkTime( mark, value, i );
      timed = true;
      if ( heard && value != heard + 1 ) {
        check( value > heard, "a frame comes twice" );
        if ( !quiet ) breaks++;
        if ( !wasLost( heard + 1, value - 1 ) && !dropped ) checkCut( surplus, cycle, later > 0 || absent );
      }
      quiet = dropped = false;
      heard = value;
    }
    most[1] = most[0];
    most[0] = usual + 2 * unit( cycle );
  }

  long unit( unsigned int cycle ) const { return std::max( asked, std::max( cycle, came ) ); }

  // The buffer cannot know that the input of this cycle is lost, and a late output
  // also takes it for one that is still to come. So it counts one cycle more.
  void checkCut( double surplus, unsigned int cycle, bool unsure )
  {
    cuts++;
    usual = unit( cycle ); // the reserve is new
    check( surplus > ( 2 * unit( cycle ) - ( unsure ? (long) cycle : 0 ) ) * ratio - exact() - loose, "frames are left out although no more than two cycles too much wait" );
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
    absent = false;
    if ( !noTime && !dropped ) check( fifo.latency <= std::max( most[0], most[1] ) * ratio + exact() + loose, "more than two cycles too much wait" );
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
      const bool out = text[i] == 'o' || text[i] == 'O' || text[i] == 'P' || text[i] == 'x';
      if ( text[i] == '|' ) next( cycle );
      else if ( text[i] == 'x' ) missOutput( cycle );
      else if ( text[i] == 'l' ) loseInput( cycle );
      // This is the call of the cycle before, with the time of this one.
      else if ( text[i] == 'I' || text[i] == 'O' ) { graph -= cycle; if ( out ) output( cycle, cycle ); else input( cycle, cycle ); graph += cycle; }
      // The same, but it was only held up, and has its own time.
      else if ( text[i] == 'P' ) { graph -= cycle; output( cycle ); graph += cycle; }
      else if ( out ) output( cycle );
      else input( cycle );
    }
  }

  // The frames of each cycle are rounded in a stream with another rate, and the reserve has 8 more then.
  double exact( void ) const { return ratio == 1 ? 0 : 26; }
  bool near( double latency ) const { return std::fabs( fifo.latency - latency ) <= ( ratio == 1 ? 0 : 12 ); }
};

long Test::guessed[2] = { 0, 0 };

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
    // Silence takes its place if the reserve is long enough to know that it is lost.
    const bool filled = latency >= 4 * cycle;
    test.check( test.filled == filled && ( !filled || test.silence == (long) cycle ), "silence in the place of the lost input" );
    test.check( test.near( latency ) || ( !filled && test.near( latency - cycle ) ), "the latency" );
    test.run( 20, cycle, true );
    test.check( test.breaks <= ( latency > cycle ? 1 : 2 ), "silence only when the reserve is needed" );
    test.run( 20, cycle, false );
    test.check( test.breaks <= ( latency > cycle ? 1 : 2 ), "the reserve is back" );
    test.run( 20, (unsigned int) latency, true );
    test.check( test.breaks <= ( filled ? 1 : 2 ), "one interruption for each loss" );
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
    test.check( test.breaks == 1 && test.cuts == 0, "one interruption" );
    test.check( test.near( latency ) || test.near( latency + cycle ), "the latency" );
  }
  {
    Test test( "missed output" + how, asked, planar );
    test.run( 20, cycle, first );
    test.input( cycle );
    test.missOutput( cycle );
    test.next( cycle );
    test.run( 20, cycle, first );
    test.check( test.breaks == 0 && test.near( latency + cycle ), "one more cycle waits, and nothing is missing" );
    // The largest of both is the cycle that counts here.
    const int most = (int) ( 2 * latency / cycle );
    for ( int i=1; i<most; i++ ) { test.calls( "ix|", cycle ); test.run( 5, cycle, first ); }
    test.check( test.cuts == 0 && test.near( 3 * latency ), "two cycles more wait" );
    test.calls( "ix|", cycle );
    test.run( 5, cycle, first );
    test.check( test.cuts == 1 && test.silence == 0 && test.near( latency ), "that was too much" );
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
  for ( int more=0; more<2; more++ ) {
    // The input is a little late once, and the latency stays as it was, also when
    // one more cycle waits.
    Test test( "one late input" + how, asked, planar );
    const double before = latency + ( more ? cycle : 0 );
    test.run( 20, cycle, first );
    if ( more ) test.calls( "ix|", cycle );
    test.run( 20, cycle, first );
    test.output( cycle );
    test.next( cycle );
    test.calls( "I", cycle );
    test.output( cycle );
    test.check( test.near( before ), "the latency does not go down" );
    test.input( cycle );
    test.next( cycle );
    test.run( 20, cycle, first );
    test.check( test.breaks == 0 && test.near( before ), "nothing changes" );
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
      const double before = test.fifo.latency;
      test.breaks = test.cuts = test.silence = 0;
      test.calls( order, cycle );
      test.run( 20, cycle, first );
      // Silence is only needed when no more than one cycle is in reserve. If an
      // input was only late then, it is too much afterwards.
      test.check( !late || latency == cycle || test.breaks == 0, "late calls change nothing" );
      test.check( test.breaks <= 2, "the interruptions" );
      test.check( !late || test.near( before ) || test.silence, "the latency is the same" );
    }
    // A stream can run for days.
    for ( int i=0; i<200; i++ ) {
      test.calls( order, cycle );
      test.run( i % 5, cycle, first );
    }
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
    test.check( test.breaks == 0, "nothing is missing" );
    test.check( test.near( latency + cycle / 2 ), "the latency" );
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
      // Where frames are left out in a late output, one cycle too many is.
      const bool late = test.cuts && calls.find( 'O' ) != std::string::npos;
      // A reserve of eight cycles is long enough to give every loss its silence.
      if ( asked >= 8 * cycle ) test.check( test.fifo.latency >= test.usual, "silence in the place of the lost input" );
      test.check( lost || test.silence || test.fifo.latency >= test.usual - ( late ? (long) cycle : 0 ), "the whole reserve waits" );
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
    const unsigned int before = cycle;
    if ( chance( 2 ) ) {
      cycle = 32u << random() % 7;
      longest = std::max( longest, cycle );
      if ( cycle * test.ratio > test.fifo.latency ) reasons++; // the reserve is not enough for these
    }
    test.off = inexact ? std::min( before, cycle ) * ( random() % 41 / 100. - 0.2 ) : 0; // the clock never goes back
    test.loose = inexact ? longest : 0;
    if ( pauses && chance( 2 ) ) { // the server makes no cycle
      test.graph += random() % 5000;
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
  const int breaks = test.breaks, cuts = test.cuts;
  test.run( 100, cycle, true );
  test.run( 100, cycle, false );
  // Two cycles too much can become more by the rounding.
  test.check( test.breaks <= breaks + ( test.ratio != 1 && test.cuts > cuts ), "no interruption without a reason" );
  test.check( test.fifo.latency <= ( test.usual + 2 * test.unit( cycle ) ) * test.ratio + test.exact(), "the latency does not grow" );
}

// Orders from the reviews in which other rules left frames out that were needed.
// The times of one late call do not prove that too much waits.
static void testReviews( void )
{
  struct { const char *name, *before; unsigned int asked, cycle; bool first; const char *order; } const orders[] = {
    { "a late output after late inputs", "o|oI|Io|Io|Io|Ioi|", 256, 256, false, "i|Oio|" },
    { "an output that is held up", "", 256, 256, false, "i|iPo|" },
    { "a late output after a missed one", "io|io|ix|", 128, 128, false, "i|iOo|io|io|io|oi|" },
    { "a late output long after a gap", "oi|oi|o|oI|Io|Io|Ioi|", 128, 128, true, "i|Oio|oi|" },
    { "an input is lost between two missed outputs", "ix|io|lo|ix|", 256, 256, false, "" }
  };
  for ( const auto &part : orders ) {
    Test test( part.name, part.asked, false );
    test.run( 20, part.cycle, part.first );
    test.calls( part.before, part.cycle );
    test.run( 50, part.cycle, part.first );
    const long silence = test.silence;
    test.calls( part.order, part.cycle );
    test.run( 20, part.cycle, part.first );
    test.check( test.cuts == 0 && test.silence == silence, "nothing is left out, and there is no silence" );
  }
  {
    Test test( "a late output after shorter cycles", 128, false );
    test.run( 8, 128, false );
    test.calls( "ix|", 256 );
    test.run( 50, 256, false );
    test.run( 50, 128, false );
    test.calls( "i|Oio|", 128 );
    test.run( 20, 128, false );
    test.check( test.cuts == 0 && test.silence == 0, "nothing is left out" );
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
    // The reserve does not get larger by longer cycles for which nothing more waits.
    Test test( "missed outputs after longer cycles", 256, false );
    test.run( 12, 256, false );
    test.run( 3, 1024, false );
    test.run( 12, 256, false );
    for ( int i=0; i<3; i++ ) {
      test.calls( "ix|", 256 );
      test.run( 20, 256, false );
    }
    test.check( test.silence == 0 && test.near( 256 ), "the latency is back" );
  }
}

// Input that is really lost. Silence takes its place if the reserve lasts until
// that is known. "order" are the calls around the loss.
static void testLosses( void )
{
  struct { const char *name; unsigned int asked, cycle; const char *order; int filled; long silence; double latency; } const cases[] = {
    { "the shortest reserve that is enough", 512, 128, "lo|", 1, 128, 512 },
    { "a shorter one", 256, 128, "lo|", 0, 0, 128 },
    { "two in a row", 1024, 128, "lo|lo|", 1, 256, 1024 },
    { "three in a row", 1024, 128, "lo|lo|lo|", 1, 384, 1024 },
    { "more than the reserve", 1024, 128, "lo|lo|lo|lo|lo|lo|lo|lo|lo|lo|", 0, 1280, 1024 },
    { "two with one between them", 1024, 128, "lo|io|lo|", 2, 256, 1024 },
    { "both directions miss the cycle", 1024, 128, "lx|", 0, 0, 1024 },
    { "after an output was missed", 1024, 128, "ix|io|lo|", 0, 0, 1024 },
    { "before an output is missed", 1024, 128, "lo|io|ix|", 0, 0, 1024 },
    { "and the next one is late", 1024, 128, "lo|o|Ioi|", 1, 128, 1024 },
    { "in a cycle with a late output", 1024, 128, "l|Oio|", 1, 128, 1024 },
    { "in a row of late outputs", 1024, 128, "i|Ol|Oio|", 1, 128, 1024 },
    { "two in a row, the shortest reserve", 512, 128, "lo|lo|", 1, 256, 512 },
    { "three in a row, the shortest reserve", 512, 128, "lo|lo|lo|", 1, 384, 512 },
    { "three of four, so that too few come after the first", 512, 128, "lo|io|lo|lo|", 1, 128, 256 },
    { "after a late output", 1024, 128, "i|Olo|", 1, 128, 1024 },
    { "after a late one", 1024, 128, "o|Ioi|lo|", 1, 128, 1024 },
    { "none, three in a row are late", 1024, 320, "o|Io|Io|Ioi|", 0, 0, 1024 },
    { "none, five in a row are late", 1024, 128, "o|Io|Io|Io|Io|Ioi|", 0, 0, 1024 }
  };
  for ( const auto &part : cases )
    for ( int first=0; first<2; first++ )
      for ( int planar=0; planar<2; planar++ ) {
        Test test( std::string( "lost input: " ) + part.name + ( first ? ", output first" : ", input first" ), part.asked, planar != 0 );
        test.run( 40, part.cycle, first != 0 );
        std::string order( part.order );
        if ( first ) for ( size_t i=1; i<order.size(); i++ ) if ( ( order[i] == 'o' || order[i] == 'x' ) && ( order[i-1] == 'i' || order[i-1] == 'l' ) ) std::swap( order[i], order[i-1] );
        test.calls( order.c_str(), part.cycle );
        for ( int i=0; i<40; i++ ) {
          test.run( part.cycle, first != 0 );
          test.check( part.latency < part.asked || std::string( part.order ).find( 'x' ) != std::string::npos || part.filled == 0 || test.near( part.latency ), "the latency stays" );
        }
        test.check( test.filled == part.filled && test.silence == part.silence, "the silence" );
        test.check( test.near( part.latency ), "the latency" );
        const int breaks = test.breaks;
        test.run( 20, part.asked, true );
        test.check( test.breaks == breaks + ( part.latency < part.asked ), "no other interruption when the cycles get longer" );
      }
  {
    // One more cycle waits, so only one of two lost ones needs silence. Both places
    // are in one block.
    Test test( "two lost inputs after a missed output, and longer cycles", 1024, false );
    test.run( 40, 128, true );
    test.calls( "xi|oi|ol|oi|ol|", 128 );
    test.run( 4, 128, true );
    test.run( 20, 1024, true );
    test.check( test.silence == 128 && test.near( 1024 ), "no more silence than the reserve lacks" );
  }
  {
    // The reserve has very many cycles.
    Test test( "lost input in a reserve of 128 cycles", 4096, false );
    test.run( 400, 32, false );
    test.calls( "lo|", 32 );
    test.run( 400, 32, false );
    test.check( test.filled == 1 && test.silence == 32 && test.near( 4096 ), "silence in the place of the lost input" );
  }
  {
    // The first inputs have no time.
    Test test( "times that begin later", 1024, false );
    test.loose = 1e9;
    test.noTime = true;
    test.run( 20, 128, true );
    test.noTime = false;
    test.run( 40, 128, true );
    test.check( test.breaks == 0, "nothing changes" );
  }
  // Longer cycles come while the place of the lost input still waits. It is in the
  // middle of a block then.
  for ( int cycles=3; cycles<8; cycles++ )
    for ( int first=0; first<2; first++ ) {
      Test test( "longer cycles " + std::to_string( cycles ) + " cycles after a lost input", 1024, false );
      test.run( 40, 128, first != 0 );
      test.calls( first ? "ol|" : "lo|", 128 );
      test.run( cycles, 128, first != 0 );
      test.run( 20, 1024, true );
      test.check( test.breaks == 1 && test.silence == 128 && test.near( 1024 ), "silence only in the place of the lost input" );
    }
  // The next input but one is late, and the times are not exact.
  for ( const double wrong : { -7., 7. } ) {
    Test test( "lost input before a late one, and the time is wrong by " + std::to_string( (int) wrong ), 1024, false );
    test.run( 40, 128, true );
    test.calls( "ol|oi|o|", 128 );
    test.off = wrong;
    test.calls( "Ioi|", 128 );
    test.run( 40, 128, true );
    test.check( test.filled == 1 && test.silence == 128 && test.near( 1024 ), "silence in the place of the lost input" );
  }
  // A loss just when the length of the cycles changes.
  for ( unsigned int before=64; before<=1024; before*=2 )
    for ( unsigned int after=64; after<=1024; after*=2 )
      for ( int first=0; first<2; first++ ) {
        Test test( "lost input when cycles of " + std::to_string( before ) + " become " + std::to_string( after ), 1024, false );
        test.run( 40, before, first != 0 );
        test.loseInput( after );
        test.output( after );
        test.next( after );
        test.run( 40, after, first != 0 );
        test.check( test.breaks == 1 && test.silence <= (long) after, "one interruption" );
        const bool filled = 4 * std::max( before, after ) <= 1024;
        test.check( !filled || ( test.silence == (long) after && test.near( 1024 ) ), "silence in the place of the lost input" );
        test.run( 20, 1024, true );
        test.check( test.breaks <= ( filled ? 1 : 2 ), "no other interruption" );
      }
  {
    // Only the first input is lost here. The second one is late, just before the
    // cycles get longer.
    Test test( "a late input just before longer cycles", 1024, false );
    test.run( 12, 512, false );
    test.calls( "lo|", 512 );
    test.run( 4, 512, false );
    test.run( 40, 64, false );
    test.output( 64 );
    test.next( 64 );
    test.graph -= 64;
    test.input( 64, 64 );
    test.graph += 64;
    test.run( 40, 128, false );
    test.check( test.breaks == 1 && test.filled == 0, "nothing else is lost" );
  }
  // In the first cycles, while silence still goes ahead, and just after it.
  for ( int cycles=1; cycles<12; cycles++ )
    for ( int first=0; first<2; first++ ) {
      Test test( "lost input " + std::to_string( cycles ) + " cycles after the start", 1024, false );
      test.run( cycles, 128, first != 0 );
      test.calls( first ? "ol|" : "lo|", 128 );
      test.run( 40, 128, first != 0 );
      test.check( test.breaks <= 1 && test.near( 1024 ), "the latency" );
      const int breaks = test.breaks;
      test.run( 20, 1024, true );
      test.check( test.breaks == breaks, "no other interruption" );
    }
  // The clock of the server is another one now, or it stood still. Nothing is lost.
  for ( const double jump : { 100., 5000., 1e6, 1e12, -100., -5000., -40000. } )
    for ( int first=0; first<2; first++ ) {
      Test test( "the time of the graph jumps by " + std::to_string( (long) jump ), 1024, false );
      test.loose = jump < 0 ? 1e6 : 0; // the frames that wait have no right time then
      test.run( 40, 128, first != 0 );
      test.graph += jump;
      test.run( 40, 128, first != 0 );
      test.check( test.breaks == 0 && test.near( 1024 ), "nothing changes" );
      // And with an input that is really lost there.
      test.graph += jump;
      test.loseInput( 128 );
      test.output( 128 );
      test.next( 128 );
      test.run( 40, 128, first != 0 );
      test.check( test.breaks == 1 && test.silence <= 128 && test.fifo.latency <= 1024, "no more silence than the reserve lacks" );
    }
  {
    // Recorded with PipeWire 1.6.2: a stream of 44100 Hz that has asked for 480
    // frames, in cycles of 128 of the server. The first input is shorter. The
    // server leaves out one input 90 ms after the start, while something else is
    // connected. Later it makes the cycles that the stream has asked for.
    Test test( "a start with PipeWire 1.6", 480, false, 44100 );
    test.counted[0] = 0;
    test.run( 34, 128, true );
    test.calls( "ol|", 128 );
    test.run( 500, 128, true );
    test.check( test.breaks == 1 && test.filled == 1 && std::labs( test.silence - 118 ) <= 2, "silence in the place of the lost input" );
    test.check( test.near( 470.4 + 8 ), "the latency" );
    test.run( 350, 512, true );
    test.check( test.breaks == 1, "no gap when the cycles get longer" );
  }
}

// Each direction has a clock of its own, whose times are not exact. One input is
// lost, and silence can only go in there.
static void testClocks( unsigned int phase )
{
  Fifo fifo;
  fifo.setup( 8 * 8192, RTAUDIO_FLOAT32, sizeof( float ), 1, false, 48000, 1024 );
  fifo.fade = 0;
  std::mt19937 random( phase );
  std::vector<float> samples( 128 );
  long silence = 0, number = 0, heard = 0, wrong = 0;
  const long lost = 200 * 128; // the last frame before it
  for ( int i=0; i<4000; i++ )
    for ( int side=0; side<2; side++ ) {
      pw_time time = {};
      time.now = (long long) ( ( 48000 + 128. * i + ( side ? phase : 0 ) + random() % 21 - 10. ) * 1e9 / 48000 );
      time.rate.num = 1;
      time.rate.denom = 48000;
      if ( side ) {
        fifo.pull( 128, time );
        for ( int k=0; k<128; k++ ) {
          const long value = (long) reinterpret_cast<const float *>( fifo.block.data() )[k];
          if ( value == 0 && heard ) { silence++; wrong += heard != lost; }
          if ( value ) heard = value;
        }
        continue;
      }
      for ( float &value : samples ) value = (float) ++number;
      if ( i == 200 ) continue;
      spa_chunk chunk = {};
      spa_data data = {};
      data.data = samples.data();
      data.chunk = &chunk;
      spa_buffer buffer = {};
      buffer.n_datas = 1;
      buffer.datas = &data;
      fifo.push( buffer, 128, time, 0 );
    }
  if ( silence > 128 || wrong || fifo.written - fifo.read > 2048 ) {
    failures++;
    std::cout << "FAILED: two clocks, " << phase << " frames apart: " << silence << " frames of silence, " << wrong << " of them at another place, " << fifo.written - fifo.read << " wait" << std::endl;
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
            if ( value <= heard || value - heard - 1 > missed + out || missed <= longer ) { failures++; std::cout << "FAILED: " << name << value - heard - 1 << " frames are left out, " << missed << " were too much" << std::endl; }
          }
          heard = value;
        }
        latency = number - heard;
      }
      if ( number > heard ) least = std::min( least, number - heard );
    }
    // Up to two of the longer cycles too much can stay, and what is not known for sure.
    if ( silence || cuts > 1 || latency > settled + 3 * longer ) {
      failures++;
      std::cout << "FAILED: " << name << missed << " frames missed, " << cuts << " times left out, " << silence << " frames of silence, " << latency << " wait, " << settled << " before" << std::endl;
    }
  }
}

// The length of the cycles changes thousands of times in one stream. In half of
// the changes, the input already has the new length while the output still has the
// old one, as PipeWire 1.0 does now and then. The latency can get higher by that,
// but not more and more, and the reported one is always the real one.
static void testChanges( unsigned int seed )
{
  std::mt19937 random( seed );
  const unsigned int asked = 64u << seed % 5, longest = seed % 2 ? 4096 : 1024;
  const std::string name = "thousands of changes, asked for " + std::to_string( asked ) + ", cycles of up to " + std::to_string( longest ) + ": ";
  Fifo fifo;
  fifo.setup( 8 * 8192, RTAUDIO_SINT32, sizeof( Int32 ), 1, false, 48000, asked );
  fifo.fade = 0;
  std::vector<Int32> samples;
  long at = 48000, number = 0, first = 0, wrong = 0, compared = 0;
  double highest = 0;
  const auto call = [&]( bool output, unsigned int frames ) {
    pw_time time = {};
    time.now = (long long) ( at * 1e9 / 48000 );
    time.rate.num = 1;
    time.rate.denom = 48000;
    if ( output ) {
      fifo.pull( frames, time );
      const Int32 *block = reinterpret_cast<const Int32 *>( fifo.block.data() );
      unsigned int i = 0;
      while ( i < frames && block[i] == 0 ) i++;
      first = i < frames ? block[i] - (long) i : 0;
      highest = std::max( highest, fifo.latency );
      return;
    }
    samples.resize( frames );
    for ( Int32 &sample : samples ) sample = (Int32) ++number;
    spa_chunk chunk = {};
    spa_data data = {};
    data.data = samples.data();
    data.chunk = &chunk;
    spa_buffer buffer = {};
    buffer.n_datas = 1;
    buffer.datas = &data;
    fifo.push( buffer, frames, time, 0 );
  };
  unsigned int cycle = asked;
  bool outputFirst = false;
  for ( int i=0; i<4000; i++ ) {
    unsigned int next;
    do next = 32u << random() % 8; while ( next > longest );
    if ( next != cycle && random() % 2 ) {
      call( false, next );
      call( true, cycle );
      at += next;
    }
    cycle = next;
    if ( random() % 3 == 0 ) outputFirst = !outputFirst;
    for ( int k=1+random()%12; k>0; k-- ) {
      if ( outputFirst ) call( true, cycle );
      call( false, cycle );
      if ( !outputFirst ) call( true, cycle );
      if ( first ) {
        compared++;
        if ( std::fabs( number - cycle + 1 - first - fifo.latency ) > 0.5 ) wrong++;
      }
      at += cycle;
    }
  }
  if ( wrong || compared < 20000 || highest > 3 * std::max( asked, longest ) ) {
    failures++;
    std::cout << "FAILED: " << name << "the latency was up to " << highest << " frames, and " << wrong << " of " << compared << " times not the reported one" << std::endl;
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

// At both ends of silence, a loud tone fades without a step that would click, and
// nothing is allocated.
// "asked" is the reserve. If it is long, silence takes the place of the lost input.
template <typename Sample> static void testFades( RtAudioFormat format, const char *text, unsigned int cycle, unsigned int asked, bool planar )
{
  Fifo fifo;
  fifo.setup( 8 * 8192, format, sizeof( Sample ), 2, planar, 48000, asked );
  const std::string name = std::string( "fades of " ) + text + ", cycles of " + std::to_string( cycle ) + " and a reserve of " + std::to_string( asked ) + ( planar ? ", planar" : "" );
  std::vector<Sample> samples( 2 * cycle );
  double last[2] = { 0, 0 }, worst = 0;
  long number = 0, silence = 0;
  const long before = allocations;
  for ( int i=0; i<3000; i++ ) {
    pw_time time = {};
    time.now = (long long) ( ( 48000. + (double) i * cycle ) * 1e9 / 48000 );
    time.rate.num = 1;
    time.rate.denom = 48000;
    const int part = i % 50;
    const bool lost = part == 20 || part == 21 || part == 22;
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
    fifo.pull( cycle, time );
    const Sample *block = reinterpret_cast<const Sample *>( fifo.block.data() );
    for ( unsigned int k=0; k<cycle; k++ ) {
      const double left = get<Sample>( block[planar ? k : 2 * k] ), right = get<Sample>( block[planar ? cycle + k : 2 * k + 1] );
      worst = std::max( worst, std::max( std::fabs( left - last[0] ), std::fabs( right - last[1] ) ) );
      if ( left == 0 && last[0] == 0 ) silence++;
      last[0] = left;
      last[1] = right;
    }
  }
  const double tone = 0.99 * 2 * 3.14159265358979 * 50 / 48000, step = 1. / std::min( cycle, 240u ), exact = sizeof( Sample ) == 1 ? 2.1 / 127 : 1e-3;
  if ( worst > tone + step + exact || silence < 60 || allocations != before ) {
    failures++;
    std::cout << "FAILED: " << name << ": a step of " << worst << ", " << tone + step + exact << " allowed; " << silence << " frames of silence, " << allocations - before << " allocations" << std::endl;
  }
}

static void testAllFades( void )
{
  const unsigned int cycles[][2] = { { 64, 64 }, { 256, 256 }, { 1024, 1024 }, { 64, 1024 }, { 128, 1024 }, { 512, 4096 } };
  for ( const unsigned int *sizes : cycles )
    for ( int planar=0; planar<2; planar++ ) {
      const unsigned int cycle = sizes[0], asked = sizes[1];
      testFades<signed char>( RTAUDIO_SINT8, "8 bits", cycle, asked, planar != 0 );
      testFades<Int16>( RTAUDIO_SINT16, "16 bits", cycle, asked, planar != 0 );
      testFades<S24>( RTAUDIO_SINT24, "24 bits", cycle, asked, planar != 0 );
      testFades<Int32>( RTAUDIO_SINT32, "32 bits", cycle, asked, planar != 0 );
      testFades<float>( RTAUDIO_FLOAT32, "float", cycle, asked, planar != 0 );
      testFades<double>( RTAUDIO_FLOAT64, "double", cycle, asked, planar != 0 );
    }
}

// The buffer has room for eight of the longest cycles, and at most two too much
// stay. When the output does not come at all, an input has no room at some time:
// then all that waits is old, and the sound begins again.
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
    test.check( test.cuts == ( !full && missed > 2 ) && test.near( missed > 2 ? 8192 : 8192 * ( missed + 1 ) ), "the latency is back" );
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
  testReviews();
  testLosses();
  testRoom();
  testAllFades();
  const unsigned int pairs[][2] = { { 512, 256 }, { 256, 512 }, { 8192, 64 }, { 64, 8192 }, { 1024, 128 }, { 128, 1024 }, { 256, 256 } };
  for ( const unsigned int *pair : pairs ) for ( int first=0; first<2; first++ ) testCycles( pair[0], pair[1], first != 0 );
  for ( unsigned int seed=0; seed<10; seed++ ) testChanges( seed );
  for ( unsigned int phase=0; phase<128; phase+=8 ) testClocks( phase );
  const int cycles = argc > 2 ? atoi( argv[2] ) : 3;
  long orders = 0;
  Test::guessed[0] = Test::guessed[1] = 0;
  testOrders( "", cycles, false, false, 256, 128, orders );
  testOrders( "", cycles, false, false, 256, 256, orders );
  testOrders( "", cycles, false, false, 512, 128, orders ); // long enough to know that one is lost
  testOrders( "", cycles, false, false, 1024, 128, orders );
  std::cout << orders << " orders of calls, " <<  Test::guessed[0] << " times silence before a late input and not after it, " << Test::guessed[1] << " times for late inputs only" << std::endl;
  for ( unsigned int seed=1; seed<=seeds; seed++ ) testRandom( seed );
  for ( const unsigned int seed : { 356u, 39857u, 46913u, 54475u, 56988u } ) testRandom( seed ); // these have found faults
  std::cout << ( failures ? "FAILED" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
