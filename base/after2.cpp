// after <api>: how often a callback still runs when stopStream() or abortStream() has returned
#include "RtAudio.h"
#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <thread>
static std::atomic<int> inside( 0 ), run( 0 ), old( 0 ), calls( 0 );
static int cb( void *out, void *, unsigned int n, double, RtAudioStreamStatus, void * )
{ inside++; const int r = run; std::memset( out, 0, n * 8 ); std::this_thread::sleep_for( std::chrono::milliseconds( 2 ) ); if ( r != run ) old++; calls++; inside--; return 0; }
int main( int, char **argv )
{
  RtAudio audio( RtAudio::getCompiledApiByName( argv[1] ), []( RtAudioErrorType, const std::string &s ) { std::cout << s << std::endl; } );
  RtAudio::StreamParameters p; p.deviceId = audio.getDefaultOutputDevice(); p.nChannels = 2; unsigned int frames = 256;
  std::cout << audio.getDeviceInfo( p.deviceId ).name << std::endl; if ( audio.openStream( &p, NULL, RTAUDIO_FLOAT32, audio.getDeviceInfo( p.deviceId ).preferredSampleRate, &frames, cb ) ) return 1;
  int ran = 0; const int n = 200;
  for ( int i=0; i<n; i++ ) {
    run++; audio.startStream(); const int before = calls; for ( int k=0; k<500 && calls < before + 2; k++ ) std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
    std::this_thread::sleep_for( std::chrono::microseconds( i * 37 % 5000 ) );
    if ( i % 2 ) audio.abortStream(); else audio.stopStream();
    if ( inside > 0 ) ran++;
  }
  std::cout << "RESULT " << argv[1] << ": of " << n << " stops, " << ran << " with a callback that still ran, " << old << " callbacks reached the next start" << std::endl;
}
