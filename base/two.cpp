#include "RtAudio.h"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <thread>
static int cb( void *o, void *, unsigned int n, double, RtAudioStreamStatus, void *d ) { if ( o ) memset( o, 0, n * 8 ); ++*static_cast<std::atomic<int> *>( d ); return 0; }
static void ms( int t ) { std::this_thread::sleep_for( std::chrono::milliseconds( t ) ); }
static bool open( RtAudio &a, std::atomic<int> &c ) { RtAudio::StreamParameters p; p.deviceId = a.getDefaultOutputDevice(); p.nChannels = 2; unsigned int n = 256; return !a.openStream( &p, NULL, RTAUDIO_FLOAT32, 48000, &n, cb, &c ); }
static int calls( std::atomic<int> &c, int limit ) { const int b = c; for ( int t=0; t<limit; t++ ) { if ( c > b ) return t; ms( 1 ); } return -1; }
int main( int argc, char **argv ) {
  const int cycles = atoi( argv[1] ); // stops of the first stream before
  int bad = 0;
  for ( int i=0; i<12; i++ ) {
    std::atomic<int> x( 0 ), y( 0 );
    std::unique_ptr<RtAudio> a( new RtAudio( RtAudio::LINUX_PIPE ) ), b;
    if ( !open( *a, x ) ) return 2;
    for ( int k=0; k<cycles; k++ ) { a->startStream(); calls( x, 3000 ); a->abortStream(); }
    a->startStream(); const int first = calls( x, 5000 );
    b.reset( new RtAudio( RtAudio::LINUX_PIPE ) );
    if ( !open( *b, y ) ) return 3;
    if ( i % 3 == 1 ) ms( 300 );
    a->stopStream();
    if ( i % 3 == 2 ) ms( 300 );
    b->startStream();
    const int t = calls( y, 5000 );
    std::cout << "RESULT cycles " << cycles << " way " << i % 3 << ": first stream after " << first << " ms, second after " << t << " ms" << std::endl;
    if ( t < 0 ) {
      bad++;
      std::system( "pw-top -b -n 2 | tail -12; wpctl status | sed -n '/Audio/,/Video/p'" );
      std::cout << "RESULT   10 s more: " << calls( y, 10000 ) << std::endl;
      a->startStream(); std::cout << "RESULT   the first one started again: " << calls( x, 5000 ) << ", the second " << calls( y, 5000 ) << std::endl;
    }
  }
  std::cout << "RESULT bad " << bad << " of 12" << std::endl;
}
