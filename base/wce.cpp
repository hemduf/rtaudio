#include "tests/callbackend.h"
int main( int, char **argv )
{
  std::thread( [] { std::this_thread::sleep_for( std::chrono::seconds( 100 ) ); std::cout << "FAILED: hangs" << std::endl; std::_Exit( 1 ); } ).detach();
  const RtAudio::Api api = RtAudio::getCompiledApiByName( argv[1] );
  const auto device = []( RtAudio &audio ) { return audio.getDefaultOutputDevice(); };
  int f = callbackend::test( api, device );
  f += callbackend::testInput( api, device, []( RtAudio &audio ) { return audio.getDefaultInputDevice(); } );
  f += callbackend::testStopElsewhere( api, device );
  if ( api == RtAudio::WINDOWS_DS ) f += callbackend::testHeld( api, device );
  std::cout << ( f ? "FAILED" : "passed" ) << std::endl;
  return f ? 1 : 0;
}
