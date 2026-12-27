// what a stopped stream costs: wakeups and time of all threads of the program in 10 s
#include "RtAudio.h"
#include <chrono>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <iostream>
#include <thread>
#include <sys/resource.h>
#include <unistd.h>
static int cb( void *o, void *, unsigned int n, double, RtAudioStreamStatus, void * ) { memset( o, 0, n * 8 ); return 0; }
static long wakes( int &threads ) { long sum = 0; threads = 0; DIR *d = opendir( "/proc/self/task" ); while ( dirent *e = readdir( d ) ) { if ( e->d_name[0] == '.' ) continue; threads++; std::ifstream f( std::string( "/proc/self/task/" ) + e->d_name + "/status" ); std::string l; while ( std::getline( f, l ) ) if ( l.find( "voluntary_ctxt" ) == 0 ) sum += atol( l.c_str() + 24 ); } closedir( d ); return sum; }
static double cpu() { rusage u; getrusage( RUSAGE_SELF, &u ); return u.ru_utime.tv_sec + u.ru_stime.tv_sec + ( u.ru_utime.tv_usec + u.ru_stime.tv_usec ) / 1e6; }
int main() {
  RtAudio a( RtAudio::LINUX_PIPE ); RtAudio::StreamParameters p; p.deviceId = a.getDefaultOutputDevice(); p.nChannels = 2; unsigned int n = 256;
  if ( a.openStream( &p, NULL, RTAUDIO_FLOAT32, 48000, &n, cb ) ) return 1;
  a.startStream(); sleep( 1 );
  for ( int k=0; k<2; k++ ) {
    if ( k ) a.stopStream();
    sleep( 1 ); int t; const long w = wakes( t ); const double c = cpu(); sleep( 10 );
    int t2; const long w2 = wakes( t2 ); std::cout << "RESULT " << ( k ? "stopped" : "running" ) << ": " << t2 << " threads, " << ( w2 - w ) / 10. << " wakeups and " << ( cpu() - c ) * 100 << " ms of CPU time per second" << std::endl;
  }
}
