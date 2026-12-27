/******************************************/
/*
  devicelost.cpp

  Opens a device and waits until it is gone. The stream must then be
  closed, and RTAUDIO_DEVICE_DISCONNECT reported once, on a thread that is
  not the one of the audio callback. The program plays only silence.

  usage: devicelost <uid> [output|input|duplex] [running|stopped|restart|ended|start|open|stop|stops|closes] [seconds] [input uid]

  "stopped" does not start the stream. "restart" starts it again after the
  program has read a line, for the APIs that find the loss only then.
  "ended" is the same after a stop by the result of the callback. When the
  line is "runs", the device is still there, and callbacks must come again.
  "start" does the same with a stream that has never run.
  "open" opens the stream only then, with the list of devices from before.
  "stop" stops it then, for a device that is lost at this moment.
  "stops" stops and starts it from then on, again and again, until the device
  is lost, and "closes" closes and opens it.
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
  std::atomic<int> callbacks, lost, others, inside, result, slow;
  std::atomic<bool> insideAtReport;
  std::atomic<std::thread::id> audioThread, reporter;
  std::atomic<int> wrongTimes; // of the callbacks
  RtAudio *audio;
  Events() : callbacks( 0 ), lost( 0 ), others( 0 ), inside( 0 ), result( 0 ), slow( 0 ), insideAtReport( false ), wrongTimes( 0 ), audio( NULL )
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
  const int slow = events->slow.exchange( 0 ); // only one
  if ( slow > 0 ) std::this_thread::sleep_for( std::chrono::milliseconds( slow ) );
  events->callbacks++;
  events->inside--;
  return events->result;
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

static std::atomic<int> failures( 0 );
#define CHECK( condition ) \
  do { if ( !( condition ) ) { failures++; std::cout << "FAILED, line " << __LINE__ << ": " #condition << std::endl; } } while ( 0 )

int main( int argc, char *argv[] )
{
  if ( argc < 2 ) {
    std::cout << "usage: devicelost <uid> [output|input|duplex] [running|stopped|restart|ended|start|open|stop|stops|closes] [seconds] [input uid]\n";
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
    CHECK( !text.empty() );
    if ( type != RTAUDIO_DEVICE_DISCONNECT ) { events.others++; return; }
    events.insideAtReport = events.inside > 0;
    events.reporter = std::this_thread::get_id();
    events.lost++;
  } );

  const std::string inputUid = argc > 5 ? argv[5] : uid;

  RtAudio::StreamParameters parameters, inputParameters;
  bool foundOutput = !output, foundInput = !input;
  const auto isThere = [&]( const std::string &wanted ) {
    for ( unsigned int id : audio.getDeviceIds() )
      if ( audio.getDeviceInfo( id ).uid == wanted ) return true;
    return false;
  };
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
    CHECK( !audio.isStreamOpen() );
    std::cout << "openStream() has told it" << std::endl << ( failures ? "failed" : "passed" ) << std::endl;
    return failures ? 1 : 0;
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
  if ( mode == "ended" ) {
    events.result = 1;
    CHECK( waitFor( [&] { return !audio.isStreamRunning(); }, 5 ) );
    events.result = 0;
  }
  if ( mode == "restart" || mode == "ended" ) CHECK( audio.waitForCallbackEnd( 5000 ) );
  const int stopped = events.callbacks;
  if ( mode != "open" ) {
    std::this_thread::sleep_for( std::chrono::milliseconds( 300 ) );
    CHECK( events.lost == 0 );
    std::cout << "ready" << std::endl;
  }
  if ( mode == "restart" || mode == "ended" || mode == "start" || mode == "open" ) {
    std::string line;
    if ( mode != "open" ) std::getline( std::cin, line );
    if ( mode == "restart" || mode == "ended" ) CHECK( events.callbacks == stopped );
    if ( audio.isStreamOpen() ) {
      const RtAudioErrorType result = audio.startStream();
      CHECK( result == RTAUDIO_NO_ERROR || ( result == RTAUDIO_DEVICE_DISCONNECT && line != "runs" ) );
    }
    if ( line == "runs" ) CHECK( waitFor( [&] { return events.callbacks > stopped + 100; }, 5 ) );
  }

  if ( mode == "stop" ) {
    std::string line;
    std::getline( std::cin, line );
    const RtAudioErrorType result = audio.stopStream();
    // The loss can also have come first, and closed the stream.
    CHECK( result == RTAUDIO_NO_ERROR || result == RTAUDIO_DEVICE_DISCONNECT || ( result == RTAUDIO_WARNING && !audio.isStreamOpen() ) );
  }

  // The application stops and starts, or closes and opens, again and again. The
  // device goes away somewhere in these rounds. These calls wait for a callback
  // that still runs, so one that takes long brings the loss into the call.
  if ( mode == "stops" || mode == "closes" ) {
    std::string line;
    std::getline( std::cin, line );
    const auto begin = std::chrono::steady_clock::now();
    const auto passed = []( std::chrono::steady_clock::time_point from ) { return std::chrono::duration<double>( std::chrono::steady_clock::now() - from ).count(); };
    // The loss can also have come first, and closed the stream.
    const auto good = [&]( RtAudioErrorType result ) {
      return result == RTAUDIO_NO_ERROR || result == RTAUDIO_DEVICE_DISCONNECT || ( result == RTAUDIO_WARNING && !audio.isStreamOpen() );
    };
    double ending = 0, starting = 0;
    int rounds = 0;
    bool gone = false;
    while ( !gone && !events.lost && passed( begin ) < seconds ) {
      std::this_thread::sleep_for( std::chrono::milliseconds( rounds % 4 ) );
      if ( rounds % 4 ) {
        events.slow = 30;
        waitFor( [&] { return events.slow == 0 || events.lost > 0; }, 0.1 );
      }
      const int others = events.others;
      const auto call = std::chrono::steady_clock::now();
      if ( mode == "stops" ) CHECK( good( audio.stopStream() ) );
      else audio.closeStream();
      ending += passed( call );
      events.slow = 0;
      rounds++;
      CHECK( audio.waitForCallbackEnd( 5000 ) );
      const int before = events.callbacks, reports = events.lost;
      if ( rounds % 8 == 0 ) std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) ); // some buffers
      CHECK( events.callbacks == before );
      if ( mode == "closes" ) {
        // RtAudio has closed it before, and reports that now.
        if ( events.others > others ) {
          CHECK( waitFor( [&] { return events.lost > 0; }, 5 ) );
          break;
        }
        CHECK( events.lost == reports && reports == 0 ); // the application has closed it
        gone = audio.openStream( output ? &parameters : NULL, input ? &inputParameters : NULL, RTAUDIO_FLOAT32, 48000, &frames, silence, &events ) != RTAUDIO_NO_ERROR;
        if ( gone ) { // and not only for openStream()
          CHECK( waitFor( [&] { return !isThere( uid ) || ( output && input && !isThere( inputUid ) ); }, 2 ) );
          break;
        }
      }
      const auto start = std::chrono::steady_clock::now();
      const RtAudioErrorType started = audio.startStream();
      starting += passed( start );
      CHECK( good( started ) );
      if ( started != RTAUDIO_NO_ERROR ) { // the loss is on its way
        CHECK( waitFor( [&] { return events.lost > 0; }, 5 ) );
      }
      else if ( rounds % 8 == 0 ) CHECK( waitFor( [&] { return events.callbacks > before || events.lost > 0; }, 5 ) );
    }
    std::cout << rounds << " times, " << (int) ( 100 * ending / passed( begin ) ) << " % of the time in " << ( mode == "stops" ? "stopStream()" : "closeStream()" ) << ", "
              << (int) ( 100 * starting / passed( begin ) ) << " % in startStream()" << std::endl;
    CHECK( rounds > 3 );
    if ( mode == "closes" ) {
      CHECK( gone || events.lost );
      std::cout << ( events.lost ? "reported" : "openStream() has told it" ) << std::endl;
      std::this_thread::sleep_for( std::chrono::milliseconds( 300 ) );
      CHECK( events.lost <= 1 && !audio.isStreamOpen() && !events.insideAtReport );
      CHECK( events.lost == 0 || events.reporter.load() != events.audioThread.load() );
      CHECK( events.wrongTimes == 0 );
      audio.getDeviceIds();
      std::cout << ( failures ? "failed" : "passed" ) << std::endl;
      return failures ? 1 : 0;
    }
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
