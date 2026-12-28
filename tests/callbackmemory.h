// The two parts of the test callbackmemory: the program that counts, and
// callbackmemorylib with RtAudio in it.

#ifndef CALLBACKMEMORY_H
#define CALLBACKMEMORY_H

typedef void callbackmemory_watch( bool on ); // for the calling thread
typedef int callbackmemory_counted();         // the allocations of all these threads until now
typedef int callbackmemory_function( callbackmemory_watch *watch, callbackmemory_counted *counted );

extern "C" __attribute__(( visibility( "default" ) )) callbackmemory_function callbackmemory_run;

#endif
