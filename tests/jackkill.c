/******************************************/
/*
  jackkill.c

  Loaded in front of the JACK library by jacklost.sh: the server ends in the
  middle of jack_deactivate(). JACK_KILL_PID is its process, and
  JACK_KILL_LATE = 1 kills it after the call to the real function.
*/
/******************************************/

#define _GNU_SOURCE
#include <dlfcn.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

static void end_server( void )
{
  const char *pid = getenv( "JACK_KILL_PID" );
  if ( pid ) kill( (pid_t) atoi( pid ), SIGKILL );
  usleep( 200000 ); /* the notice of JACK comes in this time */
}

int jack_deactivate( void *client )
{
  int ( *original )( void * ) = (int ( * )( void * )) dlsym( RTLD_NEXT, "jack_deactivate" );
  const int late = getenv( "JACK_KILL_LATE" ) != NULL;
  int result;
  if ( !late ) end_server();
  result = original( client );
  if ( late ) end_server();
  return result;
}
