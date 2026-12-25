// gaps <out|dup> <frames> <streams> <seconds> [rounds partial,both,fill ...]: gaps of the output, and the cycles before the first ones
#include "RtAudio.h"
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
struct GapRow { double t; int kind; unsigned a, b, c; };
extern __declspec(dllimport) GapRow g_rows[4096]; extern __declspec(dllimport) unsigned long long g_row; extern __declspec(dllimport) int g_gaps;
extern __declspec(dllimport) int g_partial, g_both, g_fill; extern __declspec(dllimport) double g_level, g_levels, g_least;
struct SecondRow { double level, inLow, inHigh, outLow, outHigh; }; extern __declspec(dllimport) SecondRow g_seconds[4000]; extern __declspec(dllimport) double g_begin;
extern __declspec(dllimport) double g_gapTime[100000]; extern __declspec(dllimport) void ( *g_onGap )();
static int printed = 0, maxPrint = 12; static double begin; static double lastCall, worst; static long calls;
static GapRow saved[40][60]; static int savedRows[40]; static double savedWorst[40];
static double now() { LARGE_INTEGER c, f; QueryPerformanceCounter( &c ); QueryPerformanceFrequency( &f ); return 1e3 * c.QuadPart / f.QuadPart; }
static void onGap() {
  if ( printed >= maxPrint ) return;
  int n = (int) std::min( g_row, 45ull ); for ( int i=0; i<n; i++ ) saved[printed][i] = g_rows[( g_row - n + i ) % 4096];
  savedRows[printed++] = n;
}
static int callback( void *out, void *, unsigned int n, double, RtAudioStreamStatus, void * ) { memset( out, 0, n * 8 ); calls++; return 0; }
struct Sum { int streams, withGap, gaps, later; double level, levels, least; };
static void run( const char *mode, const char *frames, int streams, double seconds, const char *name, Sum &sum ) {
  const bool dup = !strcmp( mode, "dup" ); g_onGap = onGap;
  for ( int s=0; s<streams; s++ ) {
    RtAudio a( RtAudio::WINDOWS_WASAPI ); RtAudio::StreamParameters o, i; o.deviceId = a.getDefaultOutputDevice(); i.deviceId = a.getDefaultInputDevice(); o.nChannels = i.nChannels = 2;
    unsigned int n = atoi( frames ); g_gaps = 0; g_begin = 0; g_row = 0; calls = 0; printed = 0; maxPrint = sum.gaps > 60 ? 0 : 3; g_level = g_levels = 0; g_least = 1e9;
    if ( a.openStream( &o, dup ? &i : 0, RTAUDIO_FLOAT32, 48000, &n, callback ) ) { printf( "no stream\n" ); return; }
    const double t = now(); if ( a.startStream() ) return;
    Sleep( (DWORD) ( seconds * 1000 ) ); a.closeStream();
    const int g = g_gaps; sum.streams++; sum.gaps += g; if ( g ) sum.withGap++; sum.level += g_level; sum.levels += g_levels; sum.least = std::min( sum.least, g_least );
    printf( "STREAM %s %s %u %.0f s: %d gaps, %ld callbacks, level %.0f least %.0f, at ms", name, mode, n, seconds, g, calls, g_level / std::max( g_levels, 1. ), g_least );
    for ( int k=0; k<std::min( g, 40 ); k++ ) printf( " %.0f", g_gapTime[k] - t );
    printf( "\n" ); for ( int k=0; k<std::min( g, 100000 ); k++ ) if ( g_gapTime[k] - t > 1000 ) sum.later++;
    for ( int p=0; p<printed; p++ ) { printf( "BEFORE %s gap %d:", name, p ); for ( int k=0; k<savedRows[p]; k++ ) { const GapRow &r = saved[p][k]; printf( " %.1f:%c%u,%u,%u", r.t - t, "?CcWIPR??G"[r.kind], r.a, r.b, r.c ); } printf( "\n" ); }
    if ( g_begin ) for ( int k=0; k<(int) seconds && k<3999; k++ ) { const SecondRow &x = g_seconds[k]; if ( x.level < 1e8 ) printf( "SEC %s %d %.0f %.0f %.0f %.0f %.0f\n", name, k, x.level, x.inLow, x.inHigh, x.outLow, x.outHigh ); }
    fflush( stdout );
  }
}
int main( int argc, char **argv ) {
  const int streams = atoi( argv[3] ), rounds = argc > 5 ? atoi( argv[5] ) : 1; const double seconds = atof( argv[4] );
  static Sum sums[40]; for ( Sum &s : sums ) s.least = 1e9;
  for ( int r=0; r<rounds; r++ ) for ( int v=6; v==6 || v<argc; v++ ) {
    const char *name = v < argc ? argv[v] : "0,0,-1"; sscanf( name, "%d,%d,%d", &g_partial, &g_both, &g_fill );
    run( name[0] == 'o' ? "out" : argv[1], argv[2], streams, seconds, name, sums[v-6] );
  }
  for ( int v=6; v==6 || v<argc; v++ ) { const Sum &s = sums[v-6]; const char *name = v < argc ? argv[v] : "0,0,-1";
    printf( "SUM %s %s %s %.0f s: streams %d with_a_gap %d gaps %d later %d level %.0f least %.0f\n", name, argv[1], argv[2], seconds, s.streams, s.withGap, s.gaps, s.later, s.level / std::max( s.levels, 1. ), s.least ); }
}
