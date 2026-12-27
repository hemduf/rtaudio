/******************************************/
/*
  jackdevices.cpp

  Checks the list of the JACK devices while programs
  come and go, without a server: the functions below
  stand in front of those of the JACK library. A
  program can leave after RtAudio has read its name
  and before it asks for its ports.
*/
/******************************************/

#include "RtAudio.h"

#include <jack/jack.h>

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

static int failures = 0;

#define CHECK( ... ) check( ( __VA_ARGS__ ), #__VA_ARGS__, __LINE__ )

static void check( bool ok, const char *text, int line )
{
  if ( ok ) return;
  failures++;
  std::cout << "FAILED, line " << line << ": " << text << std::endl;
}

struct Program {
  std::string name;
  int inputs, outputs; // ports
  bool leaves;         // after its name was read
};

static std::vector<Program> programs;
static int opened = 0, closed = 0, late = 0; // late: calls with a client that is closed
static bool isOpen = false;
static int errorFunctions = 0; // how often the one of the process was set

static void use( void ) { if ( !isOpen ) late++; }

extern "C" {

jack_client_t *jack_client_open( const char *, jack_options_t, jack_status_t *, ... )
{
  opened++;
  isOpen = true;
  return reinterpret_cast<jack_client_t *>( &opened );
}

int jack_client_close( jack_client_t * )
{
  use();
  closed++;
  isOpen = false;
  return 0;
}

void jack_set_error_function( void ( * )( const char * ) ) { errorFunctions++; }

jack_nframes_t jack_get_sample_rate( jack_client_t * ) { use(); return 48000; }

const char **jack_get_ports( jack_client_t *, const char *pattern, const char *, unsigned long flags )
{
  use();
  std::vector<std::string> names;
  for ( const Program &program : programs ) {
    if ( pattern && ( program.leaves || std::string( pattern ).find( program.name ) == std::string::npos ) ) continue;
    for ( int i=0; i<program.inputs && !( flags & JackPortIsOutput ); i++ ) names.push_back( program.name + ":in_" + std::to_string( i ) );
    for ( int i=0; i<program.outputs && !( flags & JackPortIsInput ); i++ ) names.push_back( program.name + ":out_" + std::to_string( i ) );
  }
  if ( names.empty() ) return NULL;
  // One block, because the caller gives it back with one free().
  size_t bytes = ( names.size() + 1 ) * sizeof( char * );
  for ( const std::string &name : names ) bytes += name.size() + 1;
  const char **result = static_cast<const char **>( malloc( bytes ) );
  char *text = reinterpret_cast<char *>( result + names.size() + 1 );
  for ( size_t i=0; i<names.size(); i++ ) {
    result[i] = strcpy( text, names[i].c_str() );
    text += names[i].size() + 1;
  }
  result[names.size()] = NULL;
  return result;
}

} // extern "C"

static int errors = 0, warnings = 0;
static void onError( RtAudioErrorType type, const std::string & )
{
  if ( type == RTAUDIO_WARNING ) warnings++;
  else errors++;
}

int main( void )
{
  for ( size_t place=0; place<=3; place++ ) { // 3: all stay
    programs = { { "system", 2, 2, false }, { "player", 0, 2, false }, { "recorder", 1, 0, false } };
    if ( place < 3 ) programs[place].leaves = true;
    opened = closed = late = errors = warnings = 0;
    {
      RtAudio audio( RtAudio::UNIX_JACK, onError );
      for ( int round=0; round<3; round++ ) { // in the last one it is there again
        if ( round == 2 && place < 3 ) programs[place].leaves = false;
        const std::vector<unsigned int> ids = audio.getDeviceIds();
        CHECK( ids.size() == ( place < 3 && round < 2 ? 2u : 3u ) );
        for ( unsigned int id : ids ) {
          const RtAudio::DeviceInfo info = audio.getDeviceInfo( id );
          int found = 0;
          for ( const Program &program : programs ) {
            if ( program.leaves || program.name != info.name ) continue;
            found++;
            CHECK( (int) info.outputChannels == program.inputs );
            CHECK( (int) info.inputChannels == program.outputs );
          }
          CHECK( found == 1 );
        }
        CHECK( !isOpen );
        CHECK( opened == round + 1 );
        CHECK( closed == opened );
        CHECK( late == 0 );
      }
    }
    CHECK( errors == 0 );
    CHECK( warnings == ( place < 3 ? 2 : 0 ) );
  }

  // The function for the errors belongs to the whole process.
  errorFunctions = 0;
  {
    RtAudio audio( RtAudio::UNIX_JACK, onError );
#if defined(__RTAUDIO_DEBUG__) // the messages are wanted
    CHECK( errorFunctions == 0 );
    errorFunctions = 1;
#else
    CHECK( errorFunctions == 1 );
#endif
  }
  {
    RtAudio audio( RtAudio::UNIX_JACK, onError, RTAUDIO_NO_GLOBAL_CHANGES );
    CHECK( audio.getDeviceIds().size() == 3 );
    CHECK( errorFunctions == 1 );
  }
  std::cout << ( failures ? "jackdevices: FAILED" : "jackdevices: passed" ) << std::endl;
  return failures ? 1 : 0;
}
