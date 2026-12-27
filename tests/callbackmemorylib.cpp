/******************************************/
/*
  callbackmemorylib.cpp

  The part of the test callbackmemory that uses
  RtAudio. No device is used. With macOS the functions
  below take the place of those of the system, and a
  thread of this file is the one of the device. With
  Linux it is the "null" device of ALSA. The source
  of the library is included here.
*/
/******************************************/

#include "callbackmemory.h"
#include <pthread.h>

static callbackmemory_watch *watch;

#if defined(__LINUX_ALSA__)
// Counts from the first moment of the audio thread until its end.
struct ThreadStart { void *( *function )( void * ); void *argument; };

static void *countedThread( void *data )
{
  const ThreadStart start = *(ThreadStart *) data;
  delete (ThreadStart *) data;
  watch( true );
  void *result = start.function( start.argument );
  watch( false );
  return result;
}

static int createThread( pthread_t *thread, const pthread_attr_t *attributes, void *( *function )( void * ), void *argument )
{
  ThreadStart *start = new ThreadStart{ function, argument };
  const int result = pthread_create( thread, attributes, countedThread, start );
  if ( result ) delete start;
  return result;
}
#define pthread_create createThread

// The "null" device takes the place of each other one.
#include <alsa/asoundlib.h>
#include <cstring>
static int openNull( snd_pcm_t **pcm, const char *, snd_pcm_stream_t stream, int mode ) { return snd_pcm_open( pcm, "null", stream, mode ); }
static int openControl( snd_ctl_t **control, const char *name, int ) { *control = NULL; return strcmp( name, "default" ) == 0 ? 0 : -ENOENT; }
static int closeControl( snd_ctl_t * ) { return 0; }
static int noCard( int *card ) { *card = -1; return 0; }
#define snd_pcm_open openNull
#define snd_ctl_open openControl
#define snd_ctl_close closeControl
#define snd_card_next noCard
#endif

#include "../RtAudio.cpp"
#undef pthread_create
#include <iostream>

#if defined(__MACOSX_CORE__)
static const UInt32 FRAMES = 64;

struct Device {
  AudioDeviceIOBlock block;
  std::atomic<bool> runs;
  std::thread thread; // a new one for each start
};
static Device devices[2]; // number 100 and 101, each with one output

static void play( Device &device )
{
  std::vector<float> data( FRAMES * 2 );
  AudioBufferList output, input;
  memset( &output, 0, sizeof( output ) );
  memset( &input, 0, sizeof( input ) );
  output.mNumberBuffers = 1;
  output.mBuffers[0].mNumberChannels = 2;
  output.mBuffers[0].mDataByteSize = (UInt32) ( data.size() * sizeof( float ) );
  output.mBuffers[0].mData = data.data();
  AudioTimeStamp time;
  memset( &time, 0, sizeof( time ) );
  time.mFlags = kAudioTimeStampSampleHostTimeValid;
  while ( device.runs ) {
    time.mHostTime = AudioGetCurrentHostTime();
    watch( true );
    device.block( &time, &input, &time, &output, &time );
    watch( false );
    time.mSampleTime += FRAMES;
    std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
  }
}

extern "C" {

OSStatus AudioObjectGetPropertyDataSize( AudioObjectID, const AudioObjectPropertyAddress *property, UInt32, const void *, UInt32 *size )
{
  switch ( property->mSelector ) {
  case kAudioHardwarePropertyDevices: *size = 2 * sizeof( AudioDeviceID ); return noErr;
  case kAudioDevicePropertyStreamConfiguration: *size = sizeof( AudioBufferList ); return noErr;
  case kAudioDevicePropertyAvailableNominalSampleRates: *size = sizeof( AudioValueRange ); return noErr;
  case kAudioDevicePropertyStreams: *size = property->mScope == kAudioDevicePropertyScopeOutput ? sizeof( AudioStreamID ) : 0; return noErr;
  }
  return kAudioHardwareUnknownPropertyError;
}

OSStatus AudioObjectGetPropertyData( AudioObjectID id, const AudioObjectPropertyAddress *property, UInt32, const void *, UInt32 *size, void *data )
{
  UInt32 *number = (UInt32 *) data;
  switch ( property->mSelector ) {
  case kAudioHardwarePropertyDevices: number[0] = 100; number[1] = 101; return noErr;
  case kAudioHardwarePropertyDefaultOutputDevice: *number = 100; return noErr;
  case kAudioHardwarePropertyDefaultInputDevice: *number = kAudioObjectUnknown; return noErr;
  case kAudioDevicePropertySafetyOffset:
  case kAudioDevicePropertyLatency: *number = 0; return noErr;
  case kAudioObjectPropertyManufacturer:
  case kAudioObjectPropertyName:
  case kAudioDevicePropertyDeviceUID:
    *(CFStringRef *) data = CFStringCreateWithCString( NULL, id == 100 ? "first" : "second", kCFStringEncodingUTF8 );
    return noErr;
  case kAudioDevicePropertyStreamConfiguration:
    memset( data, 0, *size );
    ( (AudioBufferList *) data )->mNumberBuffers = property->mScope == kAudioDevicePropertyScopeOutput;
    ( (AudioBufferList *) data )->mBuffers[0].mNumberChannels = 2;
    return noErr;
  case kAudioDevicePropertyStreams: *number = 1000; return noErr;
  case kAudioDevicePropertyAvailableNominalSampleRates:
    ( (AudioValueRange *) data )->mMinimum = ( (AudioValueRange *) data )->mMaximum = 48000;
    return noErr;
  case kAudioDevicePropertyNominalSampleRate: *(Float64 *) data = 48000; return noErr;
  case kAudioDevicePropertyBufferFrameSizeRange:
    ( (AudioValueRange *) data )->mMinimum = ( (AudioValueRange *) data )->mMaximum = FRAMES;
    return noErr;
  case kAudioDevicePropertyBufferFrameSize: *number = FRAMES; return noErr;
  case kAudioDevicePropertyDeviceIsAlive: *number = 1; return noErr;
  case kAudioStreamPropertyVirtualFormat:
  case kAudioStreamPropertyPhysicalFormat: {
    AudioStreamBasicDescription *format = (AudioStreamBasicDescription *) data;
    memset( format, 0, sizeof( *format ) );
    format->mSampleRate = 48000;
    format->mFormatID = kAudioFormatLinearPCM;
    format->mBitsPerChannel = 32;
    return noErr;
  }
  }
  return kAudioHardwareUnknownPropertyError;
}

OSStatus AudioObjectSetPropertyData( AudioObjectID, const AudioObjectPropertyAddress *, UInt32, const void *, UInt32, const void * ) { return noErr; }
Boolean AudioObjectHasProperty( AudioObjectID, const AudioObjectPropertyAddress * ) { return true; }
OSStatus AudioObjectAddPropertyListenerBlock( AudioObjectID, const AudioObjectPropertyAddress *, dispatch_queue_t, AudioObjectPropertyListenerBlock ) { return noErr; }
OSStatus AudioObjectRemovePropertyListenerBlock( AudioObjectID, const AudioObjectPropertyAddress *, dispatch_queue_t, AudioObjectPropertyListenerBlock ) { return noErr; }

OSStatus AudioDeviceCreateIOProcIDWithBlock( AudioDeviceIOProcID *proc, AudioDeviceID id, dispatch_queue_t, AudioDeviceIOBlock block )
{
  devices[id-100].block = Block_copy( block );
  *proc = (AudioDeviceIOProcID) &devices[id-100];
  return noErr;
}

OSStatus AudioDeviceDestroyIOProcID( AudioDeviceID id, AudioDeviceIOProcID )
{
  Block_release( devices[id-100].block );
  return noErr;
}

OSStatus AudioDeviceStart( AudioDeviceID id, AudioDeviceIOProcID )
{
  Device &device = devices[id-100];
  device.runs = true;
  device.thread = std::thread( play, std::ref( device ) );
  return noErr;
}

OSStatus AudioDeviceStop( AudioDeviceID id, AudioDeviceIOProcID )
{
  Device &device = devices[id-100];
  device.runs = false;
  if ( device.thread.joinable() ) device.thread.join();
  return noErr;
}

} // extern "C"
#endif

static int failures = 0;

static void check( bool ok, const char *text )
{
  if ( ok ) return;
  failures++;
  std::cout << "FAILED: " << text << std::endl;
}

struct User {
  RtAudio *own, *other;
  std::atomic<long> callbacks, warnings, wrong;
  User() : own( NULL ), other( NULL ), callbacks( 0 ), warnings( 0 ), wrong( 0 ) {}
};

// It calls what a callback may call.
static int callback( void *, void *, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  User &user = *(User *) data;
  if ( !user.own->isStreamOpen() || user.own->getStreamSampleRate() != 48000 ) user.wrong++;
  user.own->getStreamTime();
  user.own->getStreamTimestamps();
  // Neither of them may wait, and both know it from the thread.
  if ( user.own->waitForCallbackEnd( 10000 ) || user.other->waitForCallbackEnd( 10000 ) ) user.wrong++;
  RtAudio::StreamParameters output;
  if ( user.own->openStream( &output, NULL, RTAUDIO_FLOAT32, 48000, &frames, callback ) == RTAUDIO_NO_ERROR ) user.wrong++; // it is open already
  user.callbacks++;
  return 0;
}

static bool more( const User &user )
{
  const long before = user.callbacks;
  for ( int i=0; i<5000 && user.callbacks < before + 5; i++ ) std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
  return user.callbacks >= before + 5;
}

int callbackmemory_run( callbackmemory_watch *watchFunction, callbackmemory_counted *counted )
{
  watch = watchFunction;
#if defined(__MACOSX_CORE__)
  const RtAudio::Api api = RtAudio::MACOSX_CORE;
#else
  const RtAudio::Api api = RtAudio::LINUX_ALSA;
#endif
  User users[2];
  RtAudio first( api, [&users]( RtAudioErrorType, const std::string & ) { users[0].warnings++; } );
  RtAudio second( api, [&users]( RtAudioErrorType, const std::string & ) { users[1].warnings++; } );
  RtAudio *streams[2] = { &first, &second };

  for ( int i=0; i<2; i++ ) {
    users[i].own = streams[i];
    users[i].other = streams[1-i];
    RtAudio::StreamParameters output;
    output.nChannels = 2;
    output.deviceId = streams[i]->getDefaultOutputDevice();
#if defined(__MACOSX_CORE__)
    if ( i ) output.deviceId = streams[i]->getDeviceIds().back(); // another device
#endif
    unsigned int frames = 64;
    check( streams[i]->openStream( &output, NULL, RTAUDIO_FLOAT32, 48000, &frames, callback, &users[i] ) == RTAUDIO_NO_ERROR, "the stream opens" );
  }

  struct { const char *text; int stream; bool stop; } const steps[] = {
    { "the first start", 0, false }, { "a second stream", 1, false },
    { "a stop", 0, true }, { "a restart", 0, false },
    { "a stop of the second stream", 1, true }, { "a restart of the second stream", 1, false }
  };
  for ( const auto &step : steps ) {
    const int before = counted();
    // Other objects come and go while the callbacks look for their own.
    for ( int i=0; i<20; i++ ) RtAudio one( api ), another( api );
    if ( step.stop ) streams[step.stream]->stopStream();
    else check( streams[step.stream]->startStream() == RTAUDIO_NO_ERROR && more( users[step.stream] ), "the stream runs" );
    for ( int i=0; i<20; i++ ) RtAudio one( api ), another( api );
    const int now = counted() - before;
    std::cout << "  " << step.text << ": " << now << " allocations" << std::endl;
    if ( now ) failures++;
  }
  // The end of a thread is not a callback any more.
  const int before = counted();
  for ( int i=0; i<2; i++ ) streams[i]->closeStream();
  std::cout << "  the end of the threads: " << counted() - before << " allocations" << std::endl;
  for ( int i=0; i<2; i++ ) {
    check( users[i].warnings > 0, "the error callback runs on the audio thread" );
    check( users[i].wrong == 0, "a wait in a callback returns false" );
  }
  check( before == 0, "nothing is allocated before the end of the audio threads" );
  return failures;
}
