/******************************************/
/*
  piperealtime.cpp

  Tests that PipeWire calls the callback on a thread
  with real-time priority when the user has the right
  to it ("ulimit -r" is not 0). Without the right the
  stream must run all the same. Silence is played.

  usage: piperealtime
  Needs a server with an output.
*/
/******************************************/

#include "RtAudio.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <thread>

static std::atomic<int> calls( 0 ), policy( -1 ), priority( 0 );

static int callback( void *output, void *, unsigned int frames, double, RtAudioStreamStatus, void * )
{
  std::fill( static_cast<float *>( output ), static_cast<float *>( output ) + 2 * frames, 0.f );
  int now = -1;
  sched_param param = {};
  // It can be set a little after the thread has begun.
  if ( pthread_getschedparam( pthread_self(), &now, &param ) == 0 ) {
    policy = now & ~SCHED_RESET_ON_FORK; // PipeWire sets this flag with it
    priority = param.sched_priority;
  }
  calls++;
  return 0;
}

int main()
{
  int failures = 0;
  const auto check = [&]( bool ok, const char *text ) { if ( !ok ) { failures++; std::cout << "FAILED: " << text << std::endl; } };
  rlimit limit = {};
  getrlimit( RLIMIT_RTPRIO, &limit );
  for ( int time=0; time<2; time++ ) { // and for another stream of the program
    calls = 0;
    policy = -1;
    RtAudio audio( RtAudio::LINUX_PIPE );
    RtAudio::StreamParameters output;
    output.deviceId = audio.getDefaultOutputDevice();
    output.nChannels = 2;
    unsigned int frames = 256;
    if ( audio.openStream( &output, nullptr, RTAUDIO_FLOAT32, 48000, &frames, callback, nullptr ) || audio.startStream() ) {
      check( false, "the stream runs" );
      break;
    }
    for ( int i=0; i<100 && calls < 100; i++ ) std::this_thread::sleep_for( std::chrono::milliseconds( 50 ) );
    const bool realTime = policy == SCHED_FIFO || policy == SCHED_RR;
    std::cout << calls << " callbacks, " << ( realTime ? "in real time with priority " + std::to_string( priority ) : "not in real time, policy " + std::to_string( policy ) ) << "; the user may have up to " << limit.rlim_cur << std::endl;
    check( calls >= 100, "the callbacks come" );
    check( realTime || limit.rlim_cur == 0, "the callback runs in real time" );
  }
  std::cout << ( failures ? "FAILED" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
