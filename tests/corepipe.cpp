/******************************************/
/*
  corepipe.cpp

  Connects a CoreAudio device with a pipe, as aplay
  and arecord do with ALSA, and changes the clock of
  a virtual device. duplexclocks.sh uses this.

  usage: corepipe play|record|clock <device> [ppm]
    play = the device plays the standard input:
      two channels, integers of 32 bits, at the
      rate of the device
    record = the same from the input of the device
      to the standard output
    clock = the clock runs so much faster. Only the
      virtual device BlackHole can do that.
    device = its name (the "uid")

  Each time that this program itself makes a gap,
  because it is late, it adds a line to the file that
  is named by COREPIPE_GAPS: the time in seconds of
  std::chrono::steady_clock.
*/
/******************************************/

#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

static const UInt32 ROOM = 32768; // frames that wait between the device and the pipe
static float ring[2 * ROOM];
static std::atomic<UInt64> written( 0 ), taken( 0 );
static std::atomic<UInt32> gaps( 0 );
static double next = -1; // sample time of the next cycle

template<typename T>
static std::vector<T> get( AudioObjectID id, AudioObjectPropertySelector selector, AudioObjectPropertyScope scope = kAudioObjectPropertyScopeGlobal )
{
  AudioObjectPropertyAddress property = { selector, scope, 0 };
  UInt32 size = 0;
  std::vector<T> values;
  if ( AudioObjectGetPropertyDataSize( id, &property, 0, NULL, &size ) != noErr ) return values;
  values.resize( size / sizeof( T ) );
  if ( values.empty() || AudioObjectGetPropertyData( id, &property, 0, NULL, &size, values.data() ) != noErr ) return std::vector<T>();
  return values;
}

template<typename T>
static bool set( AudioObjectID id, AudioObjectPropertySelector selector, T value )
{
  AudioObjectPropertyAddress property = { selector, kAudioObjectPropertyScopeGlobal, 0 };
  return AudioObjectSetPropertyData( id, &property, 0, NULL, sizeof( value ), &value ) == noErr;
}

static AudioDeviceID find( const std::string &name )
{
  for ( AudioDeviceID id : get<AudioDeviceID>( kAudioObjectSystemObject, kAudioHardwarePropertyDevices ) ) {
    const std::vector<CFStringRef> uid = get<CFStringRef>( id, kAudioDevicePropertyDeviceUID );
    char text[256] = "";
    if ( uid.empty() ) continue;
    CFStringGetCString( uid[0], text, sizeof( text ), kCFStringEncodingUTF8 );
    CFRelease( uid[0] );
    if ( name == text ) return id;
  }
  return 0;
}

// The control of the device that has this class, or 0.
static AudioObjectID control( AudioDeviceID device, AudioClassID wanted )
{
  for ( AudioObjectID id : get<AudioObjectID>( device, kAudioObjectPropertyControlList ) ) {
    const std::vector<AudioClassID> kind = get<AudioClassID>( id, kAudioObjectPropertyClass );
    if ( !kind.empty() && kind[0] == wanted ) return id;
  }
  return 0;
}

// The device has a clock that can be adjusted, and a control for it that
// looks like one for the place between left and right: 0.5 +- 0.5 is 1 %.
static int changeClock( AudioDeviceID device, double ppm )
{
  const AudioObjectID clock = control( device, kAudioClockSourceControlClassID );
  if ( !clock || !set<UInt32>( clock, kAudioSelectorControlPropertyCurrentItem, 1 ) ) {
    fprintf( stderr, "corepipe: the clock cannot be adjusted\n" );
    return 1;
  }
  AudioObjectID speed = 0;
  for ( int i=0; i<50 && !( speed = control( device, kAudioStereoPanControlClassID ) ); i++ ) usleep( 100000 );
  if ( !speed || !set<Float32>( speed, kAudioStereoPanControlPropertyValue, (Float32) ( 0.5 + ppm * 1e-6 / 0.02 ) ) ) {
    fprintf( stderr, "corepipe: the speed cannot be set\n" );
    return 1;
  }
  return 0;
}

int main( int argc, char *argv[] )
{
  const std::string what = argc > 2 ? argv[1] : "";
  const AudioDeviceID device = argc > 2 ? find( argv[2] ) : 0;
  if ( device == 0 || ( what != "play" && what != "record" && what != "clock" ) ) {
    fprintf( stderr, "usage: corepipe play|record|clock <device> [ppm]\n" );
    return 1;
  }
  if ( what == "clock" ) return changeClock( device, argc > 3 ? atof( argv[3] ) : 0 );

  const bool plays = what == "play";
  AudioDeviceIOProcID proc = NULL;
  OSStatus result = AudioDeviceCreateIOProcIDWithBlock( &proc, device, NULL,
    ^( const AudioTimeStamp *, const AudioBufferList *input, const AudioTimeStamp *inputTime, AudioBufferList *output, const AudioTimeStamp *outputTime ) {
      const AudioBuffer &buffer = ( plays ? output : input )->mBuffers[0];
      const UInt32 channels = buffer.mNumberChannels, frames = buffer.mDataByteSize / ( channels * (UInt32) sizeof( float ) );
      float *data = (float *) buffer.mData;
      const double time = ( plays ? outputTime : inputTime )->mSampleTime;
      const bool fits = plays ? written - taken >= frames : written - taken + frames <= ROOM;
      if ( !fits || ( next >= 0 && std::fabs( time - next ) > 0.5 ) ) gaps++;
      next = time + frames;
      if ( !fits ) return; // silence, or the sound is lost
      const UInt64 from = plays ? taken : written;
      for ( UInt32 i=0; i<frames; i++ )
        for ( UInt32 c=0; c<2; c++ ) {
          float &place = ring[( ( from + i ) % ROOM ) * 2 + c];
          if ( plays ) data[i*channels+c] = place;
          else place = data[i*channels+c];
        }
      ( plays ? taken : written ) += frames;
    } );
  const char *name = getenv( "COREPIPE_GAPS" );
  FILE *file = name ? fopen( name, "a" ) : NULL;
  UInt32 told = 0;
  int block[2 * 256];
  // The device begins when enough waits.
  bool begun = false;
  for ( ;; ) {
    if ( result == noErr && !begun && ( !plays || written > ROOM / 2 ) ) {
      result = AudioDeviceStart( device, proc );
      begun = true;
    }
    if ( result != noErr ) {
      fprintf( stderr, "corepipe: error %d\n", (int) result );
      return 1;
    }
    if ( file && gaps != told ) {
      told = gaps;
      fprintf( file, "%f\n", std::chrono::duration<double>( std::chrono::steady_clock::now().time_since_epoch() ).count() );
      fflush( file );
    }
    if ( plays ? written - taken + 256 > ROOM : written - taken < 256 ) {
      usleep( 2000 );
      continue;
    }
    if ( plays ) {
      if ( fread( block, 8, 256, stdin ) != 256 ) break;
      for ( int i=0; i<512; i++ ) ring[( ( written * 2 ) + i ) % ( 2 * ROOM )] = (float) block[i] / 2147483648.0f;
      written += 256;
    }
    else {
      for ( int i=0; i<512; i++ ) block[i] = (int) ( ring[( ( taken * 2 ) + i ) % ( 2 * ROOM )] * 2147483648.0f );
      taken += 256;
      if ( fwrite( block, 8, 256, stdout ) != 256 || fflush( stdout ) != 0 ) break;
    }
  }
  AudioDeviceStop( device, proc );
  AudioDeviceDestroyIOProcID( device, proc );
  return 0;
}
