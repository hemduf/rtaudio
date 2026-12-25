// gaps <out|dup> <frames> <streams> <seconds>: gaps of the output, and the cycles before the first ones
#include "RtAudio.h"
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
struct GapRow { double t; int kind; unsigned a, b, c; };
extern __declspec(dllimport) GapRow g_rows[4096]; extern __declspec(dllimport) unsigned long long g_row; extern __declspec(dllimport) int g_gaps;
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
int main( int argc, char **argv ) {
  const bool dup = !strcmp( argv[1], "dup" ); const int streams = atoi( argv[3] ); const double seconds = atof( argv[4] );
  g_onGap = onGap; int withGap = 0, total = 0, later = 0;
  for ( int s=0; s<streams; s++ ) {
    RtAudio a( RtAudio::WINDOWS_WASAPI ); RtAudio::StreamParameters o, i; o.deviceId = a.getDefaultOutputDevice(); i.deviceId = a.getDefaultInputDevice(); o.nChannels = i.nChannels = 2;
    unsigned int n = atoi( argv[2] ); g_gaps = 0; g_row = 0; calls = 0; printed = 0; maxPrint = total > 60 ? 0 : 3;
    if ( a.openStream( &o, dup ? &i : 0, RTAUDIO_FLOAT32, 48000, &n, callback ) ) return 1;
    const double t = now(); if ( a.startStream() ) return 1;
    Sleep( (DWORD) ( seconds * 1000 ) ); a.closeStream();
    const int g = g_gaps; total += g; if ( g ) withGap++;
    printf( "STREAM %s %u %.0f s: %d gaps, %ld callbacks, at ms", argv[1], n, seconds, g, calls );
    for ( int k=0; k<std::min( g, 40 ); k++ ) printf( " %.0f", g_gapTime[k] - t );
    printf( "\n" ); for ( int k=0; k<std::min( g, 100000 ); k++ ) if ( g_gapTime[k] - t > 1000 ) later++;
    for ( int p=0; p<printed; p++ ) { printf( "BEFORE gap %d:", p ); for ( int k=0; k<savedRows[p]; k++ ) { const GapRow &r = saved[p][k]; printf( " %.1f:%c%u,%u,%u", r.t - t, "?CcWIPR??G"[r.kind], r.a, r.b, r.c ); } printf( "\n" ); }
    fflush( stdout );
  }
  printf( "SUM %s %s frames %.0f s: %d streams, %d with a gap, %d gaps, %d after the first second, %.1f gaps for each hour, %.1f after the first second\n", argv[1], argv[2], seconds, streams, withGap, total, later, total * 3600. / ( streams * seconds ), later * 3600. / ( streams * std::max( seconds - 1, 1. ) ) );
}
