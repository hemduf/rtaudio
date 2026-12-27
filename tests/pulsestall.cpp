/******************************************/
/*
  pulsestall.cpp

  Checks that a PulseAudio stream can be stopped
  and closed in a limited time when the server
  gives no answer, or has just ended. It halts the
  server, and ends it at last, so it needs one of
  its own: see pulselost.sh.

  usage: pulsestall <pid of the server> <output uid> <input uid>
*/
/******************************************/

#include "RtAudio.h"

#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

static std::atomic<int> failures( 0 );
#define CHECK( condition ) check( ( condition ), #condition, __LINE__ )

static bool check( bool ok, const char *text, int line )
{
  if ( !ok ) {
    ++failures;
    std::cout << "FAILED, line " << line << ": " << text << std::endl;
  }
  return ok;
}

typedef std::chrono::steady_clock Clock;
static double seconds( Clock::time_point since ) { return std::chrono::duration<double>( Clock::now() - since ).count(); }
static void sleepMs( int ms ) { std::this_thread::sleep_for( std::chrono::milliseconds( ms ) ); }

template <typename Condition> static bool waitFor( Condition condition, double limit = 10 )
{
  const Clock::time_point begin = Clock::now();
  while ( !condition() ) {
    if ( seconds( begin ) > limit ) return false;
    sleepMs( 1 );
  }
  return true;
}

enum Action { STOP, ABORT, CLOSE, STOP_INSIDE, ABORT_INSIDE };
static const char *const actions[] = { "stopStream()", "abortStream()", "closeStream()", "stopStream() in the callback", "abortStream() in the callback" };
static const char *const directions[] = { "", "output", "input", "duplex" };

struct Stream {
  Action action;
  int direction;          // 1: output, 2: input, 3: both
  bool longQueue;         // as long as the server likes, which is about two seconds
  RtAudio audio;
  std::atomic<int> callbacks, inside, result;
  std::atomic<bool> call, waits, halted; // the callback stops the stream when the server is halted
  std::atomic<bool> stopped;
  std::atomic<int> after; // callbacks after a stop
  double took;

  Stream( Action what, int which, bool queue )
    : action( what ), direction( which ), longQueue( queue ), audio( RtAudio::LINUX_PULSE, []( RtAudioErrorType, const std::string & ) {} ),
      callbacks( 0 ), inside( 0 ), result( -1 ), call( false ), waits( false ), halted( false ), stopped( false ), after( 0 ), took( 0 ) {}

  static int callback( void *output, void *, unsigned int frames, double, RtAudioStreamStatus, void *data )
  {
    Stream *stream = static_cast<Stream *>( data );
    stream->inside++;
    if ( stream->stopped ) stream->after++;
    if ( output ) memset( output, 0, frames * 2 * sizeof( float ) );
    if ( stream->call.exchange( false ) ) {
      stream->waits = true;
      while ( !stream->halted ) sleepMs( 1 );
      stream->result = stream->action == STOP_INSIDE ? stream->audio.stopStream() : stream->audio.abortStream();
    }
    stream->callbacks++;
    stream->inside--;
    return 0;
  }

  unsigned int find( const std::string &uid, bool input )
  {
    for ( unsigned int id : audio.getDeviceIds() ) {
      const RtAudio::DeviceInfo info = audio.getDeviceInfo( id );
      if ( info.uid == uid && ( input ? info.inputChannels : info.outputChannels ) > 0 ) return id;
    }
    return 0;
  }

  bool open( const char *outputUid, const char *inputUid )
  {
    RtAudio::StreamParameters output, input;
    output.deviceId = find( outputUid, false );
    input.deviceId = find( inputUid, true );
    output.nChannels = input.nChannels = 2;
    unsigned int frames = 512;
    RtAudio::StreamOptions options;
    if ( !longQueue ) options.numberOfBuffers = 4;
    return audio.openStream( direction & 1 ? &output : NULL, direction & 2 ? &input : NULL, RTAUDIO_FLOAT32, 48000, &frames, callback, this, &options ) == RTAUDIO_NO_ERROR;
  }

  bool runs( void )
  {
    const int before = callbacks;
    return waitFor( [&] { return callbacks > before + 5; } );
  }

  void act( void )
  {
    const Clock::time_point begin = Clock::now();
    if ( action == STOP ) result = audio.stopStream();
    else if ( action == ABORT ) result = audio.abortStream();
    else if ( action == CLOSE ) audio.closeStream();
    else {
      halted = true;
      CHECK( waitFor( [&] { return result != -1; } ) );
    }
    took = seconds( begin );
    if ( action != CLOSE ) CHECK( !audio.isStreamRunning() );
    if ( action < STOP_INSIDE ) CHECK( inside == 0 );
    stopped = true;
  }
};

int main( int argc, char *argv[] )
{
  if ( argc < 4 ) {
    std::cout << "usage: pulsestall <pid of the server> <output uid> <input uid>\n";
    return 2;
  }
  const pid_t server = (pid_t) atoi( argv[1] );
  if ( server <= 1 ) return 2;

  std::thread( [server] { // a hang is a failure
    std::this_thread::sleep_for( std::chrono::seconds( 60 ) );
    std::cout << "FAILED: hangs" << std::endl;
    kill( server, SIGCONT );
    std::_Exit( 1 );
  } ).detach();

  // In the second round the server does not come back.
  for ( int round=0; round<2; round++ ) {
    std::cout << ( round ? "the server ends" : "the server gives no answer" ) << std::endl;
    std::vector<std::unique_ptr<Stream>> streams;
    for ( int action=STOP; action<=ABORT_INSIDE; action++ )
      for ( int direction=1; direction<=3; direction++ )
        streams.push_back( std::unique_ptr<Stream>( new Stream( (Action) action, direction, false ) ) );
    streams.push_back( std::unique_ptr<Stream>( new Stream( STOP, 1, true ) ) );
    streams.push_back( std::unique_ptr<Stream>( new Stream( CLOSE, 1, true ) ) );
    for ( std::unique_ptr<Stream> &stream : streams ) {
      if ( !CHECK( stream->open( argv[2], argv[3] ) ) ) return 1;
      if ( !CHECK( stream->audio.startStream() == RTAUDIO_NO_ERROR ) ) return 1;
    }
    for ( std::unique_ptr<Stream> &stream : streams ) CHECK( stream->runs() );

    for ( std::unique_ptr<Stream> &stream : streams )
      if ( stream->action >= STOP_INSIDE ) {
        stream->call = true;
        CHECK( waitFor( [&] { return stream->waits.load(); } ) );
      }
    kill( server, round ? SIGKILL : SIGSTOP );
    if ( round == 0 ) sleepMs( 200 );
    std::vector<std::thread> threads;
    for ( std::unique_ptr<Stream> &stream : streams ) threads.push_back( std::thread( [&stream] { stream->act(); } ) );
    for ( std::thread &thread : threads ) thread.join();
    if ( round == 0 ) kill( server, SIGCONT );

    for ( std::unique_ptr<Stream> &stream : streams ) {
      std::cout << "  " << directions[stream->direction] << ( stream->longQueue ? " with a long queue" : "" ) << ", " << actions[stream->action] << ": " << stream->took << " s, result " << stream->result << std::endl;
      // Two seconds, and one and a half more for a slow computer. For
      // stopStream() also the queue, and twice the latency of the null sink.
      const bool plays = ( stream->action == STOP || stream->action == STOP_INSIDE ) && ( stream->direction & 1 );
      CHECK( stream->took < ( plays ? 9.5 : 3.5 ) );
      if ( round == 0 && stream->action != CLOSE && ( stream->direction & 1 ) ) CHECK( stream->result == RTAUDIO_SYSTEM_ERROR );
      CHECK( stream->after == 0 );
      if ( round || stream->action == CLOSE ) continue;
      // The server is back, and the stream can go on.
      stream->stopped = false;
      CHECK( stream->audio.startStream() == RTAUDIO_NO_ERROR );
      CHECK( stream->runs() );
      CHECK( stream->audio.stopStream() == RTAUDIO_NO_ERROR );
    }
  }
  std::cout << ( failures ? "FAILED" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
