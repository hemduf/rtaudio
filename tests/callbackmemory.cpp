/******************************************/
/*
  callbackmemory.cpp

  Counts the memory that the audio threads allocate,
  from their first callback on, also after a restart
  and for a second stream. RtAudio is a part of this
  program, or it is loaded at run time, as a plug-in
  is, or both. Many systems allocate memory when a
  thread uses a variable of its own for the first time.

  usage: callbackmemory <library>
    library = callbackmemorylib, to load it at run time
*/
/******************************************/

#include "callbackmemory.h"
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <dlfcn.h>
#include <iostream>
#include <pthread.h>

// The threads that count now. A thread finds itself by its number.
static std::atomic<void *> threads[8];
static std::atomic<int> count( 0 );

static void *self() { return (void *) pthread_self(); }

static void allocated()
{
  for ( std::atomic<void *> &thread : threads ) if ( thread == self() ) count++;
}

static void watch( bool on )
{
  for ( std::atomic<void *> &thread : threads ) {
    void *expected = on ? NULL : self();
    if ( thread.compare_exchange_strong( expected, on ? self() : NULL ) ) return;
  }
  std::cout << "FAILED: too many threads" << std::endl;
  std::_Exit( EXIT_FAILURE );
}

static int counted() { return count; }

#if defined(__APPLE__)
// The system calls this for each allocation, and not only for those of this program.
extern "C" void ( *malloc_logger )( uint32_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uint32_t );
static void logger( uint32_t type, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uint32_t ) { if ( type & 2 ) allocated(); }
#elif defined(__GLIBC__)
// These take the place of those of the system, also for the loader of the libraries.
extern "C" {
void *__libc_malloc( size_t );
void *__libc_calloc( size_t, size_t );
void *__libc_realloc( void *, size_t );
void *__libc_memalign( size_t, size_t );
void *malloc( size_t size ) { allocated(); return __libc_malloc( size ); }
void *calloc( size_t number, size_t size ) { allocated(); return __libc_calloc( number, size ); }
void *realloc( void *memory, size_t size ) { allocated(); return __libc_realloc( memory, size ); }
void *memalign( size_t alignment, size_t size ) { allocated(); return __libc_memalign( alignment, size ); }
void *aligned_alloc( size_t alignment, size_t size ) { allocated(); return __libc_memalign( alignment, size ); }
}
#else
#define CANNOT_COUNT
#endif

int main( int argc, char *argv[] )
{
#if defined(CANNOT_COUNT)
  std::cout << "skipped: no way to count with this C library" << std::endl;
  return 77;
#endif
#if defined(__APPLE__)
  malloc_logger = logger;
#endif
  // The count must see an allocation, or the test proves nothing.
  watch( true );
  void *volatile memory = malloc( 8 );
  watch( false );
  free( memory );
  if ( count != 1 ) {
    std::cout << "FAILED: one allocation is counted as " << count << std::endl;
    return EXIT_FAILURE;
  }
  count = 0;

  callbackmemory_function *test = NULL;
  void *library = NULL;
  if ( argc > 1 ) {
    library = dlopen( argv[1], RTLD_NOW | RTLD_LOCAL );
    if ( library ) test = (callbackmemory_function *) dlsym( library, "callbackmemory_run" );
    if ( !test ) {
      std::cout << "FAILED: " << dlerror() << std::endl;
      return EXIT_FAILURE;
    }
  }
#if defined(CALLBACKMEMORY_INSIDE)
  else test = callbackmemory_run;
#else
  else return EXIT_FAILURE;
#endif
  int failures = test( watch, counted );
  // Nothing of the library may keep it in the memory, or a plug-in cannot be loaded again after a change.
  if ( library && ( dlclose( library ) != 0 || dlopen( argv[1], RTLD_NOW | RTLD_LOCAL | RTLD_NOLOAD ) ) ) {
    std::cout << "FAILED: the library is still loaded after it was closed" << std::endl;
    failures++;
  }
  std::cout << ( failures ? "FAILED" : "passed" ) << std::endl;
  return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
