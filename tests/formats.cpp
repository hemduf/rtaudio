/******************************************/
/*
  formats.cpp

  Tests that each sample format gives the right
  sound: another stream hears it as 32-bit floats,
  and the other way round. Each channel has a level
  of its own, so a wrong place is found as well.

  usage: formats <api> [output uid] [input uid]
    api = the name of an API, as from audioprobe
    output uid, input uid = the devices, "" is the
      default one. The input must hear what the
      output plays, as a virtual cable or the monitor
      of a sink. NEVER give a microphone.
*/
/******************************************/

#include "RtAudio.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>

static const double LEVELS[2] = { 0.03125, -0.0625 }; // also whole numbers with 8 bits

struct Format { RtAudioFormat format; const char *name; };
static const Format formats[] = { { RTAUDIO_SINT8, "SINT8" }, { RTAUDIO_SINT16, "SINT16" }, { RTAUDIO_SINT24, "SINT24" }, { RTAUDIO_SINT32, "SINT32" },
                                  { RTAUDIO_FLOAT32, "FLOAT32" }, { RTAUDIO_FLOAT64, "FLOAT64" } };

struct Side {
  RtAudioFormat format;
  bool interleaved;
  std::atomic<long> right, wrong; // frames
  std::atomic<double> least[2], most[2];
  std::chrono::steady_clock::time_point last; // the last callback
  std::atomic<double> longest;    // the longest time between two callbacks, in buffers
  void cycle( unsigned int frames )
  {
    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    longest = std::max( longest.load(), std::chrono::duration<double>( now - last ).count() * 48000 / frames );
    last = now;
  }
  Side( RtAudioFormat f, bool i ) : format( f ), interleaved( i ), right( 0 ), wrong( 0 ), last( std::chrono::steady_clock::now() ), longest( 0 )
  {
    for ( int c=0; c<2; c++ ) { least[c] = 1e9; most[c] = -1e9; }
  }
};

template<typename T> static void put( void *buffer, unsigned int place, double value ) { static_cast<T *>( buffer )[place] = (T) value; }
template<typename T> static double get( const void *buffer, unsigned int place ) { return static_cast<const T *>( buffer )[place]; }

static void write( void *buffer, unsigned int place, RtAudioFormat format, double value )
{
  if ( format == RTAUDIO_SINT8 ) put<signed char>( buffer, place, value * 128 );
  else if ( format == RTAUDIO_SINT16 ) put<short>( buffer, place, value * 32768 );
  else if ( format == RTAUDIO_SINT24 ) put<int>( buffer, place, value * 8388608 ); // the lower 3 bytes of 4
  else if ( format == RTAUDIO_SINT32 ) put<int>( buffer, place, value * 2147483648.0 );
  else if ( format == RTAUDIO_FLOAT32 ) put<float>( buffer, place, value );
  else put<double>( buffer, place, value );
}

static double read( const void *buffer, unsigned int place, RtAudioFormat format )
{
  if ( format == RTAUDIO_SINT8 ) return get<signed char>( buffer, place ) / 128;
  if ( format == RTAUDIO_SINT16 ) return get<short>( buffer, place ) / 32768;
  if ( format == RTAUDIO_SINT24 ) {
    const int value = static_cast<const int *>( buffer )[place] & 0xffffff; // the highest byte means nothing
    return ( value >= 0x800000 ? value - 0x1000000 : value ) / 8388608.0;
  }
  if ( format == RTAUDIO_SINT32 ) return get<int>( buffer, place ) / 2147483648.0;
  if ( format == RTAUDIO_FLOAT32 ) return get<float>( buffer, place );
  return get<double>( buffer, place );
}

static unsigned int place( const Side *side, unsigned int frames, unsigned int frame, unsigned int channel )
{
  return side->interleaved ? 2 * frame + channel : frame + channel * frames;
}

static int play( void *output, void *, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Side *side = static_cast<Side *>( data );
  side->cycle( frames );
  for ( unsigned int i=0; i<frames; i++ )
    for ( unsigned int c=0; c<2; c++ ) write( output, place( side, frames, i, c ), side->format, LEVELS[c] );
  return 0;
}

static int hear( void *, void *input, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  Side *side = static_cast<Side *>( data );
  side->cycle( frames );
  for ( unsigned int i=0; i<frames; i++ ) {
    double values[2];
    bool right = true;
    for ( unsigned int c=0; c<2; c++ ) {
      values[c] = read( input, place( side, frames, i, c ), side->format );
      // One step of 8 bits is 0.0078.
      if ( std::fabs( values[c] - LEVELS[c] ) > 0.009 ) right = false;
    }
    if ( right ) side->right++;
    else side->wrong++;
    for ( int c=0; c<2; c++ ) {
      if ( values[c] < side->least[c] ) side->least[c] = values[c];
      if ( values[c] > side->most[c] ) side->most[c] = values[c];
    }
  }
  return 0;
}

static unsigned int find( RtAudio &audio, const std::string &uid, bool input )
{
  if ( uid.empty() ) return input ? audio.getDefaultInputDevice() : audio.getDefaultOutputDevice();
  for ( unsigned int id : audio.getDeviceIds() ) {
    const RtAudio::DeviceInfo info = audio.getDeviceInfo( id );
    if ( info.uid == uid && ( input ? info.inputChannels : info.outputChannels ) > 0 ) return id;
  }
  return 0;
}

static bool open( RtAudio &audio, Side &side, const std::string &uid, bool input )
{
  RtAudio::StreamParameters parameters;
  parameters.deviceId = find( audio, uid, input );
  parameters.nChannels = 2;
  if ( parameters.deviceId == 0 ) return false;
  RtAudio::StreamOptions options;
  options.streamName = "streamtimes"; // the name that streamtimes.sh gives for JACK
  if ( !side.interleaved ) options.flags = RTAUDIO_NONINTERLEAVED;
  unsigned int frames = 256;
  return audio.openStream( input ? nullptr : &parameters, input ? &parameters : nullptr, side.format, 48000, &frames,
                           input ? hear : play, &side, &options ) == RTAUDIO_NO_ERROR && audio.startStream() == RTAUDIO_NO_ERROR;
}

static void wait( double seconds ) { std::this_thread::sleep_for( std::chrono::duration<double>( seconds ) ); }

int main( int argc, char *argv[] )
{
  if ( argc < 2 ) {
    std::cout << "usage: formats <api> [output uid] [input uid]" << std::endl;
    return 1;
  }
  const RtAudio::Api api = RtAudio::getCompiledApiByName( argv[1] );
  const std::string outputUid = argc > 2 ? argv[2] : "", inputUid = argc > 3 ? argv[3] : "";
  int failures = 0;
  for ( const Format &format : formats ) {
    for ( int way=0; way<4; way++ ) {
      const bool interleaved = way % 2 == 0, input = way >= 2;
      Side player( input ? RTAUDIO_FLOAT32 : format.format, input || interleaved ), recorder( input ? format.format : RTAUDIO_FLOAT32, !input || interleaved );
      RtAudio out( api ), in( api );
      std::cout << format.name << ( interleaved ? "" : ", not interleaved" ) << ( input ? ", input: " : ", output: " );
      if ( !open( out, player, outputUid, false ) || !open( in, recorder, inputUid, true ) ) {
        std::cout << "FAILED to open" << std::endl;
        failures++;
        continue;
      }
      // Until the sound arrives, and then a while.
      for ( int i=0; i<60 && recorder.right < 256; i++ ) wait( 0.05 );
      wait( 0.1 );
      recorder.right = recorder.wrong = 0;
      player.longest = recorder.longest = 0;
      for ( int c=0; c<2; c++ ) { recorder.least[c] = 1e9; recorder.most[c] = -1e9; }
      wait( 0.2 );
      const long right = recorder.right, wrong = recorder.wrong;
      // A busy computer can miss a cycle. Then a callback comes late.
      const double longest = std::max( player.longest.load(), recorder.longest.load() );
      const bool ok = right > 2000 && ( wrong == 0 || ( longest > 1.7 && wrong * 20 < right ) );
      std::cout << right << " frames right, " << wrong << " wrong, at most " << longest << " buffers from one callback to the next; " << recorder.least[0] << " to " << recorder.most[0] << " and "
                << recorder.least[1] << " to " << recorder.most[1] << ( ok ? "" : "  FAILED" ) << std::endl;
      if ( !ok ) failures++;
    }
  }
  std::cout << ( failures ? "failed" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
