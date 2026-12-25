/******************************************/
/*
  coredevice.cpp

  Tests what RtAudio tells about a CoreAudio
  device, and the loss of the open device. The
  device is a private aggregate device that the
  test makes from the system output device and
  removes again, so nobody has to pull a plug.
  Only silence is played, and no setting of the
  system is changed.

  usage: coredevice <seconds> <input>
    seconds = time for the random part (default = 5)
    input = 1 to test the default input device
            too (default = 0; macOS can ask for
            the permission to use the microphone)
*/
/******************************************/

#include "RtAudio.h"
#include "rtaudio_c.h"
#include <CoreAudio/CoreAudio.h>
#include <CoreAudio/HostTime.h>
#include <CoreFoundation/CoreFoundation.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <unistd.h>

static const char *AGGREGATE_UID = "org.rtaudio.test.aggregate";
static int failures = 0;

#define CHECK( condition ) check( ( condition ), #condition, __LINE__ )

static bool check( bool ok, const char *text, int line )
{
  if ( !ok ) {
    ++failures;
    std::cout << "FAILED, line " << line << ": " << text << std::endl;
  }
  return ok;
}

static void sleepMs( int ms ) { std::this_thread::sleep_for( std::chrono::milliseconds( ms ) ); }

template<typename F> static bool waitFor( F condition, int ms = 3000 )
{
  for ( int i=0; i<ms && !condition(); i++ ) sleepMs( 1 );
  return condition();
}

// ---- What CoreAudio itself says

static UInt32 getUInt32( AudioObjectID id, AudioObjectPropertySelector selector,
                         AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal )
{
  AudioObjectPropertyAddress address = { selector, scope, 0 };
  UInt32 value = 0, size = sizeof( value );
  AudioObjectGetPropertyData( id, &address, 0, NULL, &size, &value );
  return value;
}

static CFStringRef copyUid( AudioObjectID id )
{
  AudioObjectPropertyAddress address = { kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal, 0 };
  CFStringRef uid = NULL;
  UInt32 size = sizeof( uid );
  AudioObjectGetPropertyData( id, &address, 0, NULL, &size, &uid );
  return uid;
}

static std::string toString( CFStringRef text )
{
  char buffer[1024] = "";
  if ( text ) CFStringGetCString( text, buffer, sizeof( buffer ), kCFStringEncodingUTF8 );
  return buffer;
}

static AudioObjectID findDevice( const std::string &uid )
{
  AudioObjectPropertyAddress address = { kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, 0 };
  UInt32 size = 0;
  AudioObjectGetPropertyDataSize( kAudioObjectSystemObject, &address, 0, NULL, &size );
  std::vector<AudioObjectID> ids( size / sizeof( AudioObjectID ) );
  AudioObjectGetPropertyData( kAudioObjectSystemObject, &address, 0, NULL, &size, ids.data() );
  for ( AudioObjectID id : ids ) {
    CFStringRef text = copyUid( id );
    const bool found = toString( text ) == uid;
    if ( text ) CFRelease( text );
    if ( found ) return id;
  }
  return 0;
}

static long latencySum( AudioObjectID id, AudioObjectPropertyScope scope )
{
  AudioObjectPropertyAddress address = { kAudioDevicePropertyStreams, scope, 0 };
  AudioStreamID streams[64];
  UInt32 size = sizeof( streams );
  AudioObjectGetPropertyData( id, &address, 0, NULL, &size, streams );
  return (long) getUInt32( id, kAudioDevicePropertyBufferFrameSize ) + getUInt32( id, kAudioDevicePropertySafetyOffset, scope )
    + getUInt32( id, kAudioDevicePropertyLatency, scope ) + getUInt32( streams[0], kAudioStreamPropertyLatency );
}

// ---- A device that can be unplugged

class Aggregate
{
public:
  Aggregate() : id( 0 ) { plug(); }
  ~Aggregate() { unplug(); }

  bool plug()
  {
    AudioObjectID output = getUInt32( kAudioObjectSystemObject, kAudioHardwarePropertyDefaultSystemOutputDevice );
    CFStringRef subUid = copyUid( output );
    if ( !subUid ) return false;
    CFStringRef uid = CFStringCreateWithCString( NULL, AGGREGATE_UID, kCFStringEncodingUTF8 );
    const int one = 1;
    CFNumberRef yes = CFNumberCreate( NULL, kCFNumberIntType, &one );
    const void *subKey = CFSTR( kAudioSubDeviceUIDKey );
    const void *subValue = subUid;
    CFDictionaryRef sub = CFDictionaryCreate( NULL, &subKey, &subValue, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks );
    CFArrayRef list = CFArrayCreate( NULL, (const void **) &sub, 1, &kCFTypeArrayCallBacks );
    const void *keys[] = { CFSTR( kAudioAggregateDeviceUIDKey ), CFSTR( kAudioAggregateDeviceNameKey ),
                           CFSTR( kAudioAggregateDeviceSubDeviceListKey ), CFSTR( kAudioAggregateDeviceIsPrivateKey ) };
    const void *values[] = { uid, CFSTR( "RtAudio test" ), list, yes };
    CFDictionaryRef description = CFDictionaryCreate( NULL, keys, values, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks );
    const OSStatus result = AudioHardwareCreateAggregateDevice( description, &id );
    CFRelease( description ); CFRelease( list ); CFRelease( sub ); CFRelease( yes ); CFRelease( uid ); CFRelease( subUid );
    // The new device appears in the list of the system a moment later.
    return result == noErr && waitFor( [this] {
      return findDevice( AGGREGATE_UID ) == id && getUInt32( id, kAudioDevicePropertyDeviceIsAlive ) == 1;
    } );
  }

  void unplug()
  {
    if ( id ) AudioHardwareDestroyAggregateDevice( id );
    id = 0;
  }

  AudioObjectID id;
};

// ---- A stream on it

struct Events {
  std::atomic<int> callbacks, inside, disconnects, others, sleep, result, xruns;
  std::atomic<bool> insideAtReport;
  Events() : callbacks( 0 ), inside( 0 ), disconnects( 0 ), others( 0 ), sleep( 0 ), result( 0 ), xruns( 0 ), insideAtReport( false ) {}

  RtAudioErrorCallback errors()
  {
    return [this]( RtAudioErrorType type, const std::string &text ) {
      if ( type == RTAUDIO_DEVICE_DISCONNECT ) {
        if ( inside ) insideAtReport = true;
        ++disconnects;
      }
      else if ( type != RTAUDIO_WARNING ) {
        ++others;
        lastError = text;
      }
    };
  }
  std::string lastError, openError;
};

static int silence( void *output, void *, unsigned int nFrames, double, RtAudioStreamStatus status, void *user )
{
  Events *events = (Events *) user;
  events->inside++;
  events->callbacks++;
  if ( status ) events->xruns |= (int) status;
  if ( output ) memset( output, 0, nFrames * 2 * sizeof( float ) );
  if ( events->sleep ) sleepMs( events->sleep );
  if ( output ) memset( output, 0, nFrames * 2 * sizeof( float ) ); // the buffer must still be there
  events->inside--;
  return events->result;
}

static unsigned int idOf( RtAudio &audio, const std::string &uid )
{
  for ( unsigned int id : audio.getDeviceIds() )
    if ( audio.getDeviceInfo( id ).uid == uid ) return id;
  return 0;
}

static RtAudioErrorType open( RtAudio &audio, Events &events, const std::string &uid = AGGREGATE_UID, bool input = false )
{
  RtAudio::StreamParameters parameters;
  parameters.deviceId = idOf( audio, uid );
  if ( parameters.deviceId == 0 ) return RTAUDIO_INVALID_DEVICE;
  const RtAudio::DeviceInfo info = audio.getDeviceInfo( parameters.deviceId );
  parameters.nChannels = input ? 1 : 2;
  unsigned int frames = 512;
  // The current rate, so that the setting of the hardware does not change.
  const RtAudioErrorType result = audio.openStream( input ? NULL : &parameters, input ? &parameters : NULL, RTAUDIO_FLOAT32,
                                                    info.currentSampleRate, &frames, &silence, &events );
  if ( result != RTAUDIO_NO_ERROR ) events.openError = audio.getErrorText();
  return result;
}

// ---- The tests

static void testIdentity()
{
  std::cout << "identity" << std::endl;
  Aggregate device;
  Events events;
  RtAudio first( RtAudio::MACOSX_CORE, events.errors() );
  std::set<std::string> uids;
  for ( unsigned int id : first.getDeviceIds() ) {
    const RtAudio::DeviceInfo info = first.getDeviceInfo( id );
    CHECK( !info.uid.empty() );
    CHECK( findDevice( info.uid ) != 0 );
    CHECK( uids.insert( info.uid ).second );
  }
  const unsigned int before = idOf( first, AGGREGATE_UID );
  CHECK( before != 0 );

  // Unplugged and plugged in again: a new ID, the same identifier.
  device.unplug();
  CHECK( waitFor( [&] { return idOf( first, AGGREGATE_UID ) == 0; } ) );
  CHECK( device.plug() );
  CHECK( waitFor( [&] { return idOf( first, AGGREGATE_UID ) != 0; } ) );
  CHECK( idOf( first, AGGREGATE_UID ) != before );

  // The C API never cuts an identifier.
  rtaudio_t audio = rtaudio_create( RTAUDIO_API_MACOSX_CORE );
  bool found = false;
  for ( int i=0; i<rtaudio_device_count( audio ); i++ ) {
    const unsigned int id = rtaudio_get_device_id( audio, i );
    char text[64] = "x";
    const unsigned int length = rtaudio_get_device_uid( audio, id, NULL, 0 );
    CHECK( length > 0 );
    if ( length == strlen( AGGREGATE_UID ) && rtaudio_get_device_uid( audio, id, text, length + 1 ) == length
         && !strcmp( text, AGGREGATE_UID ) ) {
      found = true;
      CHECK( rtaudio_get_device_uid( audio, id, text, length ) == length );
      CHECK( text[0] == 0 );
    }
  }
  CHECK( found );
  const rtaudio_stream_timestamps_t none = rtaudio_get_stream_timestamps( audio );
  CHECK( !none.has_output_time && !none.has_input_time );
  rtaudio_destroy( audio );
}

static void testLatency( const std::string &uid, bool input )
{
  std::cout << "latency, " << ( input ? "input " : "output " ) << uid << std::endl;
  Events events;
  RtAudio audio( RtAudio::MACOSX_CORE, events.errors() );
  if ( !CHECK( open( audio, events, uid, input ) == RTAUDIO_NO_ERROR ) ) return;
  const long expected = latencySum( findDevice( uid ), input ? kAudioDevicePropertyScopeInput : kAudioDevicePropertyScopeOutput );
  CHECK( expected > 0 );
  CHECK( audio.getStreamLatency() == expected );
  CHECK( audio.getStreamOutputLatency() == ( input ? 0 : expected ) );
  CHECK( audio.getStreamInputLatency() == ( input ? expected : 0 ) );
  CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
  CHECK( audio.getStreamLatency() == expected );
  std::cout << "  " << expected << " frames" << std::endl;
}

struct Times {
  RtAudio *audio;
  std::atomic<int> count, result;
  RtAudio::StreamTimestamps stamps[200];
  UInt64 now[200];
  Times() : audio( NULL ), count( 0 ), result( 0 ) {}
};

static int recordTimes( void *output, void *, unsigned int nFrames, double, RtAudioStreamStatus, void *user )
{
  Times *times = (Times *) user;
  if ( output ) memset( output, 0, nFrames * 2 * sizeof( float ) );
  const int i = times->count;
  if ( i < 200 ) {
    times->stamps[i] = times->audio->getStreamTimestamps();
    times->now[i] = AudioConvertHostTimeToNanos( AudioGetCurrentHostTime() );
    times->count = i + 1;
  }
  return times->result;
}

// An input that has the rate already, because the test changes no setting.
static unsigned int otherInput( RtAudio &audio, unsigned int rate, const std::string &notUid )
{
  unsigned int result = 0;
  for ( unsigned int id : audio.getDeviceIds() ) {
    const RtAudio::DeviceInfo info = audio.getDeviceInfo( id );
    if ( info.inputChannels > 0 && info.currentSampleRate == rate && info.uid != notUid ) result = id;
  }
  return result;
}

// directions: 1 = output, 2 = input, 3 = both
static void testTimestamps( const std::string &outputUid, const std::string &inputUid, int directions )
{
  std::cout << "time stamps, " << ( directions == 1 ? "output" : directions == 2 ? "input" : "duplex" ) << std::endl;
  Events events;
  RtAudio audio( RtAudio::MACOSX_CORE, events.errors() );
  Times times;
  times.audio = &audio;
  times.count = 0;
  RtAudio::StreamParameters output, input;
  output.nChannels = 2;
  input.nChannels = 1;
  if ( directions & 1 ) output.deviceId = idOf( audio, outputUid );
  if ( directions & 2 ) input.deviceId = idOf( audio, inputUid );
  const unsigned int rate = audio.getDeviceInfo( directions & 1 ? output.deviceId : input.deviceId ).currentSampleRate;
  if ( directions == 3 && audio.getDeviceInfo( input.deviceId ).currentSampleRate != rate ) {
    input.deviceId = otherInput( audio, rate, "" );
    if ( input.deviceId == 0 ) {
      std::cout << "  skipped: no input device has the sample rate of the output device" << std::endl;
      return;
    }
  }
  unsigned int frames = 512;
  if ( !CHECK( audio.openStream( directions & 1 ? &output : NULL, directions & 2 ? &input : NULL, RTAUDIO_FLOAT32,
                                 rate, &frames, &recordTimes, &times ) == RTAUDIO_NO_ERROR ) ) return;
  CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
  CHECK( waitFor( [&] { return times.count >= 200; }, 10000 ) );
  RtAudio::StreamTimestamps outside = audio.getStreamTimestamps();
  CHECK( !outside.hasOutputTime && !outside.hasInputTime && outside.outputTime == 0 && outside.inputTime == 0 );
  CHECK( audio.stopStream() == RTAUDIO_NO_ERROR );

  const double period = 1e9 * frames / rate;
  bool present = true, order = true;
  // The first callbacks are left out, because the clock of a device settles then.
  int late = 0;
  for ( int i=50; i<200; i++ ) {
    const RtAudio::StreamTimestamps &stamp = times.stamps[i];
    // The input of two devices can come too late for a callback, which then
    // gets silence and no time for it.
    if ( directions == 3 && !stamp.hasInputTime ) {
      present = present && stamp.hasOutputTime && stamp.inputTime == 0;
      ++late;
      continue;
    }
    present = present && stamp.hasOutputTime == !!( directions & 1 ) && stamp.hasInputTime == !!( directions & 2 );
    if ( directions & 1 ) order = order && stamp.outputTime > times.now[i] && stamp.outputTime < times.now[i] + 1000000000ull;
    if ( directions & 2 ) order = order && stamp.inputTime < times.now[i] && stamp.inputTime + 1000000000ull > times.now[i];
  }
  CHECK( present );
  CHECK( order );
  CHECK( late <= 3 );
  const RtAudio::StreamTimestamps &a = times.stamps[50], &b = times.stamps[199];
  if ( directions & 1 ) {
    const double measured = double( b.outputTime - a.outputTime ) / 149;
    CHECK( std::fabs( measured / period - 1 ) < 0.002 );
    std::cout << "  output " << ( b.outputTime - times.now[199] ) / 1e6 << " ms ahead, " << measured / 1e6 << " ms apart, "
              << period / 1e6 << " expected" << std::endl;
  }
  if ( directions & 2 ) {
    int first = 50, last = 199;
    while ( first < 100 && !times.stamps[first].hasInputTime ) ++first;
    while ( last > 150 && !times.stamps[last].hasInputTime ) --last;
    const double measured = double( times.stamps[last].inputTime - times.stamps[first].inputTime ) / ( last - first );
    CHECK( std::fabs( measured / period - 1 ) < 0.01 );
    std::cout << "  input " << ( times.now[last] - times.stamps[last].inputTime ) / 1e6 << " ms ago, " << measured / 1e6 << " ms apart, "
              << period / 1e6 << " expected" << std::endl;
  }
}

// Other code of the process gives the device another buffer size while the
// stream runs. The callback goes on with its own size, and without a gap.
static void testBufferSize()
{
  std::cout << "another buffer size of the device" << std::endl;
  Aggregate device;
  Events events;
  RtAudio audio( RtAudio::MACOSX_CORE, events.errors() );
  const AudioObjectID id = device.id;
  const UInt32 before = getUInt32( id, kAudioDevicePropertyBufferFrameSize );
  auto setSize = [id]( UInt32 frames ) {
    AudioObjectPropertyAddress address = { kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal, 0 };
    AudioObjectSetPropertyData( id, &address, 0, NULL, sizeof( frames ), &frames );
    return waitFor( [=] { return getUInt32( id, kAudioDevicePropertyBufferFrameSize ) == frames; } );
  };
  RtAudio::StreamParameters parameters;
  parameters.deviceId = idOf( audio, AGGREGATE_UID );
  parameters.nChannels = 2;
  const unsigned int rate = audio.getDeviceInfo( parameters.deviceId ).currentSampleRate;
  unsigned int frames = 256;
  static Times times;
  times.audio = &audio;
  if ( !CHECK( audio.openStream( &parameters, NULL, RTAUDIO_FLOAT32, rate, &frames, &recordTimes, &times ) == RTAUDIO_NO_ERROR ) ) return;
  if ( !CHECK( frames == 256 ) ) return;
  times.count = 200;
  CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
  const double period = 1e9 * frames / rate;
  for ( UInt32 size : { 1024u, 128u, 480u, 100u, 256u } ) {
    if ( !CHECK( setSize( size ) ) ) continue;
    sleepMs( 200 );
    double worst = 0;
    // On a busy machine the HAL misses a cycle, or corrects its clock by
    // more than a frame. So one of several series must be exact.
    for ( int attempt=0; attempt<6 && ( attempt == 0 || worst >= 1e9 / rate ); attempt++ ) {
      times.count = 0;
      if ( !CHECK( waitFor( [&] { return times.count >= 200; } ) ) ) break;
      worst = 0;
      for ( int i=1; i<200; i++ ) {
        const double apart = (double) times.stamps[i].outputTime - (double) times.stamps[i-1].outputTime;
        worst = std::max( worst, std::fabs( apart - period ) );
      }
    }
    const double measured = double( times.stamps[199].outputTime - times.stamps[0].outputTime ) / 199;
    CHECK( std::fabs( measured / period - 1 ) < 0.002 );
    CHECK( worst < 1e9 / rate ); // each block follows the one before it to the frame
    std::cout << "  " << size << ": " << measured / 1e6 << " ms apart, " << period / 1e6 << " expected, at most "
              << worst / 1e3 << " us off" << std::endl;
  }
  // The end of a stream with another size, and the start of the next.
  CHECK( setSize( 1024 ) );
  CHECK( audio.stopStream() == RTAUDIO_NO_ERROR );
  times.count = 0;
  CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
  CHECK( waitFor( [&] { return times.count >= 20; } ) );
  CHECK( audio.stopStream() == RTAUDIO_NO_ERROR );
  setSize( before );
}

static void testOverload( const std::string &uid, bool input )
{
  std::cout << "lost samples, " << ( input ? "input" : "output" ) << std::endl;
  Events events;
  RtAudio audio( RtAudio::MACOSX_CORE, events.errors() );
  if ( !CHECK( open( audio, events, uid, input ) == RTAUDIO_NO_ERROR ) ) return;
  CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
  CHECK( waitFor( [&] { return events.callbacks > 20; } ) );
  events.xruns = 0;
  events.sleep = 100;
  sleepMs( 250 );
  events.sleep = 0;
  CHECK( waitFor( [&] { return events.xruns != 0; } ) );
  CHECK( events.xruns == (int) ( input ? RTAUDIO_INPUT_OVERFLOW : RTAUDIO_OUTPUT_UNDERFLOW ) );
}

static void testStops()
{
  std::cout << "stops" << std::endl;
  Aggregate device;
  Events events;
  RtAudio audio( RtAudio::MACOSX_CORE, events.errors() );
  if ( !CHECK( open( audio, events ) == RTAUDIO_NO_ERROR ) ) return;
  for ( int i=0; i<9; i++ ) {
    events.callbacks = 0;
    events.result = 0;
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( waitFor( [&] { return events.callbacks > 2; } ) );
    if ( i % 3 == 0 ) CHECK( audio.stopStream() == RTAUDIO_NO_ERROR );
    else { // the callback asks for a stop, and the next start follows at once
      events.result = i % 3;
      CHECK( waitFor( [&] { return !audio.isStreamRunning(); } ) );
    }
  }
  CHECK( events.others == 0 );
  CHECK( events.disconnects == 0 );
}

static void checkLost( RtAudio &audio, Events &events )
{
  CHECK( waitFor( [&] { return events.disconnects > 0; } ) );
  CHECK( !audio.isStreamOpen() );
  CHECK( !events.insideAtReport );
  const int callbacks = events.callbacks;
  sleepMs( 60 );
  CHECK( events.callbacks == callbacks );
  CHECK( events.disconnects == 1 );
  if ( !CHECK( events.others == 0 ) ) std::cout << "  " << events.lastError << std::endl;
}

static void testLoss()
{
  std::cout << "loss while the stream runs" << std::endl;
  {
    Aggregate device;
    Events events;
    RtAudio audio( RtAudio::MACOSX_CORE, events.errors() );
    CHECK( open( audio, events ) == RTAUDIO_NO_ERROR );
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( waitFor( [&] { return events.callbacks > 5; } ) );
    device.unplug();
    checkLost( audio, events );

    // The device comes back and is found by its identifier.
    CHECK( device.plug() );
    CHECK( waitFor( [&] { return idOf( audio, AGGREGATE_UID ) != 0; } ) );
    events.callbacks = 0;
    CHECK( open( audio, events ) == RTAUDIO_NO_ERROR );
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( waitFor( [&] { return events.callbacks > 5; } ) );
    CHECK( audio.stopStream() == RTAUDIO_NO_ERROR );
  }

  std::cout << "loss while the callback runs" << std::endl;
  {
    Aggregate device;
    Events events;
    RtAudio audio( RtAudio::MACOSX_CORE, events.errors() );
    CHECK( open( audio, events ) == RTAUDIO_NO_ERROR );
    events.sleep = 150;
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( waitFor( [&] { return events.inside > 0; } ) );
    device.unplug();
    checkLost( audio, events );
  }

  std::cout << "loss while the stream stops" << std::endl;
  {
    Aggregate device;
    Events events;
    RtAudio audio( RtAudio::MACOSX_CORE, events.errors() );
    CHECK( open( audio, events ) == RTAUDIO_NO_ERROR );
    events.sleep = 100;
    CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
    CHECK( waitFor( [&] { return events.inside > 0; } ) );
    std::thread plug( [&] { sleepMs( 20 ); device.unplug(); } );
    const auto start = std::chrono::steady_clock::now();
    const RtAudioErrorType result = audio.stopStream();
    CHECK( std::chrono::steady_clock::now() - start < std::chrono::milliseconds( 900 ) );
    CHECK( result == RTAUDIO_NO_ERROR || result == RTAUDIO_DEVICE_DISCONNECT );
    plug.join();
    checkLost( audio, events );
  }

  std::cout << "loss of a stopped stream" << std::endl;
  {
    Aggregate device;
    Events events;
    RtAudio audio( RtAudio::MACOSX_CORE, events.errors() );
    CHECK( open( audio, events ) == RTAUDIO_NO_ERROR );
    device.unplug();
    checkLost( audio, events );
  }

  std::cout << "another stream from the error callback" << std::endl;
  {
    Aggregate device;
    Events events, next;
    std::unique_ptr<RtAudio> audio;
    std::atomic<int> reopened( 0 );
    const std::string other = toString( copyUid( getUInt32( kAudioObjectSystemObject, kAudioHardwarePropertyDefaultSystemOutputDevice ) ) );
    audio.reset( new RtAudio( RtAudio::MACOSX_CORE, [&]( RtAudioErrorType type, const std::string & ) {
      if ( type != RTAUDIO_DEVICE_DISCONNECT ) return;
      if ( open( *audio, next, other ) == RTAUDIO_NO_ERROR && audio->startStream() == RTAUDIO_NO_ERROR ) reopened = 1;
    } ) );
    CHECK( open( *audio, events ) == RTAUDIO_NO_ERROR );
    CHECK( audio->startStream() == RTAUDIO_NO_ERROR );
    device.unplug();
    CHECK( waitFor( [&] { return reopened && next.callbacks > 5; } ) );
    CHECK( audio->isStreamRunning() );
  }

  std::cout << "destruction in the error callback" << std::endl;
  {
    Aggregate device;
    Events events;
    std::atomic<bool> destroyed( false );
    RtAudio *audio = 0;
    audio = new RtAudio( RtAudio::MACOSX_CORE, [&]( RtAudioErrorType type, const std::string & ) {
      if ( type != RTAUDIO_DEVICE_DISCONNECT ) return;
      delete audio;
      destroyed = true;
    } );
    CHECK( open( *audio, events ) == RTAUDIO_NO_ERROR );
    CHECK( audio->startStream() == RTAUDIO_NO_ERROR );
    device.unplug();
    CHECK( waitFor( [&] { return destroyed.load(); } ) );
  }
}

static void testLossWhileOpening()
{
  std::cout << "loss while the stream opens" << std::endl;
  int refused = 0, reported = 0;
  for ( int round=0; round<60; round++ ) {
    Aggregate device;
    Events events;
    RtAudio audio( RtAudio::MACOSX_CORE, events.errors() );
    RtAudio::StreamParameters parameters;
    parameters.deviceId = idOf( audio, AGGREGATE_UID );
    parameters.nChannels = 2;
    const unsigned int rate = audio.getDeviceInfo( parameters.deviceId ).currentSampleRate;
    unsigned int frames = 512;
    // In the first rounds the device is gone already, but still in the list.
    if ( round < 5 ) {
      const AudioObjectID id = device.id;
      device.unplug();
      CHECK( waitFor( [&] { return getUInt32( id, kAudioDevicePropertyDeviceIsAlive ) != 1; } ) );
    }
    std::thread plug( [&] {
      usleep( round * 25 );
      device.unplug();
    } );
    const RtAudioErrorType result = audio.openStream( &parameters, NULL, RTAUDIO_FLOAT32, rate, &frames, &silence, &events );
    plug.join();
    if ( result == RTAUDIO_NO_ERROR ) {
      reported++;
      checkLost( audio, events );
    }
    else {
      refused++;
      CHECK( result == RTAUDIO_SYSTEM_ERROR );
      CHECK( !audio.isStreamOpen() );
      CHECK( events.disconnects == 0 );
    }
    CHECK( events.callbacks == 0 );
  }
  CHECK( refused >= 5 );
  CHECK( reported > 0 );
  std::cout << "  " << refused << " refused, " << reported << " opened and reported" << std::endl;
}

// The device disappears at a random moment while the stream is opened,
// started, stopped, closed and destroyed.
static void testRandomLoss( double seconds )
{
  std::cout << "loss at random moments" << std::endl;
  std::mt19937 random( 1783 );
  int rounds = 0, reported = 0, notOpened = 0;
  const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>( seconds );
  while ( std::chrono::steady_clock::now() < end ) {
    Aggregate device;
    Events events;
    std::thread plugs;
    {
      RtAudio audio( RtAudio::MACOSX_CORE, events.errors() );
      audio.getDeviceIds();
      events.sleep = random() % 4 == 0 ? 15 : 0;
      const int delay = random() % ( random() % 2 ? 60000 : 4000 ), action = random() % 5, pause = random() % 30;
      std::thread plug( [&] { usleep( delay ); device.unplug(); } );
      const bool opened = open( audio, events ) == RTAUDIO_NO_ERROR;
      if ( !opened ) {
        ++notOpened;
        CHECK( !audio.isStreamOpen() || events.disconnects > 0 );
      }
      else {
        audio.startStream();
        sleepMs( pause );
        if ( action == 0 ) audio.stopStream();
        if ( action == 1 ) audio.abortStream();
        if ( action == 2 ) audio.closeStream();
        if ( action == 3 ) { audio.stopStream(); audio.startStream(); }
      }
      if ( random() % 2 ) { // otherwise the destructor runs at the same time
        plug.join();
        if ( opened && action != 2 ) {
          CHECK( waitFor( [&] { return events.disconnects > 0; } ) );
          CHECK( !audio.isStreamOpen() );
        }
      }
      else plugs = std::move( plug );
    }
    CHECK( events.disconnects <= 1 );
    reported += events.disconnects;
    const int callbacks = events.callbacks, reports = events.disconnects;
    if ( plugs.joinable() ) plugs.join();
    sleepMs( 20 );
    CHECK( events.callbacks == callbacks );
    CHECK( events.disconnects == reports );
    ++rounds;
  }
  std::cout << "  " << rounds << " rounds, " << reported << " reported, " << notOpened << " not opened" << std::endl;
}

static bool setBufferSize( AudioObjectID id, UInt32 frames )
{
  AudioObjectPropertyAddress address = { kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal, 0 };
  AudioObjectSetPropertyData( id, &address, 0, NULL, sizeof( frames ), &frames );
  return waitFor( [=] { return getUInt32( id, kAudioDevicePropertyBufferFrameSize ) == frames; } );
}

// The same for each device of a duplex stream on two devices. The time
// stamps of the input say which block the callback gets.
static void testBufferSizeOfTwo( const std::string &outputUid, std::string inputUid )
{
  std::cout << "another buffer size of one of two devices" << std::endl;
  Events events;
  RtAudio audio( RtAudio::MACOSX_CORE, events.errors() );
  RtAudio::StreamParameters output, input;
  output.deviceId = idOf( audio, outputUid );
  input.deviceId = idOf( audio, inputUid );
  output.nChannels = 2;
  input.nChannels = 1;
  const unsigned int rate = audio.getDeviceInfo( output.deviceId ).currentSampleRate;
  if ( outputUid == inputUid || audio.getDeviceInfo( input.deviceId ).currentSampleRate != rate ) {
    input.deviceId = otherInput( audio, rate, outputUid );
    if ( input.deviceId == 0 ) {
      std::cout << "  skipped: no other device has the sample rate" << std::endl;
      return;
    }
    inputUid = audio.getDeviceInfo( input.deviceId ).uid;
  }
  std::cout << "  input " << inputUid << std::endl;
  const AudioObjectID ids[2] = { findDevice( outputUid ), findDevice( inputUid ) };
  const UInt32 before[2] = { getUInt32( ids[0], kAudioDevicePropertyBufferFrameSize ), getUInt32( ids[1], kAudioDevicePropertyBufferFrameSize ) };
  static Times times;
  times.audio = &audio;
  times.result = 0;
  const double period = 1e9 * 256 / rate;
  for ( int side=1; side>=0; side-- ) {
    for ( UInt32 size : { 1024u, 480u, 64u } ) {
      unsigned int frames = 256;
      times.count = 200;
      if ( !CHECK( audio.openStream( &output, &input, RTAUDIO_FLOAT32, rate, &frames, &recordTimes, &times ) == RTAUDIO_NO_ERROR ) ) return;
      CHECK( frames == 256 );
      CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
      sleepMs( 200 );
      if ( !CHECK( setBufferSize( ids[side], size ) ) ) return;
      sleepMs( 300 );
      int wrong = 200;
      for ( int attempt=0; attempt<4 && wrong > 0; attempt++ ) {
        times.count = 0;
        if ( !CHECK( waitFor( [&] { return times.count >= 200; } ) ) ) return;
        wrong = 0;
        for ( int i=1; i<200; i++ ) {
          const RtAudio::StreamTimestamps &now = times.stamps[i], &last = times.stamps[i-1];
          if ( !now.hasInputTime || !last.hasInputTime || std::fabs( (double) now.inputTime - (double) last.inputTime - period ) > period / 4 ) ++wrong;
        }
      }
      CHECK( wrong == 0 ); // no block is lost, repeated or silent
      std::cout << "  " << ( side ? "input " : "output " ) << size << ": " << wrong << " of 199 blocks do not follow the one before" << std::endl;
      audio.closeStream();
    }
  }

  // The last block of the callback is played by the output device before the
  // stream ends, however short the cycles of the input device are.
  unsigned int frames = 256;
  times.count = 200;
  if ( !CHECK( audio.openStream( &output, &input, RTAUDIO_FLOAT32, rate, &frames, &recordTimes, &times ) == RTAUDIO_NO_ERROR ) ) return;
  CHECK( setBufferSize( ids[0], 4096 ) );
  CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
  sleepMs( 500 );
  times.count = 0;
  times.result = 1;
  CHECK( waitFor( [&] { return times.count > 0; } ) );
  const auto start = std::chrono::steady_clock::now();
  CHECK( waitFor( [&] { return !audio.isStreamRunning(); } ) );
  const double seconds = std::chrono::duration<double>( std::chrono::steady_clock::now() - start ).count();
  std::cout << "  ends after " << seconds * 1000 << " ms" << std::endl;
  CHECK( seconds > 4096.0 / rate );
  audio.closeStream();
  for ( int i=0; i<2; i++ ) setBufferSize( ids[i], before[i] );
  CHECK( events.others == 0 );
}

int main( int argc, char *argv[] )
{
  const double seconds = argc > 1 ? atof( argv[1] ) : 5.0;
  const bool input = argc > 2 && atoi( argv[2] ) != 0;
  alarm( (unsigned int) seconds + 90 ); // a hang is a failure

  AudioObjectID output = getUInt32( kAudioObjectSystemObject, kAudioHardwarePropertyDefaultSystemOutputDevice );
  CFStringRef outputUid = output ? copyUid( output ) : NULL;
  if ( !outputUid || !Aggregate().id ) {
    std::cout << "No output device, or no aggregate device allowed: skipped." << std::endl;
    return 77;
  }
  const std::string uid = toString( outputUid );
  CFRelease( outputUid );

  testIdentity();
  testLatency( uid, false );
  testTimestamps( uid, "", 1 );
  testOverload( uid, false );
  if ( input ) {
    CFStringRef text = copyUid( getUInt32( kAudioObjectSystemObject, kAudioHardwarePropertyDefaultInputDevice ) );
    const std::string inputUid = toString( text );
    if ( text ) CFRelease( text );
    testLatency( inputUid, true );
    testTimestamps( uid, inputUid, 2 );
    testTimestamps( uid, inputUid, 3 );
    testOverload( inputUid, true );
    testBufferSizeOfTwo( uid, inputUid );
  }
  testBufferSize();
  testStops();
  testLoss();
  testLossWhileOpening();
  testRandomLoss( seconds );

  std::cout << ( failures ? "FAILED" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
