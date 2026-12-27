/******************************************/
/*
  streamchain.cpp

  Tests streams of JACK or PipeWire while the server
  gets other buffer sizes. The player gives each frame
  a number, a duplex stream passes them on, and the
  recorder must get all of them, and no later than
  needed. The times of the player and of the recorder,
  and getStreamLatency() of the duplex stream, must fit
  this. With PipeWire the duplex stream is the recorder
  as well.

  usage: streamchain jack|pipe [-frames] [frames]...
    -frames = the buffer size that the server has before
      the streams begin. Only for PipeWire. (default =
      the size that the streams ask for, 256)
    frames = the buffer sizes that the server gets, one
      after the other (default = 128 1024 64 512 256).
      Needs a server that has nothing else to do, and
      the program jack_bufsize or pw-metadata. With
      PipeWire, streamtimes.sh connects the player to
      the source of the device.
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
#include <vector>

typedef std::chrono::steady_clock Clock;
static const long KEPT = 4096; // blocks whose time is kept, enough for two seconds

struct Test {
  bool interleaved, pipe;
  unsigned int frames;                 // of the buffers of the streams
  std::atomic<long> played, last;      // frames given by the player, the last number that has arrived
  std::atomic<long> heard, wrong;      // frames that have arrived, and those that do not follow the one before
  std::atomic<long> most;              // frames that the recorder was behind the player
  std::atomic<double> early, late;     // milliseconds from the output time to the input time of the same frame
  std::atomic<double> least, longestWay; // milliseconds from the input time to the output time of a callback of PipeWire
  std::atomic<bool> stop;
  std::atomic<unsigned int> server;    // the buffer size of the server
  // A busy computer can miss a cycle. Then a callback comes late, and the frames of the cycle are lost.
  // PipeWire can also miss it for the input alone. Then exactly the frames of these cycles are lost.
  std::atomic<double> lateTime;        // when that was the last time, in seconds
  std::atomic<double> longest;         // how long it was after the callback before, in cycles
  std::atomic<double> lateAlone, loss; // a late callback without a lost input, and the reverse
  std::atomic<double> wrongTime;       // when the last interruption was that has no late callback yet
  std::atomic<bool> sound;             // the last frame was not silence
  std::atomic<bool> known;             // the last interruption is one of the missed ones
  std::atomic<long> quiet;             // frames of silence since the sound
  std::atomic<bool> everLate;          // a callback came late since the streams began
  std::atomic<long> missed;            // interruptions just before or after a late callback
  std::atomic<long> reasons;           // how often the system was late or missed the input
  std::atomic<long> absent;            // frames that the last lost inputs had, by their times
  std::atomic<double> absentTime;      // when that was
  std::atomic<long> less;              // frames that are lost since the last silence, so that many less wait
  long mixed;                          // frames in a row that do not follow the one before
  std::atomic<long> jump;              // by how much the numbers jumped at the last interruption, 0 = silence
  std::atomic<long> jumps[8];          // the same of the first interruptions that are counted
  long since;                          // frames that came after that interruption
  Clock::time_point created;
  double called[2];                    // the last callback of the player and of the recorder
  struct Block { long first; double time; };
  std::vector<Block> times;            // of the blocks of the player
  std::atomic<long> blocks;
  struct Held { bool known; double apart, way, input, output; } held; // the times of the last block of the recorder
  // Of the duplex stream, only for its callback, except "gone": the input times of
  // the block before and of the one that should come next, and the latency before.
  double begun, next;
  long waited;
  double nextOutput;                   // when the next block should be heard
  struct Move { double at, frames; } moves[8]; // when the output did not go on at that time, and by how much
  long moved;                          // how many of them there were
  bool movedBefore;                    // the last one was in the block before
  long filled;                         // frames of silence since the last input
  bool counted;                        // the last lost input is one of the reasons
  std::atomic<long> gone;              // frames of its input that never came, since the last silence that it put in
  RtAudio *player, *recorder, *through;
  Test( bool i, bool p ) : interleaved( i ), pipe( p ), frames( 256 ), played( 0 ), last( 0 ), heard( 0 ), wrong( 0 ), most( 0 ), early( 1e9 ), late( -1e9 ), least( 1e9 ), longestWay( -1e9 ),
    stop( false ), server( 256 ), lateTime( -1 ), longest( 0 ), lateAlone( -1 ), loss( -1 ), wrongTime( -1 ), sound( false ), known( true ), quiet( 0 ), everLate( false ), missed( 0 ), reasons( 0 ), absent( 0 ), absentTime( -1 ), less( 0 ), mixed( 0 ), jump( 0 ), since( 0 ), created( Clock::now() ), called{ 0, 0 }, times( KEPT ), blocks( 0 ), held{ false, 0, 0, 0, 0 }, begun( 0 ), next( 0 ), waited( 0 ), nextOutput( 0 ), moves(), moved( 0 ), movedBefore( false ), filled( 0 ), counted( false ), gone( 0 ), player( nullptr ), recorder( nullptr ), through( nullptr ) {}
  void begin( void )
  {
    // An interruption can be heard a little later than its reason.
    const double now = seconds();
    reasons = ( lateTime >= 0 && now - lateTime < 0.05 ) + ( loss >= 0 && now - loss < 0.05 );
    heard = wrong = most = missed = 0;
    longest = 0; wrongTime = -1; early = least = 1e9; late = longestWay = -1e9;
  }
  double seconds( void ) const { return std::chrono::duration<double>( Clock::now() - created ).count(); }
  void cycle( int side, unsigned int count )
  {
    const double now = seconds(), cycles = ( now - called[side] ) * 48000 / std::max( count, server.load() );
    const bool first = called[side] == 0;
    called[side] = now;
    if ( first || cycles < 1.7 ) return;
    // Both callbacks can be late for the same reason, and an input can be lost with it.
    const double soon = 3. * std::max( count, server.load() ) / 48000;
    if ( lateTime < 0 || now - lateTime > soon ) {
      if ( loss >= 0 && now - loss < soon ) loss = -1;
      else {
        reasons++;
        lateAlone = now;
      }
    }
    lateTime = now;
    everLate = true;
    if ( wrongTime >= 0 && now - wrongTime < 0.05 && !known ) excuse();
    wrongTime = -1;
    if ( cycles > longest ) longest = cycles;
  }
  // The server gave no input in one of its cycles. That explains one
  // interruption, but only the sound shows if there was a need for it.
  void lostInput( unsigned int count, long lost )
  {
    const double now = seconds();
    absent = lost + ( absentTime >= 0 && now - absentTime < 0.05 ? absent.load() : 0 );
    absentTime = now;
    counted = lateAlone < 0 || now - lateAlone >= 3. * std::max( count, server.load() ) / 48000;
    if ( counted ) {
      reasons++;
      loss = now;
    }
    else lateAlone = -1;
  }
  // The input was only late, and had the time of the next cycle.
  void foundInput( long found )
  {
    absent = std::max( 0L, absent - found );
    if ( counted && reasons > 0 ) reasons--;
    counted = false;
  }
  void excuse( void ) { known = true; missed++; wrongTime = -1; }
  void interrupted( bool silence )
  {
    if ( wrong < 8 ) jumps[wrong] = silence ? 0 : jump.load();
    wrong++;
    known = false;
    if ( silence && less > 0 ) { // what waited is lost, and an input that is only late is enough
      less = 0;
      reasons++;
      excuse();
      return;
    }
    if ( lateTime >= 0 && seconds() - lateTime < 0.05 ) excuse();
    else wrongTime = seconds();
  }
  // An input that is so late that the next cycle has begun gets the time of that
  // one from PipeWire, and so does the next input. The same is true for an output.
  void judge( const Held &next )
  {
    const double half = std::min( frames, server.load() ) / 96.;
    if ( held.known && next.input - held.input > half ) {
      if ( held.apart < early ) early = held.apart;
      if ( held.apart > late ) late = held.apart;
      if ( held.output > 0 && next.output - held.output > half ) {
        if ( held.way < least ) least = held.way;
        if ( held.way > longestWay ) longestWay = held.way;
      }
    }
    held = next;
  }
  // The server can give another number of frames than that of the stream.
  float &at( void *buffer, unsigned int count, unsigned int frame, unsigned int channel ) const
  {
    return static_cast<float *>( buffer )[interleaved ? 2 * frame + channel : frame + channel * count];
  }
};

static int play( void *output, void *, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Test *test = static_cast<Test *>( data );
  test->cycle( 0, frames );
  const RtAudio::StreamTimestamps stamps = test->player->getStreamTimestamps();
  const long first = test->played;
  test->times[test->blocks % KEPT] = { first, stamps.hasOutputTime ? stamps.outputTime / 1e6 : 0 };
  test->blocks++;
  for ( unsigned int i=0; i<frames; i++ ) {
    test->at( output, frames, i, 0 ) = (float) ( ( first + i ) % 1000000 + 1 );
    test->at( output, frames, i, 1 ) = -test->at( output, frames, i, 0 );
  }
  test->played = first + frames;
  return test->stop ? 1 : 0;
}

static int pass( void *output, void *input, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Test *test = static_cast<Test *>( data );
  // The server sometimes has an output cycle without an input. Then less waits
  // in the stream, until silence is needed.
  const RtAudio::StreamTimestamps stamps = test->through ? test->through->getStreamTimestamps() : RtAudio::StreamTimestamps();
  if ( test->pipe && stamps.hasOutputTime ) {
    const double played = stamps.outputTime / 1e6, by = test->nextOutput > 0 ? ( played - test->nextOutput ) * 48 : 0;
    const bool moves = std::fabs( by ) > 1;
    // An output that was only late had the time of the next cycle, and goes back.
    if ( moves && test->movedBefore ) test->moves[( test->moved - 1 ) % 8].frames += by;
    else if ( moves ) test->moves[test->moved++ % 8] = { test->nextOutput, by };
    test->movedBefore = moves;
    test->nextOutput = played + frames / 48.;
    if ( !stamps.hasInputTime ) { // silence, which fills what is lost before the next input shows it
      test->filled += frames;
      test->gone = 0;
    }
  }
  if ( test->pipe && stamps.hasInputTime && stamps.hasOutputTime ) {
    const long latency = test->through->getStreamLatency(), cycle = std::min( frames, test->server.load() );
    // When the server stands still or changes its size, its clock moves for both
    // directions. Only what the input jumps more than the output did at the same
    // time is lost, in whole cycles.
    double jump = test->next > 0 ? ( stamps.inputTime / 1e6 - test->next ) * 48 : 0;
    long lost = 0;
    if ( std::fabs( jump ) > 1 ) {
      for ( Test::Move &move : test->moves )
        if ( move.at > test->begun - 0.5 && move.at < test->next + 0.5 ) {
          jump -= move.frames;
          move.at = 0;
        }
      lost = cycle * std::lround( jump / cycle );
    }
    if ( latency > test->waited ) test->gone = 0;
    if ( lost > 0 ) test->lostInput( frames, lost );
    if ( lost < 0 ) test->foundInput( -lost );
    if ( lost ) {
      test->gone = std::max( 0L, test->gone + lost - test->filled );
      if ( !test->sound ) test->less = std::max( 0L, test->less + lost ); // the numbers show it otherwise
    }
    test->filled = 0;
    test->waited = latency;
    test->begun = stamps.inputTime / 1e6;
    test->next = test->begun + frames / 48.;
  }
  for ( unsigned int i=0; i<frames; i++ )
    for ( unsigned int c=0; c<2; c++ ) test->at( output, frames, i, c ) = test->at( input, frames, i, c );
  return 0;
}

static int record( void *, void *input, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Test *test = static_cast<Test *>( data );
  test->cycle( 1, frames );
  const RtAudio::StreamTimestamps stamps = test->recorder->getStreamTimestamps();
  for ( unsigned int i=0; i<frames; i++ ) {
    const long number = (long) test->at( input, frames, i, 0 );
    if ( number == 0 ) { // before the first one, or silence in the sound
      if ( test->sound ) {
        test->jump = 0;
        test->interrupted( true );
        test->quiet = 0;
      }
      test->sound = false;
      test->quiet++;
      continue;
    }
    test->heard++;
    const long cycle = test->server, expected = test->last % 1000000 + 1;
    const bool broken = number != expected || test->at( input, frames, i, 1 ) != -test->at( input, frames, i, 0 );
    // After silence, frames can be missing as well. That is the same interruption.
    // The silence that fills the reserve again comes a little sooner than the
    // place of the lost frames, and belongs to the same interruption.
    // As many frames are missing as the times of the lost inputs say.
    const bool some = number > expected && number - expected == test->absent && test->seconds() - test->absentTime < 0.1;
    const bool one = test->pipe && ( number == expected + cycle || some ), filled = one && !test->known && test->quiet > 0 && test->seconds() - test->wrongTime < 0.1;
    // When the server misses a cycle, it can give one channel of this block and
    // the other one of the next. That is one interruption, for one cycle.
    test->mixed = test->pipe && test->sound && broken && !filled ? test->mixed + 1 : 0;
    // It can also give the next block for one that is late, and then once more.
    // Just as much is lost as comes twice, and that is one interruption too.
    const bool twice = test->pipe && test->sound && number == expected - cycle && test->jump == cycle && test->since == cycle;
    if ( twice ) {
      test->less = std::max( 0L, test->less - cycle );
      test->jump = 0;
    }
    else if ( test->sound && broken && !filled && ( test->mixed < 2 || test->mixed > cycle ) ) {
      test->jump = number - expected;
      test->interrupted( false );
      test->quiet = 0;
      if ( number > expected ) test->less += number - expected;
      test->since = 0;
    }
    test->since++;
    // The silence is as long as the reserve, if that was not full.
    if ( !test->known && one && test->quiet <= std::max( cycle, (long) test->frames ) ) {
      test->excuse();
    }
    test->sound = true;
    // The whole number: it is less than a second old.
    const long played = test->played;
    long whole = ( played - 1 ) / 1000000 * 1000000 + number;
    if ( whole > played ) whole -= 1000000;
    test->last = whole;
    if ( i > 0 || !stamps.hasInputTime ) continue;
    long block = test->blocks - 1;
    while ( block > 0 && test->times[block % KEPT].first > whole - 1 && block + KEPT / 2 > test->blocks ) block--;
    const Test::Block &from = test->times[block % KEPT];
    if ( from.time == 0 ) continue;
    const double apart = (double) stamps.inputTime / 1e6 - from.time - 1e3 * ( whole - 1 - from.first ) / 48000;
    const double input = (double) stamps.inputTime / 1e6, output = stamps.hasOutputTime ? (double) stamps.outputTime / 1e6 : 0;
    test->judge( { true, apart, output - input, input, output } );
  }
  test->most = std::max( (long) test->most, test->played - test->last );
  return 0;
}

static int recordAndPass( void *output, void *input, unsigned int frames, double time, RtAudioStreamStatus status, void *data )
{
  record( NULL, input, frames, time, status, data );
  return pass( output, input, frames, time, status, data );
}

static unsigned int device( RtAudio &audio, const std::string &name, bool input )
{
  if ( audio.getCurrentApi() == RtAudio::LINUX_PIPE ) return input ? audio.getDefaultInputDevice() : audio.getDefaultOutputDevice();
  for ( unsigned int id : audio.getDeviceIds() )
    if ( audio.getDeviceInfo( id ).name.find( name ) == 0 ) return id;
  return 0;
}

static bool open( RtAudio &audio, const char *name, const char *to, const char *from, RtAudioCallback callback, Test &test )
{
#if !defined(_WIN32)
  // The nodes of PipeWire have the name of the program otherwise.
  setenv( "PIPEWIRE_PROPS", ( std::string( "{ node.name = " ) + name + " }" ).c_str(), 1 );
#endif
  RtAudio::StreamParameters output, input;
  output.nChannels = input.nChannels = 2;
  output.deviceId = to ? device( audio, to, false ) : 0;
  input.deviceId = from ? device( audio, from, true ) : 0;
  RtAudio::StreamOptions options;
  options.streamName = name;
  if ( !test.interleaved ) options.flags = RTAUDIO_NONINTERLEAVED;
  unsigned int frames = test.frames;
  if ( audio.openStream( to ? &output : nullptr, from ? &input : nullptr, RTAUDIO_FLOAT32, 48000, &frames, callback, &test, &options ) ) return false;
  test.frames = frames;
  return true;
}

static bool setSize( bool jack, const std::string &frames )
{
  const std::string command = jack ? "jack_bufsize " + frames : "pw-metadata -n settings 0 clock.force-quantum " + frames;
  return std::system( ( command + " > /dev/null 2>&1" ).c_str() ) == 0;
}

static void wait( double seconds ) { std::this_thread::sleep_for( std::chrono::duration<double>( seconds ) ); }

int main( int argc, char *argv[] )
{
  const std::string name = argc > 1 ? argv[1] : "";
  if ( name != "jack" && name != "pipe" ) {
    std::cout << "usage: streamchain jack|pipe [-frames] [frames]..." << std::endl;
    return 1;
  }
  const bool jack = name == "jack";
  const RtAudio::Api api = RtAudio::getCompiledApiByName( name );
  std::vector<std::string> sizes( argv + 2, argv + argc );
  std::string before;
  if ( !jack && !sizes.empty() && sizes[0][0] == '-' ) {
    before = sizes[0].substr( 1 );
    sizes.erase( sizes.begin() );
  }
  if ( sizes.empty() ) sizes = { "128", "1024", "64", "512", "256" };
  int failures = 0, missed = 0;
  unsigned int largest = 0;
  const auto check = [&]( bool ok, const char *text ) { if ( !ok ) { failures++; std::cout << "  FAILED: " << text << std::endl; } };

  // A computer that is late more than once says nothing about the streams. Then
  // this part is done again, and that is a failure when it happens three times.
  int rounds = 0;
  for ( int interleaved=0; interleaved<2; interleaved++ ) {
    bool again = false;
    const int others = missed;
    std::cout << ( interleaved ? "interleaved" : "as the ports" ) << std::endl;
    if ( !before.empty() && !setSize( jack, before ) ) return 1;
    Test test( interleaved != 0, !jack );
    RtAudio player( api ), through( api ), recorder( api );
    test.player = &player;
    test.recorder = jack ? &recorder : &through;
    test.through = &through;
    if ( !open( player, "chain-player", "system", nullptr, play, test ) || !open( through, "chain-through", "system", "chain-player", jack ? pass : recordAndPass, test ) ||
         ( jack && !open( recorder, "chain-recorder", nullptr, "chain-through", record, test ) ) ) return 1;
    // A client can only be connected to when it is active.
    if ( player.startStream() || through.startStream() || ( jack && recorder.startStream() ) ) return 1;

    for ( size_t i=0; i<=sizes.size(); i++ ) {
      const unsigned int size = i ? (unsigned int) atoi( sizes[i-1].c_str() ) : before.empty() ? test.frames : (unsigned int) atoi( before.c_str() );
      // The first short cycles can come before setSize() returns, and one of them can be lost.
      if ( size < test.server ) test.server = size;
      if ( i && !setSize( jack, sizes[i-1] ) ) { check( false, "the server gets another size" ); break; }
      test.server = size;
      largest = std::max( i ? largest : test.frames, size );
      wait( i || jack ? 0.5 : 2 );
      const long played = test.played;
      test.begin();
      wait( 1 );
      const long heard = test.heard;
      const long latency = through.getStreamLatency();
      std::cout << "  server " << size << ", streams " << test.frames << ": " << heard << " frames heard, " << test.wrong << " wrong, " << test.missed << " when the system missed a cycle (callbacks late by at most " << test.longest << " cycles); at most "
                << test.most << " behind; " << test.early << " to " << test.late << " ms by the times; latency of the duplex stream "
                << latency << " frames";
      if ( !jack ) std::cout << ", " << test.least * 48 << " to " << test.longestWay * 48 << " by its times";
      for ( long k=0; k<test.wrong && k<8; k++ ) std::cout << ( k ? ", " : "; interruptions: " ) << ( test.jumps[k] ? std::to_string( test.jumps[k] ) + " frames" : "silence" );
      std::cout << std::endl;
      check( test.played - played > 40000 && heard > 40000, "the sound goes on" );
      missed += test.missed;
      check( test.wrong == test.missed, "no frame is lost, repeated or in another channel" );
      check( test.missed <= test.reasons, "one interruption for each time that the system was late" );
      if ( missed > 1 ) {
        again = ++rounds < 3;
        if ( !again ) check( false, "the system was late more than once" );
        else std::cout << "  the system was late more than once: once more" << std::endl;
        break;
      }
      // The input time of a frame is later than its output time by what the
      // duplex stream holds back. The output time also has the way to the
      // device, and so has the latency of the duplex stream.
      const double apart = jack ? ( latency - 2. * player.getStreamLatency() ) / 48 : 0;
      // The time of an input that was late can be that of the next cycle.
      const double cycle = !jack && test.longest > 0 ? std::max( test.frames, size ) / 48. : 0;
      check( std::fabs( test.early - apart ) < 0.1 + cycle && std::fabs( test.late - apart ) < 0.1 + cycle, "the times fit the sound" );
      if ( jack && size == test.frames && i == 0 ) check( test.most == 0, "each stream passes on the input of the same cycle" );
      // A block of the player, what the duplex stream holds back and a block of the recorder.
      else if ( jack ) check( test.most <= 3L * (long) std::max( test.frames, size ), "not more than needed waits" );
      else {
        // A cycle that was missed is in the times, but not in the latency afterwards,
        // and all of them are if the system stood still for longer.
        const double more = test.everLate || missed ? std::max( 2., test.longest + 1 ) * largest : 0;
        check( std::fabs( test.least * 48 - latency ) < 5 + more && std::fabs( test.longestWay * 48 - latency ) < 5 + more, "the latency fits the times" );
        // Just after a cycle that was missed one more can wait, for some blocks.
        if ( latency > largest ) wait( 0.1 );
        check( ( latency > largest ? through.getStreamLatency() : latency ) <= largest, "not more than needed waits" );
        // Then the server can go back to the size that the streams have asked for without a gap.
        // More is only put in when it is needed, because that is a gap. When an input is lost, less waits.
        check( latency >= (long) test.frames - test.gone, "enough waits" );
      }
    }

    // The last block of the player is heard, whatever the size of the cycles is.
    test.stop = true;
    wait( 0.5 );
    // The recorder only gets full blocks.
    std::cout << "  " << test.played - test.last << " frames of the last block were not heard" << std::endl;
    check( test.played - test.last < (long) test.frames, "the output is played to its end" );
    if ( jack ) recorder.closeStream();
    through.closeStream();
    player.closeStream();
    if ( !setSize( jack, jack ? std::to_string( test.frames ) : "0" ) ) return 1;
    wait( 0.3 );
    if ( again ) {
      interleaved--;
      missed = others;
    }
  }
  std::cout << ( failures ? "failed" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
