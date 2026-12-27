#include "RtAudio.h"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <thread>
static int cb( void *o, void *, unsigned int n, double, RtAudioStreamStatus, void *d ) { if ( o ) memset( o, 0, n * 8 ); ++*static_cast<std::atomic<int> *>( d ); return 0; }
static void ms( int t ) { std::this_thread::sleep_for( std::chrono::milliseconds( t ) ); }
int main( int argc, char **argv ) {
  const std::string what = argv[1]; const int pause = atoi( argv[2] );
  std::atomic<int> x( 0 );
  RtAudio a( RtAudio::LINUX_PIPE );
  RtAudio::StreamParameters p; p.deviceId = a.getDefaultOutputDevice(); p.nChannels = 2; unsigned int n = 256;
  const char *play = "timeout 6 pw-play silence.wav > /dev/null 2>&1; r=$?; [ $r = 0 ] && echo 'RESULT     another program plays 1 s to its end' || echo \"RESULT     another program does not play (exit $r)\"";
  std::cout << "RESULT  " << what << ", pause " << pause << " ms" << std::endl;
  if ( what == "none" ) { std::system( play ); return 0; }
  if ( a.openStream( &p, NULL, RTAUDIO_FLOAT32, 48000, &n, cb, &x ) ) return 2;
  if ( what == "opened" ) { ms( pause ); std::system( play ); return 0; }
  if ( what == "during" ) { std::system( "timeout 9 pw-play long.wav > /dev/null 2>&1; echo RESULT     the program that played before the stop: exit $? > during.txt &" ); ms( 500 ); }
  a.startStream(); ms( 500 ); std::cout << "RESULT     callbacks " << x << std::endl; a.stopStream();
  ms( pause );
  std::system( play );
  if ( what == "during" ) { ms( 5000 ); std::system( "cat during.txt" ); }
  a.closeStream(); std::system( "echo 'RESULT     after closeStream():'" ); std::system( play );
}
