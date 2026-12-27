/******************************************/
/*
  asiostops.cpp

  Tests stops and starts of an ASIO stream. No driver
  is used: the functions of this file take its place.
  It stops at once, also while the callback runs, and
  a stop by a thread of the library can take a while.
  So this shows what the library does, and not what a
  real driver does. The source of the library is
  included here.
*/
/******************************************/

#include "callbackend.h"
#include <process.h>

// The library begins its threads with this one. They can be held before they do
// anything.
namespace threads {
  static std::atomic<bool> held( false ), refused( false );
  static std::atomic<int> waiting( 0 );
  struct Start { unsigned ( __stdcall *function )( void * ); void *argument; };
  static unsigned __stdcall run( void *data )
  {
    const Start start = *static_cast<Start *>( data );
    delete static_cast<Start *>( data );
    waiting++;
    while ( held ) std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
    waiting--;
    return start.function( start.argument );
  }
  static uintptr_t begin( void *security, unsigned stack, unsigned ( __stdcall *function )( void * ), void *argument, unsigned flags, unsigned *id )
  {
    if ( refused ) return 0;
    return _beginthreadex( security, stack, run, new Start{ function, argument }, flags, id );
  }
}
#define _beginthreadex threads::begin
#include "../RtAudio.cpp"
#undef _beginthreadex

namespace driver {
  static ASIOCallbacks *callbacks = NULL;
  static std::vector<std::vector<char>> memory;
  static std::thread thread;
  static std::atomic<bool> exists( false ), runs( false );
  static std::atomic<int> starts( 0 ), stops( 0 );
  static std::thread::id application;       // not a thread of the library
  static std::atomic<int> othersTakeMs( 0 ); // a stop by another thread
  static std::atomic<int> inside( 0 );      // stops that have not returned
  static std::atomic<int> tooLate( 0 );     // stops of a driver that is gone, or was unloaded meanwhile
}

ASIOError ASIOInit( ASIODriverInfo * ) { return ASE_OK; }
ASIOError ASIOExit( void ) { if ( driver::inside ) driver::tooLate++; return ASE_OK; }
ASIOError ASIOStart( void ) { driver::starts++; driver::runs = true; return ASE_OK; }
ASIOError ASIOStop( void )
{
  if ( !driver::exists ) driver::tooLate++;
  driver::inside++;
  if ( std::this_thread::get_id() != driver::application ) callbackend::pause( driver::othersTakeMs * 1000 );
  driver::stops++;
  driver::runs = false;
  driver::inside--;
  return ASE_OK;
}
ASIOError ASIOGetChannels( long *inputs, long *outputs ) { *inputs = *outputs = 2; return ASE_OK; }
ASIOError ASIOGetLatencies( long *input, long *output ) { *input = *output = 256; return ASE_OK; }
ASIOError ASIOGetBufferSize( long *least, long *most, long *preferred, long *step ) { *least = *most = *preferred = 256; *step = 0; return ASE_OK; }
ASIOError ASIOCanSampleRate( ASIOSampleRate rate ) { return rate == 48000 ? ASE_OK : ASE_NoClock; }
ASIOError ASIOGetSampleRate( ASIOSampleRate *rate ) { *rate = 48000; return ASE_OK; }
ASIOError ASIOSetSampleRate( ASIOSampleRate ) { return ASE_OK; }
ASIOError ASIOGetChannelInfo( ASIOChannelInfo *info ) { info->type = ASIOSTInt32LSB; return ASE_OK; }
ASIOError ASIOOutputReady( void ) { return ASE_OK; }
ASIOError ASIOCreateBuffers( ASIOBufferInfo *infos, long channels, long frames, ASIOCallbacks *callbacks )
{
  driver::memory.assign( 2 * channels, std::vector<char>( frames * 4 ) );
  for ( long i=0; i<2 * channels; i++ ) infos[i / 2].buffers[i % 2] = &driver::memory[i][0];
  driver::callbacks = callbacks;
  driver::exists = true;
  driver::thread = std::thread( [] {
    for ( long index=0; driver::exists; index ^= 1 ) {
      if ( driver::runs ) driver::callbacks->bufferSwitch( index, ASIOTrue );
      callbackend::pause( 2000 );
    }
  } );
  return ASE_OK;
}
ASIOError ASIODisposeBuffers( void )
{
  driver::exists = false;
  if ( driver::thread.joinable() ) driver::thread.join();
  return ASE_OK;
}

AsioDriverList::AsioDriverList() : lpdrvlist( NULL ), numdrv( 1 ) {}
AsioDriverList::~AsioDriverList() {}
LONG AsioDriverList::asioGetNumDev( VOID ) { return 1; }
LONG AsioDriverList::asioGetDriverName( int, char *name, int size ) { strncpy( name, "test", size ); return 0; }
LONG AsioDriverList::asioGetDriverCLSID( int, CLSID * ) { return DRVERR; }
AsioDrivers::AsioDrivers() : connID( 0 ), curIndex( 0 ) {}
AsioDrivers::~AsioDrivers() {}
bool AsioDrivers::loadDriver( char * ) { return true; }
void AsioDrivers::removeCurrentDriver() {}

using callbackend::check;
using callbackend::Stream;

static unsigned int device( RtAudio &audio ) { return audio.getDefaultOutputDevice(); }

// The callback ends the stream, and the application stops it while the callback
// still runs or just after it. The thread that the library uses for this end is
// late, and must not stop the next run.
static void testLateStop( bool input, int result, bool after )
{
  std::cout << ( input ? "An input" : "An output" ) << ", the callback returns " << result
            << ( after ? " after the stop of the application" : " just before the stop of the application" ) << std::endl;
  Stream stream( RtAudio::WINDOWS_ASIO );
  if ( !check( input ? stream.open( 0, device( stream.audio ) ) : stream.open( device( stream.audio ) ), "open the stream" ) ) return;
  driver::othersTakeMs = 100;
  for ( int i=0; i<4; i++ ) {
    stream.held = stream.run + 1;
    stream.result = result;
    check( stream.start() && Stream::until( [&] { return stream.inside > 0; } ), "the stream runs" );
    std::thread release;
    if ( after ) release = std::thread( [&] { callbackend::pause( 20000 ); stream.held = 0; } );
    else {
      stream.held = 0;
      check( Stream::until( [&] { return !stream.audio.isStreamRunning(); } ), "the callback ends the stream" );
    }
    const callbackend::Clock::time_point begin = callbackend::Clock::now();
    stream.audio.stopStream();
    check( callbackend::since( begin ) < 0.9, "the stop does not wait for its limit" );
    if ( release.joinable() ) release.join();
    check( stream.audio.waitForCallbackEnd( 5000 ), "true after the stop" );
    stream.result = 0;
    const int stops = driver::stops;
    if ( !check( stream.start(), "start again" ) ) return;
    callbackend::pause( 150000 );
    if ( !check( driver::stops == stops, "nobody stops the new run" ) || !check( stream.calls( 3 ) && stream.audio.isStreamRunning(), "the new run goes on" ) ) return;
    stream.audio.stopStream();
    stream.audio.waitForCallbackEnd( 5000 );
  }
}

// The application closes the stream as soon as the callback has ended it. The
// thread that stops the driver has not begun yet, or is just doing it.
static void testClose( bool input, int result, bool begun, bool destroy )
{
  std::cout << ( input ? "An input" : "An output" ) << ", the callback returns " << result << ", and the stream is " << ( destroy ? "destroyed" : "closed" )
            << ( begun ? " while the driver stops" : " before the driver stops" ) << std::endl;
  driver::othersTakeMs = 100;
  driver::tooLate = 0;
  {
    std::unique_ptr<Stream> stream( new Stream( RtAudio::WINDOWS_ASIO ) );
    for ( int i=0; i<3 && stream; i++ ) {
      if ( !check( input ? stream->open( 0, device( stream->audio ) ) : stream->open( device( stream->audio ) ), "open the stream" ) ) return;
      stream->result = result;
      threads::held = !begun;
      check( stream->start() && Stream::until( [&] { return !stream->audio.isStreamRunning(); } ), "the callback ends the stream" );
      check( Stream::until( [&] { return begun ? driver::inside > 0 : threads::waiting > 0; } ), "a thread stops the driver" );
      std::thread release( [] { callbackend::pause( 50000 ); threads::held = false; } );
      if ( destroy ) stream.reset();
      else stream->audio.closeStream();
      check( threads::waiting == 0 && driver::inside == 0, "the close waits for the thread that stops the driver" );
      release.join();
    }
  }
  callbackend::pause( 150000 );
  check( driver::tooLate == 0, "nobody stops a driver that is gone" );
}

// The driver asks for a reset just after the callback has ended the stream. Then
// the stream is closed, and the object can be used again.
static void testReset( int result )
{
  std::cout << "The callback returns " << result << ", and the driver asks for a reset" << std::endl;
  driver::othersTakeMs = 0;
  driver::tooLate = 0;
  Stream stream( RtAudio::WINDOWS_ASIO );
  for ( int i=0; i<3; i++ ) {
    if ( !check( stream.open( device( stream.audio ) ), "open the stream" ) ) return;
    stream.result = result;
    threads::held = true;
    check( stream.start() && Stream::until( [&] { return threads::waiting == 1; } ), "the callback ends the stream" );
    driver::callbacks->asioMessage( kAsioResetRequest, 0, NULL, NULL );
    threads::held = false;
    check( Stream::until( [&] { return !stream.audio.isStreamOpen(); } ), "the stream is closed" );
    check( Stream::until( [] { return !streamOpen; } ), "the close ends" );
    check( stream.audio.waitForCallbackEnd( 500 ), "true after the reset" );
    stream.result = 0;
    if ( !check( stream.open( device( stream.audio ) ), "open the stream again" ) ) return;
    check( stream.start() && stream.calls( 3 ), "it runs" );
    stream.audio.stopStream();
    check( stream.audio.waitForCallbackEnd( 500 ), "true after a stop" );
    stream.audio.closeStream();
  }
  check( driver::tooLate == 0, "nobody stops a driver that is gone" );
}

// The system gives no thread that could stop the driver. The application still
// can do it, with a stop or with a close.
static void testNoThread( bool stops )
{
  std::cout << "The callback returns 2, and there is no thread to stop the driver; the application " << ( stops ? "stops" : "closes" ) << " the stream" << std::endl;
  driver::othersTakeMs = 0;
  driver::tooLate = 0;
  threads::refused = true;
  Stream stream( RtAudio::WINDOWS_ASIO );
  if ( !check( stream.open( device( stream.audio ) ), "open the stream" ) ) return;
  stream.result = 2;
  check( stream.start() && Stream::until( [&] { return !stream.audio.isStreamRunning(); } ), "the callback ends the stream" );
  check( stream.audio.waitForCallbackEnd( 500 ), "true after the end of the stream" );
  const int before = driver::stops;
  if ( stops ) {
    stream.audio.stopStream();
    check( driver::stops == before + 1, "the stop stops the driver" );
    stream.result = 0;
    check( stream.start() && stream.calls( 3 ), "the stream runs again" );
    stream.audio.stopStream();
  }
  else {
    stream.audio.closeStream();
    check( driver::stops == before + 1, "the close stops the driver" );
  }
  threads::refused = false;
  check( driver::tooLate == 0, "nobody stops a driver that is gone" );
}

int main()
{
  std::thread( [] { std::this_thread::sleep_for( std::chrono::seconds( 200 ) ); std::cout << "FAILED: hangs" << std::endl; std::_Exit( 1 ); } ).detach();
  driver::application = std::this_thread::get_id();
  for ( int i=0; i<8; i++ ) testLateStop( i & 4, i % 2 + 1, i & 2 );
  for ( int i=0; i<16; i++ ) testClose( i & 8, i % 2 + 1, i & 4, i & 2 );
  for ( int result=1; result<3; result++ ) testReset( result );
  testNoThread( true );
  testNoThread( false );
  driver::othersTakeMs = 0;
  int faults = callbackend::faults;
  const RtAudio::Api api = RtAudio::WINDOWS_ASIO;
  faults += callbackend::test( api, device );
  faults += callbackend::testInput( api, device, device );
  faults += callbackend::testStopElsewhere( api, device );
  faults += callbackend::testHeld( api, device );
  std::cout << driver::starts << " starts and " << driver::stops << " stops of the driver" << std::endl;
  std::cout << ( faults ? "FAILED" : "passed" ) << std::endl;
  return faults ? 1 : 0;
}
