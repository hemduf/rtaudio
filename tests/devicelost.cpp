/******************************************/
/*
  devicelost.cpp

  Opens a device and waits until it is gone. The stream must then be
  closed, and RTAUDIO_DEVICE_DISCONNECT reported once, on a thread that is
  not the one of the audio callback. The program plays only silence.

  usage: devicelost <uid> [output|input|duplex] [running|stopped|restart|start|open|stop] [seconds] [input uid]

  "stopped" does not start the stream. "restart" starts it again after the
  program has read a line, for the APIs that find the loss only then.
  "start" does the same with a stream that has never run.
  "open" opens the stream only then, with the list of devices from before.
  "stop" stops it then, for a device that is lost at this moment.
  Unplug the device when the program prints "ready".
  A duplex stream takes its input from another device if there is a second uid.

  Returns 0 if everything was as it must be.
*/
/******************************************/

#include "RtAudio.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>

struct Events {
  std::atomic<int> callbacks, lost, others, inside;
  std::atomic<bool> insideAtReport;
  std::atomic<std::thread::id> audioThread, reporter;
  std::atomic<int> wrongTimes; // of the callbacks
  RtAudio *audio;
  Events() : callbacks( 0 ), lost( 0 ), others( 0 ), inside( 0 ), insideAtReport( false ), wrongTimes( 0 ), audio( NULL )
  {
    audioThread = std::thread::id();
    reporter = std::thread::id();
  }
};

static int silence( void *output, void * /*input*/, unsigned int frames, double /*time*/,
                    RtAudioStreamStatus /*status*/, void *data )
{
  Events *events = static_cast<Events *>( data );
  events->inside++;
  events->audioThread = std::this_thread::get_id();
  if ( output ) memset( output, 0, frames * 2 * sizeof( float ) );
  // The time stamps are there or absent, also while the device goes.
  const RtAudio::StreamTimestamps times = events->audio->getStreamTimestamps();
  if ( times.hasOutputTime != ( times.outputTime != 0 ) || times.hasInputTime != ( times.inputTime != 0 ) ) events->wrongTimes++;
  events->callbacks++;
  events->inside--;
  return 0;
}

template <typename Condition> static bool waitFor( Condition condition, double seconds )
{
  const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>( seconds );
  while ( !condition() ) {
    if ( std::chrono::steady_clock::now() > end ) return false;
    std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
  }
  return true;
}

static int failures = 0;
#define CHECK( condition ) \
  do { if ( !( condition ) ) { failures++; std::cout << "FAILED, line " << __LINE__ << ": " #condition << std::endl; } } while ( 0 )

int main( int argc, char *argv[] )
{
  if ( argc < 2 ) {
    std::cout << "usage: devicelost <uid> [output|input|duplex] [running|stopped|restart|start|open|stop] [seconds] [input uid]\n";
    return 2;
  }
  const std::string uid = argv[1];
  const std::string direction = argc > 2 ? argv[2] : "output";
  const bool input = direction != "output", output = direction != "input";
  const std::string mode = argc > 3 ? argv[3] : "running";
  const double seconds = argc > 4 ? atof( argv[4] ) : 30.0;

  Events events;
  RtAudio audio( RtAudio::UNSPECIFIED, [&events]( RtAudioErrorType type, const std::string &text ) {
    std::cout << "error callback, type " << type << ": " << text << std::endl;
    if ( type != RTAUDIO_DEVICE_DISCONNECT ) { events.others++; return; }
    events.insideAtReport = events.inside > 0;
    events.reporter = std::this_thread::get_id();
    events.lost++;
  } );

  const std::string inputUid = argc > 5 ? argv[5] : uid;

  RtAudio::StreamParameters parameters, inputParameters;
  bool foundOutput = !output, foundInput = !input;
  for ( unsigned int id : audio.getDeviceIds() ) {
    const RtAudio::DeviceInfo info = audio.getDeviceInfo( id );
    std::cout << "device " << info.uid << " = " << info.name << std::endl;
    if ( output && info.uid == uid && info.outputChannels > 0 ) {
      parameters.deviceId = id;
      parameters.nChannels = 2;
      foundOutput = true;
    }
    if ( input && info.uid == ( output ? inputUid : uid ) && info.inputChannels > 0 ) {
      inputParameters.deviceId = id;
      inputParameters.nChannels = 2;
      foundInput = true;
    }
  }
  if ( !foundOutput || !foundInput ) {
    std::cout << "no device " << uid << std::endl;
    return 77;
  }
  events.others = 0;

  events.audio = &audio;
  unsigned int frames = 256;
  if ( mode == "open" ) {
    std::cout << "ready" << std::endl;
    std::string line;
    std::getline( std::cin, line );
  }
  const RtAudioErrorType opened = audio.openStream( output ? &parameters : NULL, input ? &inputParameters : NULL, RTAUDIO_FLOAT32,
                                                    48000, &frames, silence, &events );
  if ( mode == "open" && opened != RTAUDIO_NO_ERROR ) {
    std::cout << "openStream() has told it" << std::endl << ( audio.isStreamOpen() ? "failed" : "passed" ) << std::endl;
    return audio.isStreamOpen() ? 1 : 0;
  }
  CHECK( opened == RTAUDIO_NO_ERROR );
  if ( failures ) return 1;
  if ( mode != "stopped" && mode != "start" && mode != "open" ) {
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( waitFor( [&] { return events.callbacks > 10; }, 5 ) );
    CHECK( audio.isStreamRunning() );
  }
  if ( mode == "restart" ) {
    CHECK( audio.stopStream() == RTAUDIO_NO_ERROR );
  }
  if ( mode != "open" ) {
    std::this_thread::sleep_for( std::chrono::milliseconds( 300 ) );
    CHECK( events.lost == 0 );
    std::cout << "ready" << std::endl;
  }
  if ( mode == "restart" || mode == "start" || mode == "open" ) {
    std::string line;
    if ( mode != "open" ) std::getline( std::cin, line );
    if ( audio.isStreamOpen() ) {
      const RtAudioErrorType result = audio.startStream();
      CHECK( result == RTAUDIO_NO_ERROR || result == RTAUDIO_DEVICE_DISCONNECT );
    }
  }

  if ( mode == "stop" ) {
    std::string line;
    std::getline( std::cin, line );
    const RtAudioErrorType result = audio.stopStream();
    CHECK( result == RTAUDIO_NO_ERROR || result == RTAUDIO_DEVICE_DISCONNECT );
  }

  const auto start = std::chrono::steady_clock::now();
  CHECK( waitFor( [&] { return events.lost > 0; }, seconds ) );
  std::cout << "reported after "
            << std::chrono::duration<double>( std::chrono::steady_clock::now() - start ).count() << " s" << std::endl;

  const int callbacks = events.callbacks;
  CHECK( !audio.isStreamOpen() );
  CHECK( !audio.isStreamRunning() );
  CHECK( !events.insideAtReport );
  CHECK( events.reporter.load() != events.audioThread.load() );
  std::this_thread::sleep_for( std::chrono::milliseconds( 300 ) );
  CHECK( events.callbacks == callbacks );
  CHECK( events.wrongTimes == 0 );
  CHECK( events.lost == 1 );

  // The object can still be used.
  audio.getDeviceIds();
  CHECK( audio.stopStream() == RTAUDIO_WARNING );

  std::cout << ( failures ? "failed" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
