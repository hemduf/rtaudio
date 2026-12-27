/******************************************/
/*
  ossstops.cpp

  Tests stops and starts of an OSS stream. No device
  is used: the functions of this file take the place
  of the system calls. One more takes the place of a
  mutex function, so that the start or the close comes
  just before the audio thread sleeps. The source of
  the library is included here, only for Linux.
*/
/******************************************/

// The header of Linux describes an older OSS. This is what the library uses.
#define SOUNDCARD_H
#include <sys/ioctl.h>

struct oss_sysinfo { int numaudios; };
struct oss_audioinfo {
  int dev, caps, iformats, max_channels, min_rate, max_rate;
  unsigned int nrates, rates[4];
  char name[64], devnode[32];
};
enum { PCM_CAP_OUTPUT = 1, PCM_CAP_INPUT = 2, PCM_CAP_DUPLEX = 4, PCM_ENABLE_INPUT = 1, PCM_ENABLE_OUTPUT = 2 };
enum { AFMT_S8 = 1, AFMT_S16_LE = 2, AFMT_S16_BE = 4, AFMT_S24_LE = 8, AFMT_S24_BE = 16, AFMT_S32_LE = 32, AFMT_S32_BE = 64,
       AFMT_S16_NE = AFMT_S16_LE, AFMT_S16_OE = AFMT_S16_BE, AFMT_S24_NE = AFMT_S24_LE, AFMT_S24_OE = AFMT_S24_BE,
       AFMT_S32_NE = AFMT_S32_LE, AFMT_S32_OE = AFMT_S32_BE };
enum { SNDCTL_SYSINFO, SNDCTL_AUDIOINFO, SNDCTL_DSP_CHANNELS, SNDCTL_DSP_GETFMTS, SNDCTL_DSP_SETFMT, SNDCTL_DSP_SETFRAGMENT,
       SNDCTL_DSP_SPEED, SNDCTL_DSP_HALT, SNDCTL_DSP_SETTRIGGER };

#include <atomic>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <condition_variable>
#include <fcntl.h>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#define protected public // for device()
#include "callbackend.h"

static std::atomic<int> locksLeft( 0 ); // the audio thread waits before this lock, until somebody has signalled
static std::atomic<bool> reached( false ), signalled( false );
static thread_local bool audioThread = false;

static int deviceOpen( const char *, int, int ) { return 1000; }
static int deviceClose( int ) { return 0; }

static ssize_t deviceMoves( size_t bytes ) // as long as the sound takes
{
  std::this_thread::sleep_for( std::chrono::microseconds( bytes * 1000 / 192 ) );
  return (ssize_t) bytes;
}
static ssize_t deviceWrite( int, const void *, size_t bytes ) { return deviceMoves( bytes ); }
static ssize_t deviceRead( int, void *buffer, size_t bytes ) { memset( buffer, 0, bytes ); return deviceMoves( bytes ); }

static int deviceControl( int, int what, void *argument = NULL )
{
  if ( what == SNDCTL_SYSINFO ) static_cast<oss_sysinfo *>( argument )->numaudios = 1;
  else if ( what == SNDCTL_DSP_GETFMTS ) *static_cast<int *>( argument ) = AFMT_S16_NE;
  else if ( what == SNDCTL_AUDIOINFO ) {
    oss_audioinfo *info = static_cast<oss_audioinfo *>( argument );
    memset( info, 0, sizeof( *info ) );
    info->caps = PCM_CAP_OUTPUT | PCM_CAP_INPUT | PCM_CAP_DUPLEX;
    info->iformats = AFMT_S16_NE;
    info->max_channels = 2;
    info->nrates = 1;
    info->rates[0] = 48000;
    strcpy( info->name, "test" );
    strcpy( info->devnode, "/dev/test" );
  }
  return 0;
}

static void testCancelOfTest() // only the audio thread calls it
{
  audioThread = true;
  pthread_testcancel();
}

static int lockOfTest( pthread_mutex_t *mutex )
{
  if ( audioThread && locksLeft > 0 && --locksLeft == 0 ) {
    reached = true;
    callbackend::Stream::until( [] { return signalled.load(); } );
  }
  return pthread_mutex_lock( mutex );
}

// The audio thread of OSS holds the mutex nearly all the time, and stopStream()
// waits for it. A real callback takes some time, and lets it have its turn.
static int unlockOfTest( pthread_mutex_t *mutex )
{
  const int result = pthread_mutex_unlock( mutex );
  if ( audioThread ) callbackend::pause( 200 );
  return result;
}

static int signalOfTest( pthread_cond_t *condition )
{
  const int result = pthread_cond_signal( condition );
  signalled = true;
  return result;
}

#define open deviceOpen
#define close deviceClose
#define read deviceRead
#define write deviceWrite
#define ioctl deviceControl
#define pthread_mutex_lock lockOfTest
#define pthread_mutex_unlock unlockOfTest
#define pthread_cond_signal signalOfTest
#define pthread_testcancel testCancelOfTest
#include "../RtAudio.cpp"
#undef protected
#undef open
#undef close
#undef read
#undef write
#undef ioctl
#undef pthread_mutex_lock
#undef pthread_mutex_unlock
#undef pthread_cond_signal
#undef pthread_testcancel

using callbackend::check;
using callbackend::Stream;

// RtAudio finds no device with OSS (hemduf/nativeui#2245), so the test puts its
// own one into the list.
static unsigned int device( RtAudio &audio )
{
  RtAudio::DeviceInfo info;
  info.ID = 1000;
  info.name = "test";
  info.outputChannels = info.inputChannels = info.duplexChannels = 2;
  info.nativeFormats = RTAUDIO_SINT16;
  info.sampleRates.push_back( 48000 );
  info.preferredSampleRate = 48000;
  audio.rtapi_->deviceList_.assign( 1, info );
  return info.ID;
}

static std::atomic<bool> held( false ), inside( false );
static std::atomic<int> calls( 0 );

static int callback( void *output, void *, unsigned int frames, double, RtAudioStreamStatus, void * )
{
  memset( output, 0, frames * 2 * sizeof( short ) );
  calls++;
  inside = true;
  while ( held ) callbackend::pause( 200 );
  inside = false;
  return 0;
}

// The audio thread has seen the stop, and does not sleep yet, when the
// application starts or closes the stream.
static void testSignal( bool closes )
{
  std::cout << ( closes ? "A close" : "A start" ) << " just before the audio thread sleeps" << std::endl;
  RtAudio audio( RtAudio::LINUX_OSS );
  RtAudio::StreamParameters output;
  output.deviceId = device( audio );
  output.nChannels = 2;
  unsigned int frames = 256;
  if ( !check( audio.openStream( &output, NULL, RTAUDIO_SINT16, 48000, &frames, callback ) == RTAUDIO_NO_ERROR, "open the stream" ) ) return;
  for ( int i=0; i<20; i++ ) {
    held = true;
    check( audio.startStream() == RTAUDIO_NO_ERROR && Stream::until( [] { return inside.load(); } ), "the stream runs" );
    audio.stopStream();
    reached = signalled = false;
    locksLeft = 2; // the first one is that after the callback
    held = false;
    if ( !check( Stream::until( [] { return reached.load(); } ), "the audio thread is about to sleep" ) ) return;
    check( audio.waitForCallbackEnd( 5000 ), "true after the stop" );
    if ( closes ) {
      audio.closeStream(); // main() ends the program if this hangs
      return;
    }
    const int before = calls;
    check( audio.startStream() == RTAUDIO_NO_ERROR, "start again" );
    if ( !check( Stream::until( [&] { return calls >= before + 3; } ), "callbacks after the start" ) ) std::_Exit( 1 ); // the close would hang
    audio.stopStream();
  }
}

// With the argument "close" only that part runs.
int main( int argc, char ** )
{
  std::thread( [argc] { std::this_thread::sleep_for( std::chrono::seconds( argc > 1 ? 10 : 60 ) ); std::cout << "FAILED: hangs" << std::endl; std::_Exit( 1 ); } ).detach();
  const RtAudio::Api api = RtAudio::LINUX_OSS;
  if ( argc < 2 ) testSignal( false );
  testSignal( true );
  if ( argc > 1 ) return callbackend::faults ? 1 : 0;
  int faults = callbackend::faults;
  faults += callbackend::test( api, device );
  faults += callbackend::testInput( api, device, device );
  faults += callbackend::testStopElsewhere( api, device );
  faults += callbackend::testHeld( api, device );
  std::cout << ( faults ? "FAILED" : "passed" ) << std::endl;
  return faults ? 1 : 0;
}
