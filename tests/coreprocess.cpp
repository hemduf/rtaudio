/******************************************/
/*
  coreprocess.cpp

  Tests that a CoreAudio device without a name can
  be listed, and that RtAudio leaves the settings
  of the process and of the devices as they were:
  a device that a stream had for itself is given
  back, and with RTAUDIO_NO_GLOBAL_CHANGES the run
  loop of the system stays the same. No device is
  used: the functions below take the place of those
  of the system, so the source of the library is
  included here.
*/
/******************************************/

#include "../RtAudio.cpp"
#include "../rtaudio_c.cpp"
#include <iostream>

static int failures = 0;

#define CHECK( condition ) check( ( condition ), #condition, __LINE__ )

static void check( bool ok, const char *text, int line )
{
  if ( ok ) return;
  failures++;
  std::cout << "FAILED, line " << line << ": " << text << std::endl;
}

struct Device {
  AudioDeviceID id;
  const char *name;
  pid_t owner;
  bool refuses;   // the setting of the exclusive access
  bool gone;
  int procs;      // the callbacks that the device has
  bool usedAfter; // given back while it still had one
};

static const pid_t OTHER = 1; // another process
static Device devices[2];
static UInt32 fails = 0;      // the property that cannot be read
static UInt32 empty = 0;      // the one that has no text, without an error
static bool procFails = false;
static int runLoops = 0;      // how often the run loop was set
static Float64 rate = 48000;
static bool rateIsLate = false; // it changes only when the run loop of the main thread runs
static int otherEvents = 0;     // that the run loop has handled

static void reset()
{
  devices[0] = Device{ 101, "speaker", -1, false, false, 0, false };
  devices[1] = Device{ 102, "headphones", -1, false, false, 0, false };
  fails = empty = 0;
  procFails = false;
}

static Device *find( AudioObjectID id )
{
  for ( Device &device : devices ) if ( device.id == id && !device.gone ) return &device;
  return NULL;
}

/*************** The functions of the system ***************/

extern "C" {

OSStatus AudioObjectGetPropertyDataSize( AudioObjectID, const AudioObjectPropertyAddress *property, UInt32, const void *, UInt32 *size )
{
  switch ( property->mSelector ) {
  case kAudioHardwarePropertyDevices: *size = sizeof( AudioDeviceID ) * 2; return noErr;
  case kAudioDevicePropertyStreamConfiguration: *size = sizeof( AudioBufferList ); return noErr;
  case kAudioDevicePropertyAvailableNominalSampleRates: *size = sizeof( AudioValueRange ); return noErr;
  case kAudioDevicePropertyStreams: *size = sizeof( AudioStreamID ); return noErr;
  }
  return kAudioHardwareUnknownPropertyError;
}

OSStatus AudioObjectGetPropertyData( AudioObjectID id, const AudioObjectPropertyAddress *property, UInt32, const void *, UInt32 *size, void *data )
{
  if ( property->mSelector == fails ) return kAudioHardwareUnspecifiedError;
  UInt32 *number = (UInt32 *) data;
  switch ( property->mSelector ) {
  case kAudioHardwarePropertyDevices:
    for ( int i=0; i<2; i++ ) number[i] = devices[i].id;
    return noErr;
  case kAudioHardwarePropertyDefaultOutputDevice:
  case kAudioHardwarePropertyDefaultInputDevice: *number = devices[0].id; return noErr;
  case kAudioDevicePropertySafetyOffset:
  case kAudioDevicePropertyLatency: *number = 0; return noErr;
  }
  const Device *device = find( id );
  if ( !device ) return kAudioHardwareBadObjectError;
  switch ( property->mSelector ) {
  case kAudioDevicePropertyHogMode: *(pid_t *) data = device->owner; return noErr;
  case kAudioObjectPropertyManufacturer:
  case kAudioObjectPropertyName:
  case kAudioDevicePropertyDeviceUID:
    *(CFStringRef *) data = property->mSelector == empty ? NULL : CFStringCreateWithCString( NULL, device->name, kCFStringEncodingUTF8 );
    return noErr;
  case kAudioDevicePropertyStreamConfiguration: {
    AudioBufferList *list = (AudioBufferList *) data;
    memset( data, 0, *size );
    list->mNumberBuffers = 1;
    list->mBuffers[0].mNumberChannels = 2;
    return noErr;
  }
  case kAudioDevicePropertyStreams: *number = 1000; return noErr;
  case kAudioDevicePropertyAvailableNominalSampleRates:
    ( (AudioValueRange *) data )->mMinimum = 44100;
    ( (AudioValueRange *) data )->mMaximum = 48000;
    return noErr;
  case kAudioDevicePropertyNominalSampleRate: *(Float64 *) data = rate; return noErr;
  case kAudioDevicePropertyBufferFrameSizeRange:
    ( (AudioValueRange *) data )->mMinimum = 15;
    ( (AudioValueRange *) data )->mMaximum = 4096;
    return noErr;
  case kAudioDevicePropertyBufferFrameSize: *number = 256; return noErr;
  case kAudioDevicePropertyDeviceIsAlive: *number = 1; return noErr;
  case kAudioStreamPropertyVirtualFormat:
  case kAudioStreamPropertyPhysicalFormat: {
    AudioStreamBasicDescription *format = (AudioStreamBasicDescription *) data;
    memset( format, 0, sizeof( *format ) );
    format->mSampleRate = rate;
    format->mFormatID = kAudioFormatLinearPCM;
    format->mBitsPerChannel = 32;
    return noErr;
  }
  }
  return kAudioHardwareUnknownPropertyError;
}

OSStatus AudioObjectSetPropertyData( AudioObjectID id, const AudioObjectPropertyAddress *property, UInt32, const void *, UInt32, const void *data )
{
  if ( property->mSelector == kAudioDevicePropertyNominalSampleRate ) {
    const Float64 wanted = *(const Float64 *) data;
    if ( rateIsLate ) {
      const CFStringRef modes[] = { CFSTR( kAudioHardwareRunLoopMode ), kCFRunLoopDefaultMode };
      for ( int i=0; i<2; i++ ) {
        CFRunLoopTimerRef timer = CFRunLoopTimerCreateWithHandler( NULL, 0, 0, 0, 0, ^( CFRunLoopTimerRef ) {
          if ( i == 0 ) rate = wanted;
          else otherEvents++;
        } );
        CFRunLoopAddTimer( CFRunLoopGetMain(), timer, modes[i] );
        CFRelease( timer );
      }
    }
    else rate = wanted;
  }
  if ( property->mSelector == kAudioHardwarePropertyRunLoop ) runLoops++;
  if ( property->mSelector != kAudioDevicePropertyHogMode ) return noErr;
  Device *device = find( id );
  if ( !device ) return kAudioHardwareBadObjectError;
  if ( device->refuses ) return kAudioHardwareIllegalOperationError;
  // The system ignores the value: it gives a free device to the process, takes
  // it back from this process, and leaves it with another one.
  if ( device->owner == -1 ) device->owner = getpid();
  else if ( device->owner == getpid() ) {
    device->owner = -1;
    device->usedAfter = device->usedAfter || device->procs > 0;
  }
  return noErr;
}

Boolean AudioObjectHasProperty( AudioObjectID, const AudioObjectPropertyAddress * ) { return true; }
OSStatus AudioObjectAddPropertyListenerBlock( AudioObjectID, const AudioObjectPropertyAddress *, dispatch_queue_t, AudioObjectPropertyListenerBlock ) { return noErr; }
OSStatus AudioObjectRemovePropertyListenerBlock( AudioObjectID, const AudioObjectPropertyAddress *, dispatch_queue_t, AudioObjectPropertyListenerBlock ) { return noErr; }

OSStatus AudioDeviceCreateIOProcIDWithBlock( AudioDeviceIOProcID *proc, AudioDeviceID id, dispatch_queue_t, AudioDeviceIOBlock )
{
  if ( procFails ) return kAudioHardwareUnspecifiedError;
  find( id )->procs++;
  *proc = (AudioDeviceIOProcID) find( id );
  return noErr;
}

OSStatus AudioDeviceDestroyIOProcID( AudioDeviceID id, AudioDeviceIOProcID )
{
  if ( Device *device = find( id ) ) device->procs--;
  return noErr;
}

OSStatus AudioDeviceStart( AudioDeviceID, AudioDeviceIOProcID ) { return noErr; }
OSStatus AudioDeviceStop( AudioDeviceID, AudioDeviceIOProcID ) { return noErr; }

} // extern "C"

/*************** The tests ***************/

static int callback( void *, void *, unsigned int, double, RtAudioStreamStatus, void * ) { return 0; }

static void onError( RtAudioErrorType, const std::string & ) {}

// The output is on one device, and the input on the same or on the other one.
static bool open( RtAudio &audio, int output, int input, RtAudioStreamFlags flags = RTAUDIO_HOG_DEVICE )
{
  const std::vector<unsigned int> ids = audio.getDeviceIds();
  RtAudio::StreamParameters parameters[2];
  if ( ids.size() == 2 ) {
    if ( output >= 0 ) parameters[0].deviceId = ids[output];
    if ( input >= 0 ) parameters[1].deviceId = ids[input];
  }
  parameters[0].nChannels = parameters[1].nChannels = 2;
  RtAudio::StreamOptions options;
  options.flags = flags;
  unsigned int frames = 256;
  return audio.openStream( output >= 0 ? &parameters[0] : NULL, input >= 0 ? &parameters[1] : NULL, RTAUDIO_FLOAT32, 48000, &frames, callback, NULL, &options ) == RTAUDIO_NO_ERROR;
}

static bool free( int device ) { return devices[device].owner == -1 && !devices[device].usedAfter; }

static void testExclusive()
{
  const pid_t own = getpid();
  const int directions[][2] = { { 0, -1 }, { -1, 1 }, { 0, 0 }, { 0, 1 } };
  for ( const int *side : directions ) {
    reset();
    RtAudio audio( RtAudio::MACOSX_CORE, onError );
    for ( int i=0; i<2; i++ ) {
      CHECK( open( audio, side[0], side[1] ) );
      for ( int d=0; d<2; d++ ) CHECK( devices[d].owner == ( side[0] == d || side[1] == d ? own : -1 ) );
      if ( i ) CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
      audio.closeStream();
      CHECK( free( 0 ) && free( 1 ) );
    }
    // Without the flag nothing is taken.
    CHECK( open( audio, side[0], side[1], 0 ) );
    CHECK( free( 0 ) && free( 1 ) );
  }

  // The stream does not open: at a step after the one that takes the device,
  // and at the second device.
  const UInt32 steps[] = { kAudioDevicePropertyNominalSampleRate, kAudioStreamPropertyPhysicalFormat, 0 };
  for ( UInt32 selector : steps ) {
    reset();
    RtAudio audio( RtAudio::MACOSX_CORE, onError );
    CHECK( audio.getDeviceIds().size() == 2 );
    fails = selector;
    procFails = selector == 0;
    CHECK( !open( audio, 0, -1 ) && free( 0 ) );
    CHECK( !open( audio, 0, 0 ) && free( 0 ) );
    CHECK( !open( audio, 0, 1 ) && free( 0 ) && free( 1 ) );
  }
  reset();
  {
    RtAudio audio( RtAudio::MACOSX_CORE, onError );
    devices[1].refuses = true;
    CHECK( !open( audio, 0, 1 ) && free( 0 ) && free( 1 ) );
  }

  // Two streams of the process want the same device. It stays with the second.
  reset();
  {
    RtAudio first( RtAudio::MACOSX_CORE, onError );
    {
      RtAudio second( RtAudio::MACOSX_CORE, onError );
      CHECK( open( first, 0, -1 ) && open( second, 0, 1 ) );
      first.closeStream();
      CHECK( devices[0].owner == own && devices[1].owner == own );
      CHECK( open( first, 0, -1 ) );
    } // closes the second
    CHECK( devices[0].owner == own && free( 1 ) );
  }
  CHECK( free( 0 ) );

  // The application has taken it by itself, and another process has it.
  for ( pid_t owner : { own, OTHER } ) {
    reset();
    RtAudio audio( RtAudio::MACOSX_CORE, onError );
    devices[0].owner = owner;
    CHECK( open( audio, 0, 0 ) );
    audio.closeStream();
    CHECK( devices[0].owner == owner );
  }

  // The application gives the device back while a stream has it. The close
  // must not take it again, and another stream takes it for both.
  reset();
  {
    RtAudio first( RtAudio::MACOSX_CORE, onError ), second( RtAudio::MACOSX_CORE, onError );
    CHECK( open( first, 0, -1 ) );
    devices[0].owner = -1;
    first.closeStream();
    CHECK( free( 0 ) );
    CHECK( open( first, 0, -1 ) );
    devices[0].owner = -1;
    CHECK( open( second, 0, -1 ) && devices[0].owner == own );
    second.closeStream();
    CHECK( devices[0].owner == own );
  }
  CHECK( free( 0 ) );

  // The device is gone when the stream closes, and another one gets its number.
  reset();
  {
    RtAudio audio( RtAudio::MACOSX_CORE, onError );
    CHECK( open( audio, 0, -1 ) );
    devices[0].gone = true;
    audio.closeStream();
    reset();
    CHECK( open( audio, 0, -1 ) && devices[0].owner == own );
  }
  CHECK( free( 0 ) );
}

static void testNames()
{
  const struct { UInt32 empty; const char *name, *uid; } cases[] = {
    { 0, "speaker: speaker", "speaker" }, { kAudioObjectPropertyManufacturer, "speaker", "speaker" },
    { kAudioObjectPropertyName, "speaker: ", "speaker" }, { kAudioDevicePropertyDeviceUID, "speaker: speaker", "" } };
  for ( const auto &one : cases ) {
    reset();
    empty = one.empty;
    RtAudio audio( RtAudio::MACOSX_CORE, onError );
    const std::vector<unsigned int> ids = audio.getDeviceIds();
    CHECK( ids.size() == 2 );
    if ( ids.empty() ) continue;
    CHECK( audio.getDeviceInfo( ids[0] ).name == one.name );
    CHECK( audio.getDeviceInfo( ids[0] ).uid == one.uid );
  }

  // Characters that the encoding of the system does not have, if it is not UTF-8.
  reset();
  devices[0].name = "\xe9\x9f\xb3";
  RtAudio audio( RtAudio::MACOSX_CORE, onError );
  const std::vector<unsigned int> ids = audio.getDeviceIds();
  CHECK( ids.size() == 2 );
  if ( ids.empty() ) return;
#if defined( UNICODE ) || defined( _UNICODE )
  CHECK( audio.getDeviceInfo( ids[0] ).name == "\xe9\x9f\xb3: \xe9\x9f\xb3" );
#else
  CHECK( audio.getDeviceInfo( ids[0] ).name == ": " || CFStringGetSystemEncoding() != kCFStringEncodingMacRoman );
#endif
  CHECK( audio.getDeviceInfo( ids[0] ).uid == "\xe9\x9f\xb3" );
}

static void testRunLoop()
{
  reset();
  runLoops = 0;
  {
    RtAudio audio( RtAudio::MACOSX_CORE, onError );
    CHECK( runLoops == 1 );
    rtaudio_t handle = rtaudio_create( RTAUDIO_API_MACOSX_CORE );
    CHECK( runLoops == 2 );
    rtaudio_destroy( handle );
  }
  runLoops = 0;
  for ( RtAudio::Api api : { RtAudio::MACOSX_CORE, RtAudio::UNSPECIFIED } ) {
    RtAudio audio( api, onError, RTAUDIO_NO_GLOBAL_CHANGES );
    CHECK( audio.getCurrentApi() == RtAudio::MACOSX_CORE );
    CHECK( open( audio, 0, 1, 0 ) && audio.startStream() == RTAUDIO_NO_ERROR );
    audio.closeStream();
  }
  rtaudio_t handle = rtaudio_create_with_flags( RTAUDIO_API_MACOSX_CORE, RTAUDIO_FLAGS_NO_GLOBAL_CHANGES );
  CHECK( rtaudio_device_count( handle ) == 2 );
  rtaudio_destroy( handle );
  CHECK( runLoops == 0 );

  // The system tells the new rate on the main thread, which opens the stream.
  // Other events of the program must not run there.
  rateIsLate = true;
  {
    RtAudio audio( RtAudio::MACOSX_CORE, onError, RTAUDIO_NO_GLOBAL_CHANGES );
    const std::vector<unsigned int> ids = audio.getDeviceIds();
    CHECK( ids.size() == 2 );
    RtAudio::StreamParameters parameters;
    if ( ids.size() == 2 ) parameters.deviceId = ids[0];
    parameters.nChannels = 2;
    unsigned int frames = 256;
    CHECK( audio.openStream( &parameters, NULL, RTAUDIO_FLOAT32, 44100, &frames, callback ) == RTAUDIO_NO_ERROR );
    CHECK( rate == 44100 );
  }
  CHECK( otherEvents == 0 );
  rateIsLate = false;
  rate = 48000;
}

int main( void )
{
  testNames();
  testExclusive();
  testRunLoop();
  std::cout << ( failures ? "coreprocess: FAILED" : "coreprocess: passed" ) << std::endl;
  return failures ? 1 : 0;
}
