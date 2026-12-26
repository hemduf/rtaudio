/******************************************/
/*
  streamchain.cpp

  Tests streams of JACK or PipeWire while the server
  gets other buffer sizes. The player gives each frame
  a number, a duplex stream passes them on, and the
  recorder must get all of them, and no later than
  needed. With PipeWire the duplex stream is the
  recorder as well.

  usage: streamchain jack|pipe [frames]...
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

static const long KEPT = 4096; // blocks whose time is kept, enough for two seconds

struct Test {
  bool interleaved;
  unsigned int frames;                 // of the buffers of the streams
  std::atomic<long> played, last;      // frames given by the player, the last number that has arrived
  std::atomic<long> heard, wrong;      // frames that have arrived, and those that do not follow the one before
  std::atomic<long> most;              // frames that the recorder was behind the player
  std::atomic<double> early, late;     // milliseconds from the output time to the input time of the same frame
  std::atomic<bool> stop;
  struct Block { long first; double time; };
  std::vector<Block> times;            // of the blocks of the player
  std::atomic<long> blocks;
  RtAudio *player, *recorder;
  Test( bool i ) : interleaved( i ), frames( 256 ), played( 0 ), last( 0 ), heard( 0 ), wrong( 0 ), most( 0 ), early( 1e9 ), late( -1e9 ),
    stop( false ), times( KEPT ), blocks( 0 ), player( nullptr ), recorder( nullptr ) {}
  void begin( void ) { heard = wrong = most = 0; early = 1e9; late = -1e9; }
  // The server can give another number of frames than that of the stream.
  float &at( void *buffer, unsigned int count, unsigned int frame, unsigned int channel ) const
  {
    return static_cast<float *>( buffer )[interleaved ? 2 * frame + channel : frame + channel * count];
  }
};

static int play( void *output, void *, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Test *test = static_cast<Test *>( data );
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
  for ( unsigned int i=0; i<frames; i++ )
    for ( unsigned int c=0; c<2; c++ ) test->at( output, frames, i, c ) = test->at( input, frames, i, c );
  return 0;
}

static int record( void *, void *input, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Test *test = static_cast<Test *>( data );
  const RtAudio::StreamTimestamps stamps = test->recorder->getStreamTimestamps();
  for ( unsigned int i=0; i<frames; i++ ) {
    const long number = (long) test->at( input, frames, i, 0 );
    if ( number == 0 ) continue; // before the first one, or silence
    test->heard++;
    if ( number != test->last % 1000000 + 1 || test->at( input, frames, i, 1 ) != -test->at( input, frames, i, 0 ) ) test->wrong++;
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
    if ( apart < test->early ) test->early = apart;
    if ( apart > test->late ) test->late = apart;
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
    std::cout << "usage: streamchain jack|pipe [frames]..." << std::endl;
    return 1;
  }
  const bool jack = name == "jack";
  const RtAudio::Api api = RtAudio::getCompiledApiByName( name );
  std::vector<std::string> sizes( argv + 2, argv + argc );
  if ( sizes.empty() ) sizes = { "128", "1024", "64", "512", "256" };
  int failures = 0;
  const auto check = [&]( bool ok, const char *text ) { if ( !ok ) { failures++; std::cout << "  FAILED: " << text << std::endl; } };

  for ( int interleaved=0; interleaved<2; interleaved++ ) {
    std::cout << ( interleaved ? "interleaved" : "as the ports" ) << std::endl;
    Test test( interleaved != 0 );
    RtAudio player( api ), through( api ), recorder( api );
    test.player = &player;
    test.recorder = jack ? &recorder : &through;
    if ( !open( player, "chain-player", "system", nullptr, play, test ) || !open( through, "chain-through", "system", "chain-player", jack ? pass : recordAndPass, test ) ||
         ( jack && !open( recorder, "chain-recorder", nullptr, "chain-through", record, test ) ) ) return 1;
    // A client can only be connected to when it is active.
    if ( player.startStream() || through.startStream() || ( jack && recorder.startStream() ) ) return 1;

    for ( size_t i=0; i<=sizes.size(); i++ ) {
      const unsigned int size = i ? (unsigned int) atoi( sizes[i-1].c_str() ) : test.frames;
      if ( i && !setSize( jack, sizes[i-1] ) ) { check( false, "the server gets another size" ); break; }
      wait( i || jack ? 0.5 : 2 );
      const long played = test.played;
      test.begin();
      wait( 1 );
      const long heard = test.heard;
      std::cout << "  server " << size << ", streams " << test.frames << ": " << heard << " frames heard, " << test.wrong << " wrong; at most "
                << test.most << " behind; " << test.early << " to " << test.late << " ms by the times; latency of the duplex stream "
                << through.getStreamLatency() << " frames" << std::endl;
      check( test.played - played > 40000 && heard > 40000, "the sound goes on" );
      check( test.wrong == 0, "no frame is lost, repeated or in another channel" );
      check( test.late - test.early < 0.1, "the times stay together" );
      // A block of the player, the reserve of the duplex stream and one block of the recorder.
      if ( jack && size == test.frames && i == 0 ) check( test.most == 0, "each stream passes on the input of the same cycle" );
      else check( test.most <= 3L * (long) std::max( test.frames, size ), "not more than needed waits" );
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
  }
  std::cout << ( failures ? "failed" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
