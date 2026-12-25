/******************************************/
/*
  jackblocks.cpp

  Tests streams of JACK while the server gets other
  buffer sizes. The player gives each frame a number,
  a duplex stream passes them on, and the recorder
  must get all of them in one cycle of the server,
  without a buffer of delay for each stream.

  usage: jackblocks [frames]...
    frames = the buffer sizes that the server gets, one
      after the other (default = 128 1024 64 512 256).
      Needs the program jack_bufsize and a server that
      has nothing else to do.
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

static const unsigned int KEPT = 4096; // blocks whose time is kept, enough for two seconds

struct Test {
  bool interleaved;
  unsigned int frames;                 // of the buffers of the streams
  std::atomic<long> played, last;      // frames given by the player, the last number that has arrived
  std::atomic<long> heard, wrong;      // frames that have arrived, and those that do not follow the one before
  std::atomic<long> most;              // frames that the recorder was behind the player
  std::atomic<double> early, late;     // milliseconds from the output time to the input time of the same frame
  std::atomic<bool> stop;
  std::vector<double> times;           // of the blocks of the player
  RtAudio *player, *recorder;
  Test( bool i ) : interleaved( i ), frames( 256 ), played( 0 ), last( 0 ), heard( 0 ), wrong( 0 ), most( 0 ), early( 1e9 ), late( -1e9 ),
    stop( false ), times( KEPT, 0.0 ), player( nullptr ), recorder( nullptr ) {}
  void begin( void ) { heard = wrong = most = 0; early = 1e9; late = -1e9; }
  float &at( void *buffer, unsigned int frame, unsigned int channel ) const
  {
    return static_cast<float *>( buffer )[interleaved ? 2 * frame + channel : frame + channel * frames];
  }
};

static int play( void *output, void *, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Test *test = static_cast<Test *>( data );
  const RtAudio::StreamTimestamps stamps = test->player->getStreamTimestamps();
  const long first = test->played;
  test->times[( first / frames ) % KEPT] = stamps.hasOutputTime ? stamps.outputTime / 1e6 : 0;
  for ( unsigned int i=0; i<frames; i++ ) {
    test->at( output, i, 0 ) = (float) ( ( first + i ) % 1000000 + 1 );
    test->at( output, i, 1 ) = -test->at( output, i, 0 );
  }
  test->played = first + frames;
  return test->stop ? 1 : 0;
}

static int pass( void *output, void *input, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Test *test = static_cast<Test *>( data );
  for ( unsigned int i=0; i<frames; i++ )
    for ( unsigned int c=0; c<2; c++ ) test->at( output, i, c ) = test->at( input, i, c );
  return 0;
}

static int record( void *, void *input, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Test *test = static_cast<Test *>( data );
  const RtAudio::StreamTimestamps stamps = test->recorder->getStreamTimestamps();
  for ( unsigned int i=0; i<frames; i++ ) {
    const long number = (long) test->at( input, i, 0 );
    if ( number == 0 ) continue; // before the first one, or silence
    test->heard++;
    if ( number != test->last % 1000000 + 1 || test->at( input, i, 1 ) != -test->at( input, i, 0 ) ) test->wrong++;
    // The whole number: it is less than a second old.
    const long played = test->played;
    long whole = ( played - 1 ) / 1000000 * 1000000 + number;
    if ( whole > played ) whole -= 1000000;
    test->last = whole;
    if ( i > 0 || !stamps.hasInputTime ) continue;
    const double time = test->times[( ( whole - 1 ) / frames ) % KEPT];
    if ( time == 0 ) continue;
    const double apart = (double) stamps.inputTime / 1e6 - time - 1e3 * ( ( whole - 1 ) % frames ) / 48000;
    if ( apart < test->early ) test->early = apart;
    if ( apart > test->late ) test->late = apart;
  }
  test->most = std::max( (long) test->most, test->played - test->last );
  return 0;
}

static unsigned int device( RtAudio &audio, const std::string &name )
{
  for ( unsigned int id : audio.getDeviceIds() )
    if ( audio.getDeviceInfo( id ).name.find( name ) == 0 ) return id;
  return 0;
}

static bool open( RtAudio &audio, const char *name, const char *to, const char *from, RtAudioCallback callback, Test &test )
{
  RtAudio::StreamParameters output, input;
  output.nChannels = input.nChannels = 2;
  output.deviceId = to ? device( audio, to ) : 0;
  input.deviceId = from ? device( audio, from ) : 0;
  RtAudio::StreamOptions options;
  options.streamName = name;
  if ( !test.interleaved ) options.flags = RTAUDIO_NONINTERLEAVED;
  unsigned int frames = test.frames;
  if ( audio.openStream( to ? &output : nullptr, from ? &input : nullptr, RTAUDIO_FLOAT32, 48000, &frames, callback, &test, &options ) ) return false;
  test.frames = frames;
  return true;
}

static void wait( double seconds ) { std::this_thread::sleep_for( std::chrono::duration<double>( seconds ) ); }

int main( int argc, char *argv[] )
{
  std::vector<std::string> sizes( argv + 1, argv + argc );
  if ( sizes.empty() ) sizes = { "128", "1024", "64", "512", "256" };
  int failures = 0;
  const auto check = [&]( bool ok, const char *text ) { if ( !ok ) { failures++; std::cout << "  FAILED: " << text << std::endl; } };

  for ( int interleaved=0; interleaved<2; interleaved++ ) {
    std::cout << ( interleaved ? "interleaved" : "as the ports" ) << std::endl;
    Test test( interleaved != 0 );
    RtAudio player( RtAudio::UNIX_JACK ), through( RtAudio::UNIX_JACK ), recorder( RtAudio::UNIX_JACK );
    test.player = &player;
    test.recorder = &recorder;
    if ( !open( player, "blocks-player", "system", nullptr, play, test ) || !open( through, "blocks-through", "system", "blocks-player", pass, test ) ||
         !open( recorder, "blocks-recorder", nullptr, "blocks-through", record, test ) ) return 1;
    // A client can only be connected to when it is active.
    if ( player.startStream() || through.startStream() || recorder.startStream() ) return 1;

    for ( size_t i=0; i<=sizes.size(); i++ ) {
      const unsigned int size = i ? (unsigned int) atoi( sizes[i-1].c_str() ) : test.frames;
      if ( i && std::system( ( "jack_bufsize " + sizes[i-1] + " > /dev/null 2>&1" ).c_str() ) != 0 ) { check( false, "jack_bufsize" ); break; }
      wait( 0.5 );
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
      if ( size == test.frames && i == 0 ) check( test.most == 0, "each stream passes on the input of the same cycle" );
      else check( test.most <= 3L * (long) std::max( test.frames, size ), "not more than needed waits" );
    }

    // The last block of the player is heard, whatever the size of the cycles is.
    test.stop = true;
    wait( 0.5 );
    // The recorder only gets full blocks.
    std::cout << "  " << test.played - test.last << " frames of the last block were not heard" << std::endl;
    check( test.played - test.last < (long) test.frames, "the output is played to its end" );
    recorder.closeStream();
    through.closeStream();
    player.closeStream();
    if ( std::system( ( "jack_bufsize " + std::to_string( test.frames ) + " > /dev/null 2>&1" ).c_str() ) != 0 ) return 1;
    wait( 0.3 );
  }
  std::cout << ( failures ? "failed" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
