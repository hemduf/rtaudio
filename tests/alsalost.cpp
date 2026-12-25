/******************************************/
/*
  alsalost.cpp

  Checks what RtAudio does when an ALSA device is gone, without a sound
  card: the functions below stand in front of those of the ALSA library.
  The device is its "null" plug-in, and from a chosen moment on every call
  on it gives -ENODEV, as the kernel does for a card that was unplugged.
*/
/******************************************/

#include "RtAudio.h"
#include "rtaudio_c.h"

#include <alsa/asoundlib.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/resource.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

static std::atomic<bool> gone( false );
static std::atomic<bool> noInput( false );
static std::atomic<bool> slowOpen( false );
static std::atomic<bool> badDevice( false );
static std::atomic<bool> noThreads( false );
static std::atomic<int> opened( 0 );

template <typename Function> static Function next( const char *name )
{
  return reinterpret_cast<Function>( dlsym( RTLD_NEXT, name ) );
}

extern "C" {

int snd_ctl_open( snd_ctl_t **ctl, const char *name, int )
{
  *ctl = NULL;
  return strcmp( name, "default" ) == 0 ? 0 : -ENOENT;
}

int snd_ctl_close( snd_ctl_t * ) { return 0; }

int snd_card_next( int *card ) { *card = -1; return 0; }

int snd_pcm_open( snd_pcm_t **pcm, const char *, snd_pcm_stream_t stream, int mode )
{
  if ( gone || ( noInput && stream == SND_PCM_STREAM_CAPTURE ) ) return -ENODEV;
  if ( slowOpen ) std::this_thread::sleep_for( std::chrono::milliseconds( 5 ) );
  static auto original = next<int ( * )( snd_pcm_t **, const char *, snd_pcm_stream_t, int )>( "snd_pcm_open" );
  const int result = original( pcm, "null", stream, mode );
  if ( result == 0 ) opened++;
  return result;
}

int snd_pcm_close( snd_pcm_t *pcm )
{
  static auto original = next<int ( * )( snd_pcm_t * )>( "snd_pcm_close" );
  opened--;
  return original( pcm );
}

static snd_pcm_sframes_t transfer( snd_pcm_uframes_t frames )
{
  std::this_thread::sleep_for( std::chrono::microseconds( 500 ) );
  if ( gone ) return -ENODEV;
  return (snd_pcm_sframes_t) frames;
}

snd_pcm_sframes_t snd_pcm_writei( snd_pcm_t *, const void *, snd_pcm_uframes_t frames ) { return transfer( frames ); }
snd_pcm_sframes_t snd_pcm_readi( snd_pcm_t *, void *, snd_pcm_uframes_t frames ) { return transfer( frames ); }

int pthread_create( pthread_t *thread, const pthread_attr_t *attributes, void *( *function )( void * ), void *data )
{
  if ( noThreads ) return EAGAIN;
  static auto original = next<int ( * )( pthread_t *, const pthread_attr_t *, void *( * )( void * ), void * )>( "pthread_create" );
  return original( thread, attributes, function, data );
}

int snd_pcm_prepare( snd_pcm_t *pcm )
{
  if ( gone ) return -ENODEV;
  if ( badDevice ) return -EINVAL;
  static auto original = next<int ( * )( snd_pcm_t * )>( "snd_pcm_prepare" );
  return original( pcm );
}

int snd_pcm_drain( snd_pcm_t *pcm )
{
  if ( gone ) return -ENODEV;
  static auto original = next<int ( * )( snd_pcm_t * )>( "snd_pcm_drain" );
  return original( pcm );
}

int snd_pcm_drop( snd_pcm_t *pcm )
{
  if ( gone ) return -ENODEV;
  static auto original = next<int ( * )( snd_pcm_t * )>( "snd_pcm_drop" );
  return original( pcm );
}

} // extern "C"

static int failures = 0;
#define CHECK( condition ) \
  do { if ( !( condition ) ) { failures++; std::cout << "FAILED, line " << __LINE__ << ": " #condition << std::endl; } } while ( 0 )

static void sleepMs( int ms ) { std::this_thread::sleep_for( std::chrono::milliseconds( ms ) ); }

template <typename Condition> static bool waitFor( Condition condition )
{
  for ( int i=0; i<3000; i++ ) {
    if ( condition() ) return true;
    sleepMs( 1 );
  }
  return false;
}

struct Events {
  std::atomic<int> callbacks, lost, others, inside, sleep, result;
  std::atomic<bool> insideAtReport;
  std::string text;
  Events() : callbacks( 0 ), lost( 0 ), others( 0 ), inside( 0 ), sleep( 0 ), result( 0 ), insideAtReport( false ) {}

  RtAudioErrorCallback errors()
  {
    return [this]( RtAudioErrorType type, const std::string &message ) {
      if ( type != RTAUDIO_DEVICE_DISCONNECT ) { text = message; others++; return; }
      insideAtReport = inside > 0;
      lost++;
    };
  }
};

static int callback( void *, void *, unsigned int, double, RtAudioStreamStatus, void *data )
{
  Events *events = static_cast<Events *>( data );
  events->inside++;
  if ( events->sleep ) sleepMs( events->sleep );
  events->callbacks++;
  const int result = events->result;
  events->inside--;
  return result;
}

enum { OUTPUT = 1, INPUT = 2 };

static RtAudioErrorType open( RtAudio &audio, Events &events, int directions, const std::string &name = "" )
{
  RtAudio::StreamParameters output, input;
  output.deviceId = audio.getDefaultOutputDevice();
  output.nChannels = 2;
  input.deviceId = audio.getDefaultInputDevice();
  input.nChannels = 2;
  unsigned int frames = 256;
  RtAudio::StreamOptions options;
  options.streamName = name;
  return audio.openStream( directions & OUTPUT ? &output : NULL, directions & INPUT ? &input : NULL,
                           RTAUDIO_FLOAT32, 48000, &frames, callback, &events, &options );
}

static void checkLost( RtAudio &audio, Events &events )
{
  CHECK( waitFor( [&] { return events.lost > 0; } ) );
  CHECK( !audio.isStreamOpen() );
  CHECK( !events.insideAtReport );
  const int callbacks = events.callbacks;
  sleepMs( 50 );
  CHECK( events.callbacks == callbacks );
  CHECK( events.lost == 1 );
  CHECK( opened == 0 );
  gone = false;
}

static double cpuSeconds()
{
  struct rusage usage;
  getrusage( RUSAGE_SELF, &usage );
  return usage.ru_utime.tv_sec + usage.ru_stime.tv_sec + ( usage.ru_utime.tv_usec + usage.ru_stime.tv_usec ) / 1e6;
}

// The thread that reports a loss is there before it is needed.
static void testNoThreads()
{
  std::cout << "no more threads" << std::endl;
  for ( int directions = OUTPUT; directions <= ( OUTPUT | INPUT ); directions++ ) {
    Events events;
    RtAudio audio( RtAudio::LINUX_ALSA, events.errors() );
    audio.getDeviceIds();
    noThreads = true;
    CHECK( open( audio, events, directions ) == RTAUDIO_THREAD_ERROR );
    CHECK( !audio.isStreamOpen() );
    CHECK( opened == 0 );
    noThreads = false;
    CHECK( open( audio, events, directions ) == RTAUDIO_NO_ERROR );
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( waitFor( [&] { return events.callbacks > 5; } ) );
    events.others = 0;
    noThreads = true;
    gone = true;
    checkLost( audio, events );
    noThreads = false;
  }
}

static void testFailedStart()
{
  std::cout << "a start that fails" << std::endl;
  Events events;
  RtAudio audio( RtAudio::LINUX_ALSA, events.errors() );
  CHECK( open( audio, events, OUTPUT ) == RTAUDIO_NO_ERROR );
  CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
  CHECK( audio.stopStream() == RTAUDIO_NO_ERROR );
  // The start of a stream that was stopped prepares the device.
  badDevice = true;
  const RtAudioErrorType result = audio.startStream();
  badDevice = false;
  CHECK( result == RTAUDIO_SYSTEM_ERROR );
  CHECK( !audio.isStreamRunning() );
  CHECK( audio.isStreamOpen() );
  const double before = cpuSeconds();
  sleepMs( 300 );
  const double used = cpuSeconds() - before;
  std::cout << "  " << used * 1000 << " ms of CPU time in 300 ms" << std::endl;
  CHECK( used < 0.05 );
  const int callbacks = events.callbacks;
  CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
  CHECK( waitFor( [&] { return events.callbacks > callbacks + 5; } ) );
}

static std::atomic<int> cLost( 0 ), cErrors( 0 );
static void cError( rtaudio_error_t type, const char *text )
{
  if ( text == NULL || *text == 0 ) return;
  if ( type == RTAUDIO_ERROR_DEVICE_DISCONNECT ) cLost++;
  else cErrors++;
}

static int cCallback( void *, void *, unsigned int, double, rtaudio_stream_status_t, void * ) { return 0; }

static void testCErrors()
{
  std::cout << "error callback of the C functions" << std::endl;
  rtaudio_t audio = rtaudio_create( RTAUDIO_API_LINUX_ALSA );
  rtaudio_stream_parameters_t output = { rtaudio_get_default_output_device( audio ), 2, 0 }, none = { 12345, 2, 0 };
  unsigned int frames = 256;
  CHECK( rtaudio_open_stream( audio, &none, NULL, RTAUDIO_FORMAT_FLOAT32, 48000, &frames, cCallback, NULL, NULL, cError ) != RTAUDIO_ERROR_NONE );
  CHECK( cErrors == 1 );
  CHECK( cLost == 0 );
  CHECK( rtaudio_open_stream( audio, &output, NULL, RTAUDIO_FORMAT_FLOAT32, 48000, &frames, cCallback, NULL, NULL, cError ) == RTAUDIO_ERROR_NONE );
  CHECK( rtaudio_start_stream( audio ) == RTAUDIO_ERROR_NONE );
  gone = true;
  CHECK( waitFor( [] { return cLost > 0; } ) );
  CHECK( !rtaudio_is_stream_open( audio ) );
  gone = false;
  // The next stream is opened without one.
  CHECK( rtaudio_open_stream( audio, &output, NULL, RTAUDIO_FORMAT_FLOAT32, 48000, &frames, cCallback, NULL, NULL, NULL ) == RTAUDIO_ERROR_NONE );
  CHECK( rtaudio_start_stream( audio ) == RTAUDIO_ERROR_NONE );
  gone = true;
  CHECK( waitFor( [&] { return !rtaudio_is_stream_open( audio ); } ) );
  sleepMs( 50 );
  CHECK( cLost == 1 );
  rtaudio_destroy( audio );
  gone = false;
  CHECK( opened == 0 );
}

static void testC()
{
  std::cout << "loss with the C functions" << std::endl;
  for ( int i = 0; i < 20; i++ ) {
    rtaudio_t audio = rtaudio_create( RTAUDIO_API_LINUX_ALSA );
    rtaudio_stream_parameters_t output = { rtaudio_get_default_output_device( audio ), 2, 0 };
    unsigned int frames = 256;
    CHECK( rtaudio_open_stream( audio, &output, NULL, RTAUDIO_FORMAT_FLOAT32, 48000, &frames, cCallback, NULL, NULL, NULL ) == RTAUDIO_ERROR_NONE );
    CHECK( rtaudio_start_stream( audio ) == RTAUDIO_ERROR_NONE );
    CHECK( rtaudio_stop_stream( audio ) == RTAUDIO_ERROR_NONE );
    gone = true;
    CHECK( rtaudio_start_stream( audio ) == RTAUDIO_ERROR_DEVICE_DISCONNECT );
    CHECK( rtaudio_error( audio ) != NULL );
    CHECK( rtaudio_error_type( audio ) == RTAUDIO_ERROR_DEVICE_DISCONNECT );
    // Without a pause, so that the report of the loss comes while the next
    // stream is opened. It is not the result of that.
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds( 3 );
    while ( rtaudio_is_stream_open( audio ) && std::chrono::steady_clock::now() < end ) {}
    CHECK( !rtaudio_is_stream_open( audio ) );
    gone = false;
    slowOpen = true;
    CHECK( rtaudio_open_stream( audio, &output, NULL, RTAUDIO_FORMAT_FLOAT32, 48000, &frames, cCallback, NULL, NULL, NULL ) == RTAUDIO_ERROR_NONE );
    CHECK( rtaudio_start_stream( audio ) == RTAUDIO_ERROR_NONE );
    slowOpen = false;
    CHECK( rtaudio_is_stream_open( audio ) );
    rtaudio_destroy( audio );
    CHECK( opened == 0 );
  }
}

int main()
{
  for ( int directions = OUTPUT; directions <= ( OUTPUT | INPUT ); directions++ ) {
    std::cout << "loss while the stream runs, directions " << directions << std::endl;
    Events events;
    RtAudio audio( RtAudio::LINUX_ALSA, events.errors() );
    CHECK( open( audio, events, directions ) == RTAUDIO_NO_ERROR );
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( waitFor( [&] { return events.callbacks > 10; } ) );
    CHECK( events.lost == 0 );
    events.others = 0; // a duplex stream of the null plug-in cannot be linked
    gone = true;
    checkLost( audio, events );
    CHECK( events.others == 0 );
    // The same object opens the device again.
    CHECK( open( audio, events, directions ) == RTAUDIO_NO_ERROR );
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    const int callbacks = events.callbacks;
    CHECK( waitFor( [&] { return events.callbacks > callbacks + 10; } ) );
    audio.closeStream();
    CHECK( opened == 0 );
  }

  std::cout << "loss while the callback runs" << std::endl;
  for ( int result = 0; result <= 2; result++ ) {
    Events events;
    RtAudio audio( RtAudio::LINUX_ALSA, events.errors() );
    CHECK( open( audio, events, OUTPUT ) == RTAUDIO_NO_ERROR );
    events.sleep = 100;
    events.result = result;
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( waitFor( [&] { return events.inside > 0; } ) );
    gone = true;
    checkLost( audio, events );
  }

  std::cout << "loss of a stopped stream" << std::endl;
  {
    Events events;
    RtAudio audio( RtAudio::LINUX_ALSA, events.errors() );
    CHECK( open( audio, events, OUTPUT ) == RTAUDIO_NO_ERROR );
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( audio.stopStream() == RTAUDIO_NO_ERROR );
    gone = true;
    CHECK( audio.startStream() == RTAUDIO_DEVICE_DISCONNECT );
    checkLost( audio, events );
  }

  std::cout << "loss when the stream stops" << std::endl;
  for ( int abort = 0; abort < 2; abort++ ) {
    Events events;
    RtAudio audio( RtAudio::LINUX_ALSA, events.errors() );
    CHECK( open( audio, events, OUTPUT ) == RTAUDIO_NO_ERROR );
    events.sleep = 50;
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( waitFor( [&] { return events.inside > 0; } ) );
    gone = true;
    CHECK( ( abort ? audio.abortStream() : audio.stopStream() ) == RTAUDIO_DEVICE_DISCONNECT );
    checkLost( audio, events );
  }

  std::cout << "loss when the stream closes" << std::endl;
  for ( int round = 0; round < 200; round++ ) {
    Events events;
    {
      RtAudio audio( RtAudio::LINUX_ALSA, events.errors() );
      CHECK( open( audio, events, OUTPUT ) == RTAUDIO_NO_ERROR );
      CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
      std::thread unplug( [round] {
        std::this_thread::sleep_for( std::chrono::microseconds( round * 10 ) );
        gone = true;
      } );
      std::this_thread::sleep_for( std::chrono::microseconds( 2000 - round * 5 ) );
      if ( round % 2 && audio.isStreamOpen() ) audio.closeStream();
      unplug.join();
    }
    CHECK( events.lost <= 1 );
    CHECK( events.inside == 0 );
    CHECK( opened == 0 );
    gone = false;
  }

  testNoThreads();
  testFailedStart();
  testCErrors();
  testC();

  std::cout << "loss while a duplex stream opens" << std::endl;
  {
    Events events;
    RtAudio audio( RtAudio::LINUX_ALSA, events.errors() );
    audio.getDeviceIds();
    noInput = true;
    CHECK( open( audio, events, OUTPUT | INPUT ) == RTAUDIO_SYSTEM_ERROR );
    CHECK( events.text.find( "won't open for input" ) != std::string::npos );
    CHECK( !audio.isStreamOpen() );
    CHECK( opened == 0 );
    noInput = false;
    CHECK( open( audio, events, OUTPUT | INPUT ) == RTAUDIO_NO_ERROR );
  }
  CHECK( opened == 0 );

  std::cout << "another stream from the error callback" << std::endl;
  {
    Events events;
    std::unique_ptr<RtAudio> audio;
    std::atomic<bool> reopened( false );
    audio.reset( new RtAudio( RtAudio::LINUX_ALSA, [&]( RtAudioErrorType type, const std::string & ) {
      if ( type != RTAUDIO_DEVICE_DISCONNECT ) return;
      gone = false;
      if ( open( *audio, events, OUTPUT ) == RTAUDIO_NO_ERROR && audio->startStream() == RTAUDIO_NO_ERROR )
        reopened = true;
    } ) );
    CHECK( open( *audio, events, OUTPUT ) == RTAUDIO_NO_ERROR );
    CHECK( audio->startStream() == RTAUDIO_NO_ERROR );
    gone = true;
    CHECK( waitFor( [&] { return reopened.load(); } ) );
    const int callbacks = events.callbacks;
    CHECK( waitFor( [&] { return events.callbacks > callbacks + 5; } ) );
  }
  CHECK( opened == 0 );

  std::cout << "destruction in the error callback" << std::endl;
  {
    Events events;
    RtAudio *audio = 0;
    std::atomic<bool> destroyed( false );
    audio = new RtAudio( RtAudio::LINUX_ALSA, [&]( RtAudioErrorType type, const std::string & ) {
      if ( type != RTAUDIO_DEVICE_DISCONNECT ) return;
      delete audio;
      destroyed = true;
    } );
    CHECK( open( *audio, events, OUTPUT ) == RTAUDIO_NO_ERROR );
    CHECK( audio->startStream() == RTAUDIO_NO_ERROR );
    gone = true;
    CHECK( waitFor( [&] { return destroyed.load(); } ) );
    CHECK( opened == 0 );
    gone = false;
  }

  std::cout << ( failures ? "failed" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
