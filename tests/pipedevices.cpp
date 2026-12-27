/******************************************/
/*
  pipedevices.cpp

  Prints what RtAudio says about the PipeWire devices,
  for pipedevices.sh, which has a server of its own and
  knows what has to be there.

  usage: pipedevices list    prints the list, and once
                             more for each line that it reads
         pipedevices open <uid> <output|input>
                             plays silence there or records
                             until it reads a line
         pipedevices repeat  makes lists until the server
                             ends, which must be told
*/
/******************************************/

#include "RtAudio.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <vector>

static int silence( void *output, void *, unsigned int frames, double, RtAudioStreamStatus, void *calls )
{
  if ( output ) std::fill_n( static_cast<float *>( output ), 2 * frames, 0.0f );
  ++*static_cast<std::atomic<int> *>( calls );
  return 0;
}

int main( int argc, char *argv[] )
{
  const std::string mode = argc > 1 ? argv[1] : "list";
  int errors = 0;
  RtAudio audio( RtAudio::LINUX_PIPE, [&errors]( RtAudioErrorType type, const std::string &text ) {
    errors++;
    std::cout << "error " << type << ": " << text << std::endl;
  } );

  if ( mode == "repeat" ) {
    std::cout << "ready" << std::endl;
    unsigned long lists = 0;
    for ( ; errors == 0; lists++ ) audio.getDeviceIds();
    std::cout << lists << " lists" << std::endl;
    errors = 0;
    const size_t left = audio.getDeviceIds().size();
    if ( left > 0 || errors != 1 ) std::cout << "FAILED: " << left << " devices without a server, " << errors << " errors" << std::endl;
    return left > 0 || errors != 1;
  }

  if ( mode == "open" ) {
    RtAudio::StreamParameters parameters;
    for ( unsigned int id : audio.getDeviceIds() )
      if ( audio.getDeviceInfo( id ).uid == argv[2] ) parameters.deviceId = id;
    parameters.nChannels = 2;
    const bool input = std::string( argv[3] ) == "input";
    std::atomic<int> calls( 0 );
    unsigned int frames = 512;
    if ( audio.openStream( input ? NULL : &parameters, input ? &parameters : NULL, RTAUDIO_FLOAT32, 48000, &frames, silence, &calls ) || audio.startStream() ) return 1;
    std::cout << "ready" << std::endl;
    std::string line;
    std::getline( std::cin, line );
    // The first one comes a moment after the connection.
    for ( int i=0; i<200 && calls == 0; i++ ) std::this_thread::sleep_for( std::chrono::milliseconds( 10 ) );
    audio.closeStream();
    std::cout << calls << " callbacks" << std::endl;
    return errors > 0 || calls == 0;
  }

  int failures = 0;
  std::map<std::string, unsigned int> before;
  std::map<unsigned int, std::string> all;
  std::string line;
  do {
    std::map<std::string, unsigned int> now;
    for ( unsigned int id : audio.getDeviceIds() ) {
      const RtAudio::DeviceInfo info = audio.getDeviceInfo( id );
      std::cout << info.uid << "|" << info.name << "|" << info.outputChannels << " out|" << info.inputChannels << " in|" << info.duplexChannels
                << " duplex|" << ( info.isDefaultOutput ? "default output" : "" ) << ( info.isDefaultInput ? "default input" : "" ) << std::endl;
      // A device keeps its number while it is there, and no other one ever gets it.
      if ( ( before.count( info.uid ) && before[info.uid] != id ) || ( all.count( id ) && all[id] != info.uid ) ||
           now.count( info.uid ) || info.sampleRates.empty() || info.nativeFormats == 0 ) {
        failures++;
        std::cout << "FAILED: number " << id << " of " << info.uid << std::endl;
      }
      now[info.uid] = id;
      all[id] = info.uid;
    }
    before = now;
    std::cout << "end" << std::endl;
  } while ( std::getline( std::cin, line ) );
  return failures || errors;
}
