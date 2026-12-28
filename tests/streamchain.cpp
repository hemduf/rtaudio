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
static const double FULL = 2000000; // both channels of a frame together. Less is silence, or a fade beside it.
static const long FADE = 240;       // frames of the longest fade: 5 ms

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
  // PipeWire can also miss it for the input alone. Then exactly the frames of one cycle are lost.
  std::atomic<double> lateTime;        // when that was the last time, in seconds
  std::atomic<double> longest;         // how long it was after the callback before, in cycles
  std::atomic<double> wrongTime;       // when the last interruption was that has no late callback yet
  std::atomic<bool> sound;             // the last frame was not silence
  std::atomic<bool> known;             // the last interruption is one of the missed ones
  std::atomic<long> quiet;             // frames of silence since the sound, with those that fade into it
  double level;                        // of the last frame, both channels together
  long fall, rise;                     // frames that fade into the silence and back
  double step;                         // of the level in this fade
  std::atomic<long> growing;           // so many frames less than one of the longer cycles wait: silence goes in when the output needs it
  std::atomic<long> grown;             // how often that was
  bool thin;                           // a cycle was lost without silence, so the next silence also fills up for that one
  std::atomic<bool> everLate;          // a callback came late since the streams began
  std::atomic<long> missed;            // interruptions just before or after a late callback
  std::atomic<bool> less;              // an input did not come in its cycle since the streams began, perhaps without an interruption
  double way;                          // of the last block of PipeWire, in milliseconds from the input time to the output time
  Clock::time_point created;
  double called[2];                    // the last callback of the player and of the recorder
  struct Block { long first; double time; };
  std::vector<Block> times;            // of the blocks of the player
  std::atomic<long> blocks;
  RtAudio *player, *recorder;
  Test( bool i, bool p ) : interleaved( i ), pipe( p ), frames( 256 ), played( 0 ), last( 0 ), heard( 0 ), wrong( 0 ), most( 0 ), early( 1e9 ), late( -1e9 ), least( 1e9 ), longestWay( -1e9 ),
    stop( false ), server( 256 ), lateTime( -1 ), longest( 0 ), wrongTime( -1 ), sound( false ), known( true ), quiet( 0 ), level( 0 ), fall( 0 ), rise( 0 ), step( 0 ), growing( 0 ), grown( 0 ), thin( false ), everLate( false ), missed( 0 ), less( false ), way( 0 ), created( Clock::now() ), called{ 0, 0 }, times( KEPT ), blocks( 0 ), player( nullptr ), recorder( nullptr ) {}
  void begin( void ) { heard = wrong = most = missed = grown = 0; longest = 0; wrongTime = -1; early = least = 1e9; late = longestWay = -1e9; }
  double seconds( void ) const { return std::chrono::duration<double>( Clock::now() - created ).count(); }
  void cycle( int side, unsigned int count )
  {
    const double now = seconds(), cycles = ( now - called[side] ) * 48000 / std::max( count, server.load() );
    const bool first = called[side] == 0;
    called[side] = now;
    if ( first || cycles < 1.7 ) return;
    lateTime = now;
    everLate = true;
    if ( wrongTime >= 0 && now - wrongTime < 0.05 && !known ) excuse();
    wrongTime = -1;
    if ( cycles > longest ) longest = cycles;
  }
  void excuse( void ) { known = true; missed++; wrongTime = -1; }
  void interrupted( void )
  {
    wrong++;
    known = false;
    if ( lateTime >= 0 && seconds() - lateTime < 0.05 ) excuse();
    else wrongTime = seconds();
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
    test->at( output, frames, i, 1 ) = (float) FULL - test->at( output, frames, i, 0 );
  }
  test->played = first + frames;
  return test->stop ? 1 : 0;
}

static int pass( void *output, void *input, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Test *test = static_cast<Test *>( data );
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
    const double level = (double) test->at( input, frames, i, 0 ) + test->at( input, frames, i, 1 ), before = test->level;
    test->level = level;
    // A fade goes down by equal steps until it is silent, or up until it is full.
    const double step = level - before, way = step < 0 ? before : FULL - before;
    const auto fades = [&]( long done ) { return done ? std::fabs( step - test->step ) < 1 : std::fabs( step ) * ( FADE + 0.5 ) > way; };
    const bool falls = level > 0 && step < 0 && fades( test->fall ), rises = before >= 0 && step > 0 && level < FULL && fades( test->rise );
    const bool begun = test->fall || test->rise, goesOn = falls || rises || ( fades( 1 ) && ( test->fall ? level == 0 : level == FULL ) );
    if ( falls || rises ) test->step = step;
    if ( ( begun && !goesOn ) || test->at( input, frames, i, 0 ) > test->at( input, frames, i, 1 ) + 1 ) test->interrupted(); // this frame or one before it is damaged. The first channel never has more.
    if ( level == 0 || falls ) { // before the first one, or silence in the sound
      if ( test->sound || test->rise ) {
        test->interrupted();
        test->quiet = 0;
      }
      test->sound = false;
      test->rise = 0;
      test->fall = falls ? test->fall + 1 : 0;
      test->quiet++;
      continue;
    }
    if ( rises ) { // the numbers cannot be read yet
      if ( test->sound ) test->interrupted();
      test->sound = false;
      test->fall = 0;
      test->rise++;
      continue;
    }
    test->fall = 0;
    if ( level < FULL ) { // no part of a fade
      test->interrupted();
      test->rise = 0;
      continue;
    }
    // The first frame after silence is that at the begin of the fade.
    const long read = (long) test->at( input, frames, i, 0 ), number = ( read - test->rise + 999999 ) % 1000000 + 1; // the numbers start again after 1000000
    test->rise = 0;
    test->heard++;
    const long cycle = test->server, expected = test->last % 1000000 + 1;
    const bool jumps = number != expected || level != FULL;
    // After silence, frames can be missing as well. That is the same interruption.
    // The silence that fills the reserve again comes a little sooner than the
    // place of the lost frames, and belongs to the same interruption.
    const bool one = test->pipe && number == expected + cycle, filled = one && !test->known && test->quiet > 0 && test->seconds() - test->wrongTime < 0.1;
    if ( test->sound && jumps && !filled ) {
      test->interrupted();
      test->quiet = 0;
    }
    if ( !test->known && one && test->quiet <= ( test->thin ? 2 : 1 ) * cycle ) test->excuse();
    // Nothing is missing after the silence for longer cycles, and it is as long as it has to be.
    if ( !test->known && test->growing > 0 && !test->sound && number == expected && test->quiet == test->growing ) {
      test->known = true;
      test->wrongTime = -1;
      test->growing = 0;
      test->grown++;
    }
    if ( test->quiet > 0 ) test->thin = false;
    else if ( test->sound && one ) test->thin = true;
    test->sound = true;
    // The whole number: it is less than a second old.
    const long played = test->played;
    long whole = ( played - 1 ) / 1000000 * 1000000 + read;
    if ( whole > played ) whole -= 1000000;
    test->last = whole;
    if ( i > 0 || !stamps.hasInputTime ) continue;
    long block = test->blocks - 1;
    while ( block > 0 && test->times[block % KEPT].first > whole - 1 && block + KEPT / 2 > test->blocks ) block--;
    const Test::Block &from = test->times[block % KEPT];
    if ( from.time == 0 ) continue;
    const double apart = (double) stamps.inputTime / 1e6 - from.time - 1e3 * ( whole - 1 - from.first ) / 48000;
    if ( apart < test->early ) test->early = apart;
    if ( apart > test->late ) test->late = apart;
  }
  test->most = std::max( (long) test->most, test->played - test->last );
  return 0;
}

static int recordAndPass( void *output, void *input, unsigned int frames, double time, RtAudioStreamStatus status, void *data )
{
  Test *test = static_cast<Test *>( data );
  const RtAudio::StreamTimestamps stamps = test->recorder->getStreamTimestamps();
  if ( stamps.hasInputTime && stamps.hasOutputTime ) {
    const double way = ( (double) stamps.outputTime - (double) stamps.inputTime ) / 1e6;
    if ( way < test->least ) test->least = way;
    if ( way > test->longestWay ) test->longestWay = way;
    // The input is newer than it should be by a cycle.
    if ( test->way > 0 && test->way - way > std::min( frames, test->server.load() ) / 96. ) test->less = true;
    test->way = way;
  }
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
  int failures = 0, missed = 0, rounds = 0;
  unsigned int largest = 0;
  const auto check = [&]( bool ok, const char *text ) { if ( !ok ) { failures++; std::cout << "  FAILED: " << text << std::endl; } };

  // A computer that is late more than once says nothing about the streams. Then
  // this part is done again, and that is a failure when it happens three times.
  for ( int interleaved=0; interleaved<2; interleaved++ ) {
    const int others = missed;
    bool again = false;
    std::cout << ( interleaved ? "interleaved" : "as the ports" ) << std::endl;
    if ( !before.empty() && !setSize( jack, before ) ) return 1;
    Test test( interleaved != 0, !jack );
    RtAudio player( api ), through( api ), recorder( api );
    test.player = &player;
    test.recorder = jack ? &recorder : &through;
    if ( !open( player, "chain-player", "system", nullptr, play, test ) || !open( through, "chain-through", "system", "chain-player", jack ? pass : recordAndPass, test ) ||
         ( jack && !open( recorder, "chain-recorder", nullptr, "chain-through", record, test ) ) ) return 1;
    // A client can only be connected to when it is active.
    if ( player.startStream() || through.startStream() || ( jack && recorder.startStream() ) ) return 1;

    for ( size_t i=0; i<=sizes.size(); i++ ) {
      const unsigned int size = i ? (unsigned int) atoi( sizes[i-1].c_str() ) : before.empty() ? test.frames : (unsigned int) atoi( before.c_str() );
      if ( i && !setSize( jack, sizes[i-1] ) ) { check( false, "the server gets another size" ); break; }
      test.server = size;
      largest = std::max( i ? largest : test.frames, size );
      wait( i || jack ? 0.5 : 2 );
      const long played = test.played;
      test.begin();
      test.growing = jack ? 0 : (long) size - through.getStreamLatency();
      wait( 1 );
      const long heard = test.heard;
      const long latency = through.getStreamLatency();
      std::cout << "  server " << size << ", streams " << test.frames << ": " << heard << " frames heard, " << test.wrong << " wrong, " << test.missed << " when the system missed a cycle (callbacks late by at most " << test.longest << " cycles); at most "
                << test.most << " behind; " << test.early << " to " << test.late << " ms by the times; latency of the duplex stream "
                << latency << " frames";
      if ( !jack ) std::cout << ", " << test.least * 48 << " to " << test.longestWay * 48 << " by its times";
      std::cout << std::endl;
      check( test.played - played > 40000 && heard > 40000, "the sound goes on" );
      missed += test.missed;
      check( test.wrong == test.missed + test.grown, "no frame is lost, repeated or in another channel" );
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
      check( std::fabs( test.early - apart ) < 0.1 && std::fabs( test.late - apart ) < 0.1, "the times fit the sound" );
      if ( jack && size == test.frames && i == 0 ) check( test.most == 0, "each stream passes on the input of the same cycle" );
      // A block of the player, what the duplex stream holds back and a block of the recorder.
      else if ( jack ) check( test.most <= 3L * (long) std::max( test.frames, size ), "not more than needed waits" );
      else {
        // One of the longest cycles so far. Each cycle that the output has missed adds one.
        const double more = test.everLate || test.less || missed || test.grown ? 2. * largest : 0;
        check( std::fabs( test.least * 48 - latency ) < 5 + more && std::fabs( test.longestWay * 48 - latency ) < 5 + more, "the latency fits the times" );
        check( latency <= largest + more, "not more than needed waits" );
        // Then the server can go back to the size that the streams have asked for without a gap.
        // More only goes in when it is needed, because that is a gap. Less waits after an input that did not come.
        check( latency >= (long) test.frames || test.less, "enough waits" );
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
