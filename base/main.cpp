// counts what a new thread allocates in its first, second and third call of callback()
#include <dlfcn.h>
#include <pthread.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
static std::atomic<int> count( 0 );
static std::atomic<unsigned long> watched( 0 );
#if defined(__APPLE__)
extern "C" void ( *malloc_logger )( uint32_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uint32_t );
static void logger( uint32_t type, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uint32_t ) { if ( ( type & 2 ) && watched.load() == (unsigned long) pthread_self() ) count++; }
#else
extern "C" { void *__libc_malloc( size_t ); void *__libc_calloc( size_t, size_t ); void *__libc_memalign( size_t, size_t ); void *__libc_realloc( void *, size_t );
static void hit() { if ( watched.load() == (unsigned long) pthread_self() ) count++; }
void *malloc( size_t n ) { hit(); return __libc_malloc( n ); }
void *calloc( size_t n, size_t m ) { hit(); return __libc_calloc( n, m ); }
void *realloc( void *p, size_t n ) { hit(); return __libc_realloc( p, n ); }
void *memalign( size_t a, size_t n ) { hit(); return __libc_memalign( a, n ); }
void *aligned_alloc( size_t a, size_t n ) { hit(); return __libc_memalign( a, n ); } }
#endif
static void ( *called )();
static int result[4];
static void *run( void * ) {
  void *volatile p;
  watched = (unsigned long) pthread_self();
  count = 0; p = malloc( 8 ); result[3] = count; free( p );
  for ( int i=0; i<3; i++ ) { count = 0; called(); result[i] = count; }
  watched = 0; return 0;
}
#ifdef INSIDE
extern "C" void callback();
#endif
int main( int argc, char **argv ) {
#if defined(__APPLE__)
  malloc_logger = logger;
#endif
#ifdef INSIDE
  called = callback;
#else
  void *lib = dlopen( argv[1], RTLD_NOW ); if ( !lib ) { puts( dlerror() ); return 1; } called = (void ( * )()) dlsym( lib, "callback" );
#endif
  for ( int k=0; k<2; k++ ) { pthread_t t; pthread_create( &t, 0, run, 0 ); pthread_join( t, 0 ); printf( "  thread %d: allocations in call 1, 2, 3: %d %d %d (a malloc() of the thread itself counts %d)\n", k, result[0], result[1], result[2], result[3] ); }
}
