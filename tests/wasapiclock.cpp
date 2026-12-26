/******************************************/
/*
  wasapiclock.cpp

  Tests when RtAudio starts a WASAPI output again
  after a gap, to have its time back: only while
  silence is surely being played, because each other
  moment would be a new gap. No device is used: the
  test plays the part of the device. The class is not
  in the interface of the library, so the source of
  the library is included here.
*/
/******************************************/

#include "../RtAudio.cpp"
#include <iostream>

static int failures = 0;

#define CHECK( condition ) check( ( condition ), #condition, __LINE__ )

static bool check( bool ok, const char *text, int line )
{
  if ( !ok ) {
    failures++;
    std::cout << "FAILED, line " << line << ": " << text << std::endl;
  }
  return ok;
}

static const unsigned int RATE = 48000, PERIOD = 480, BUFFER = 1056;

// An output with periods of 10 ms. The test says how many frames wait in its
// buffer, and how many it has played.
class Device : public IAudioClient, public IAudioClock
{
public:
  UINT32 padding = 0;
  UINT64 played = 0;
  int starts = 0;

  virtual ~Device() {}

  // Both live as long as the test.
  STDMETHODIMP_( ULONG ) AddRef() { return 1; }
  STDMETHODIMP_( ULONG ) Release() { return 1; }
  STDMETHODIMP QueryInterface( REFIID, void ** ) { return E_NOINTERFACE; }

  STDMETHODIMP Initialize( AUDCLNT_SHAREMODE, DWORD, REFERENCE_TIME, REFERENCE_TIME, const WAVEFORMATEX *, LPCGUID ) { return S_OK; }
  STDMETHODIMP GetBufferSize( UINT32 *frames ) { *frames = BUFFER; return S_OK; }
  STDMETHODIMP GetStreamLatency( REFERENCE_TIME *time ) { *time = 0; return S_OK; }
  STDMETHODIMP GetCurrentPadding( UINT32 *frames ) { *frames = padding; return S_OK; }
  STDMETHODIMP IsFormatSupported( AUDCLNT_SHAREMODE, const WAVEFORMATEX *, WAVEFORMATEX ** ) { return S_OK; }
  STDMETHODIMP GetMixFormat( WAVEFORMATEX ** ) { return E_NOTIMPL; }
  STDMETHODIMP GetDevicePeriod( REFERENCE_TIME *usual, REFERENCE_TIME *least )
  {
    if ( usual ) *usual = 100000;
    if ( least ) *least = 30000;
    return S_OK;
  }
  STDMETHODIMP Start() { starts++; return S_OK; }
  STDMETHODIMP Stop() { return S_OK; }
  STDMETHODIMP Reset() { padding = 0; played = 0; return S_OK; }
  STDMETHODIMP SetEventHandle( HANDLE ) { return S_OK; }
  STDMETHODIMP GetService( REFIID id, void **service )
  {
    if ( !IsEqualGUID( id, __uuidof( IAudioClock ) ) ) return E_NOINTERFACE;
    *service = static_cast<IAudioClock *>( this );
    return S_OK;
  }

  STDMETHODIMP GetFrequency( UINT64 *frequency ) { *frequency = RATE; return S_OK; }
  STDMETHODIMP GetPosition( UINT64 *position, UINT64 *counter )
  {
    *position = played;
    *counter = 1;
    return S_OK;
  }
  STDMETHODIMP GetCharacteristics( DWORD *characteristics ) { *characteristics = 0; return S_OK; }
};

static double now( void )
{
  LARGE_INTEGER counter, frequency;
  QueryPerformanceCounter( &counter );
  QueryPerformanceFrequency( &frequency );
  return (double) counter.QuadPart / frequency.QuadPart;
}

static bool hasTime( WasapiOutputClock &clock )
{
  double seconds;
  return clock.time( seconds ) != 0;
}

// Two periods are released, and the next frames come 5 ms after these have been
// played. There was a gap then, or nearly one, and the device does not say it.
// Returns false if this computer was too busy to be there at the right moment.
static bool lateCallback( Device &device, WasapiOutputClock &clock, HANDLE event )
{
  UINT32 padding;
  device.Reset();
  clock.open( &device, RATE, PERIOD );
  clock.begin( event, false );
  clock.check( padding );
  clock.release( 2 * PERIOD, false );
  const double start = now();
  device.padding = PERIOD;
  device.played = PERIOD;
  const bool before = hasTime( clock );
  while ( now() - start < 0.025 ) {}
  device.padding = 0;
  clock.check( padding );
  clock.release( 2 * PERIOD, false );
  if ( now() - start > 0.028 ) return false;
  CHECK( before );
  device.padding = 2 * PERIOD;
  device.played = 2 * PERIOD + 1;
  return true;
}

// One more period is played, and a new one is released. Returns true if the
// client must start again, which RtAudio asks between the two.
static bool cycle( Device &device, WasapiOutputClock &clock, bool silence, bool restIsSafe = true )
{
  UINT32 padding;
  device.padding = PERIOD;
  device.played += PERIOD;
  CHECK( clock.check( padding ) == S_OK );
  const bool lost = clock.lost( false, restIsSafe );
  clock.release( PERIOD, silence );
  device.padding = 2 * PERIOD;
  return lost;
}

// The client starts again. Returns false if this computer was too busy: a pause
// of more than 18 ms is a gap for the clock.
static bool startAgain( Device &device, WasapiOutputClock &clock, HANDLE event )
{
  UINT32 padding;
  const int starts = device.starts;
  CHECK( clock.restart( event, false ) == S_OK );
  CHECK( device.starts == starts + 1 );
  const double begin = now();
  clock.check( padding );
  clock.release( 2 * PERIOD, true );
  device.padding = PERIOD;
  device.played = PERIOD;
  const bool has = hasTime( clock ), helps = clock.silenceHelps();
  int lost = 0;
  // Silence without a gap is no reason to start once more.
  for ( int i=0; i<20; i++ ) lost += cycle( device, clock, true );
  if ( now() - begin > 0.01 ) return false;
  CHECK( has );
  CHECK( !helps );
  CHECK( lost == 0 );
  return true;
}

// The ring buffer between the callback and the device.
static void testBuffer( void )
{
  WasapiBuffer buffer;
  buffer.setBufferSize( 100, sizeof( float ) );
  float samples[60] = { 0 }, out[60];
  CHECK( buffer.silent( RTAUDIO_FLOAT32 ) );
  samples[7] = -0.f;
  // The second and later ones go over the end of the buffer.
  for ( int i=0; i<5; i++ ) {
    CHECK( buffer.pushBuffer( (char *) samples, 60, RTAUDIO_FLOAT32 ) );
    CHECK( buffer.silent( RTAUDIO_FLOAT32 ) );
    CHECK( buffer.pullBuffer( (char *) out, 60, RTAUDIO_FLOAT32 ) );
  }
  for ( int place=0; place<60; place++ ) {
    samples[place] = 1e-9f;
    CHECK( buffer.pushBuffer( (char *) samples, 60, RTAUDIO_FLOAT32 ) );
    CHECK( !buffer.silent( RTAUDIO_FLOAT32 ) );
    CHECK( buffer.pullBuffer( (char *) out, 60, RTAUDIO_FLOAT32 ) );
    CHECK( buffer.silent( RTAUDIO_FLOAT32 ) ); // the old samples do not count
    samples[place] = 0;
  }
}

int main( void )
{
  Device device;
  WasapiOutputClock clock;
  HANDLE event = CreateEvent( NULL, FALSE, FALSE, NULL );

  testBuffer();

  bool there = false;
  for ( int i=0; i<100 && !there; i++ ) there = lateCallback( device, clock, event );
  if ( !CHECK( there ) ) return 1;

  // The sound goes on. To start again would be a gap.
  for ( int i=0; i<20; i++ ) {
    CHECK( !cycle( device, clock, false ) );
    CHECK( !hasTime( clock ) );
    CHECK( clock.silenceHelps() );
  }

  // Silence that is too short, and sound again.
  for ( int i=0; i<3; i++ ) CHECK( !cycle( device, clock, true ) );
  for ( int i=0; i<3; i++ ) cycle( device, clock, false );
  CHECK( !cycle( device, clock, false ) );

  // Only silence is played, but sound waits that a new start could leave out.
  for ( int i=0; i<20; i++ ) CHECK( !cycle( device, clock, true, false ) );
  CHECK( !cycle( device, clock, false, false ) );

  // Silence that goes on: not before the device has taken two periods of it and
  // has nothing else in its buffer, and at once then.
  int periods = 0;
  while ( periods < 10 && !cycle( device, clock, true ) ) periods++;
  std::cout << "starts again after " << periods << " periods of silence" << std::endl;
  CHECK( periods == 3 );

  // The time is there again.
  there = false;
  for ( int i=0; i<100 && !there; i++ ) there = startAgain( device, clock, event );
  CHECK( there );

  CloseHandle( event );
  std::cout << ( failures ? "failed" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
