/******************************************/
/*
  wasapiclock.cpp

  Tests when RtAudio starts a WASAPI output again
  after a gap, to have its time back: only while
  silence is surely being played, because each other
  moment would be a new gap. And tests how it finds
  the gaps that the callback must be told: silence in
  the output and lost input. No device is used: the
  test plays the part of the device. The classes are
  not in the interface of the library, so the source
  of the library is included here.
*/
/******************************************/

#define NOMINMAX
#include <windows.h>

// The time of the test, in seconds, or less than 0 for the real one.
static double testTime = -1;
static BOOL testCounter( LARGE_INTEGER *counter )
{
  const BOOL result = QueryPerformanceCounter( counter );
  if ( testTime < 0 ) return result;
  LARGE_INTEGER frequency;
  QueryPerformanceFrequency( &frequency );
  counter->QuadPart = (LONGLONG) ( testTime * frequency.QuadPart );
  return TRUE;
}
#define QueryPerformanceCounter testCounter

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
  bool hasClock = true;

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
    if ( !hasClock || !IsEqualGUID( id, __uuidof( IAudioClock ) ) ) return E_NOINTERFACE;
    *service = static_cast<IAudioClock *>( this );
    return S_OK;
  }

  STDMETHODIMP GetFrequency( UINT64 *frequency ) { *frequency = RATE; return S_OK; }
  STDMETHODIMP GetPosition( UINT64 *position, UINT64 *counter )
  {
    *position = played;
    *counter = testTime < 0 ? 1 : (UINT64) ( testTime * 1e7 );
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

// An output that takes a period of 10 ms each time, as measured with Windows
// Server 2025: if there is less, silence fills the rest, and the clock stands
// still only in a whole period of silence. The callback runs just after that,
// and this is where it is told.
struct Output {
  Device device;
  WasapiOutputClock clock;
  HANDLE event;
  int told, silences;   // silences after the first frame
  size_t delay;         // so many periods later, the clock counts what was taken
  std::vector<UINT64> counts;

  explicit Output( size_t periods = 0 ) : event( CreateEvent( NULL, FALSE, FALSE, NULL ) ), told( 0 ), silences( 0 ), delay( periods ), counts( 1, 0 )
  {
    testTime = 1;
    clock.open( &device, RATE, PERIOD );
    clock.begin( event, false );
    clock.start();
  }
  ~Output()
  {
    CloseHandle( event );
    testTime = -1;
  }

  // The device plays so many periods.
  void play( int periods )
  {
    for ( int i=0; i<periods; i++ ) {
      const UINT32 part = std::min( device.padding, (UINT32) PERIOD );
      silences += part < PERIOD;
      device.padding -= part;
      counts.push_back( counts.back() + part );
      testTime += (double) PERIOD / RATE;
    }
  }

  // So many seconds after the device has taken its period.
  void callback( UINT32 frames, double after = 0.001 )
  {
    UINT32 padding;
    testTime += after;
    const size_t last = counts.size() - 1;
    device.played = last < delay ? 0 : counts[last - delay];
    if ( last >= delay && delay > 0 ) device.played = std::min( counts[last - delay + 1], device.played + (UINT64) ( after * RATE ) );
    clock.check( padding );
    told += clock.underflow();
    if ( frames ) clock.release( frames, false );
    device.padding += frames;
    testTime -= after;
  }

  // The whole system stands still for so many periods: the sound has a gap, but
  // the buffer keeps its frames.
  void stall( int periods )
  {
    for ( int i=0; i<periods; i++ ) {
      counts.push_back( counts.back() );
      testTime += (double) PERIOD / RATE;
    }
    silences++;
  }

  // The device has nothing left and waits for the callback.
  void wait()
  {
    counts.push_back( counts.back() + PERIOD );
    testTime += (double) PERIOD / RATE;
    callback( 2 * PERIOD, 0.0085 );
    device.padding -= PERIOD;
  }

  // The sound goes on without a gap.
  void run( int periods )
  {
    for ( int i=0; i<periods; i++ ) { play( 1 ); callback( BUFFER - 96 - device.padding ); }
  }
};

static void testUnderflow( void )
{
  // The callback is late: by whole periods, with a buffer that is full with
  // parts of a period or without, and by so much that the silence is sure.
  for ( UINT32 rest : { 0, 96 } ) {
    for ( int late=1; late<12; late++ ) {
      Output output;
      output.callback( 2 * PERIOD + rest );
      for ( int i=0; i<4; i++ ) { output.play( 1 ); output.callback( PERIOD ); }
      CHECK( output.told == 0 && output.silences == 0 );
      output.play( late );
      const bool gap = output.silences > 0;
      CHECK( gap == ( late > 2 ) );
      output.callback( 2 * PERIOD - output.device.padding );
      output.run( 10 );
      CHECK( output.told == ( gap ? 1 : 0 ) );
      // The same once more.
      output.play( late );
      output.callback( 2 * PERIOD );
      output.run( 10 );
      CHECK( output.told == ( gap ? 2 : 0 ) );
    }
  }

  // Silence that goes on is one gap, also when the callback comes often.
  {
    Output output;
    output.callback( 2 * PERIOD );
    output.run( 5 );
    for ( int i=0; i<20; i++ ) { output.play( 1 ); output.callback( 0 ); }
    CHECK( output.told == 1 );
    output.callback( 2 * PERIOD );
    output.run( 10 );
    CHECK( output.told == 1 );
  }

  // Several slow callbacks, one after the other. The clock tells it only when
  // the next ones have passed. As measured with Windows Server 2025, it is
  // three periods behind.
  for ( int late : { 3, 4, 12 } ) {
    for ( int slow=1; slow<=4; slow++ ) {
      Output output( 3 );
      output.callback( 2 * PERIOD );
      output.run( 10 );
      for ( int i=0; i<20; i++ ) {
        const int before = output.told;
        for ( int k=0; k<slow; k++ ) {
          output.play( k == slow - 1 ? late : 3 );
          output.callback( 2 * PERIOD - output.device.padding, 0.005 );
        }
        output.run( 10 + i );
        // If a long gap follows some short ones, one of these can be missed.
        CHECK( output.told <= before + slow );
        CHECK( output.told >= before + slow - ( late == 12 && slow > 2 ) );
      }
    }
  }

  // Some systems wait for the next frames for nearly a period more, and then
  // nothing is missing.
  {
    Output output( 4 );
    output.callback( 2 * PERIOD );
    output.run( 10 );
    for ( int i=0; i<20; i++ ) {
      output.play( 2 );
      output.wait();
      output.run( 10 );
    }
    CHECK( output.told == 0 );
    output.play( 5 );
    output.callback( 2 * PERIOD );
    output.run( 10 );
    CHECK( output.told == 1 );
  }

  // As measured with Windows Server 2025: the buffer is empty each time that the
  // callback comes, so there could be silence at many places. One callback is
  // late, and the clock shows its gap of two periods in two steps.
  {
    struct { double time; UINT32 padding; int played; UINT32 frames; } const steps[] = {
      { 0.0202, 0, 0, 960 }, { 0.0203, 960, 0, 0 }, { 0.0297, 960, 0, 0 }, { 0.0397, 480, 0, 480 },
      { 0.0497, 480, 0, 480 }, { 0.0603, 0, 50, 960 }, { 0.0703, 480, 529, 480 } };
    Output output;
    UINT64 released = 2 * PERIOD;
    output.clock.release( 2 * PERIOD, false );
    const auto next = [&]( double time, UINT32 padding, UINT64 played, UINT32 frames ) {
      UINT32 value;
      testTime = time;
      output.device.padding = padding;
      output.device.played = played;
      output.clock.check( value );
      output.told += output.clock.underflow();
      if ( frames ) output.clock.release( frames, false );
      released += frames;
    };
    for ( int i=1; i<=100; i++ ) next( 1 + 0.01 * i, 0, released > 1391 ? released - 1391 : 0, PERIOD );
    CHECK( output.told == 0 );
    const UINT64 last = released;
    for ( const auto &step : steps ) next( 2 + step.time, step.padding, last + step.played, step.frames );
    for ( int i=1; i<=20; i++ ) next( 2.0703 + 0.01 * i, PERIOD, last + 529 + i * PERIOD, PERIOD );
    CHECK( output.told == 1 );
  }

  // The whole system stands still, and the buffer never looks empty. The clock
  // shows it, and it is told once, also if the callback is late after it.
  for ( UINT32 rest : { 0, 96 } ) {
    for ( int periods : { 1, 2, 3, 5, 12, 100 } ) {
      if ( periods == 1 && rest ) continue; // that is no sure sign then
      for ( int late : { 1, 3 } ) {
        Output output( 3 );
        output.callback( 2 * PERIOD + rest );
        output.run( 10 );
        for ( int i=1; i<=5; i++ ) {
          output.stall( periods );
          output.play( late );
          output.callback( 2 * PERIOD - output.device.padding );
          output.run( 20 );
          CHECK( output.told >= i && output.told <= ( late > 2 ? 2 * i : i ) );
        }
        // Not if the stream was stopped meanwhile.
        const int before = output.told;
        output.stall( periods );
        output.clock.start();
        output.run( 20 );
        CHECK( output.told == before );
      }
    }
  }

  // The first position after the system was late can be an old one. As measured
  // with Windows Server 2025, the next one is right less than 1 ms later.
  for ( double periods : { 0.6, 1., 1.9, 5. } ) {
    Output output( 3 );
    output.callback( 2 * PERIOD );
    output.run( 10 );
    for ( int i=0; i<20; i++ ) {
      UINT32 padding;
      output.play( 1 );
      testTime += 0.001;
      output.device.played = output.counts[output.counts.size() - 4] - (UINT64) ( periods * PERIOD );
      for ( int k=0; k<3; k++ ) output.clock.check( padding ); // the user can ask several times
      testTime += 0.0009 - 0.001;
      output.callback( PERIOD );
      output.run( 10 + i );
    }
    CHECK( output.told == 0 );
  }

  // The callback comes much more often than the periods, and one gap shows in
  // several steps of the clock.
  {
    Output output( 5 );
    output.callback( 2 * PERIOD );
    output.run( 10 );
    for ( int i=1; i<=20; i++ ) {
      output.stall( 4 );
      for ( int k=0; k<20; k++ ) {
        output.play( 1 );
        for ( int n=0; n<16; n++ ) output.callback( PERIOD / 16, 0.0005 + n * 0.0006 );
      }
      CHECK( output.told == i );
    }
  }

  // The clock of the device is not quite right, for an hour.
  for ( double speed : { 0.999, 1.001 } ) {
    Output output;
    output.callback( 2 * PERIOD );
    for ( int i=0; i<360000; i++ ) {
      output.run( 1 );
      testTime += 0.01 * ( speed - 1 );
    }
    CHECK( output.told == 0 );
    CHECK( output.silences == 0 );
  }

  // The stream was stopped, and starts again. The silence before it is not a
  // gap, and the next one is.
  for ( int pause : { 1, 2, 3, 30 } ) {
    Output output;
    output.callback( 2 * PERIOD );
    output.run( 5 );
    output.play( pause );
    output.clock.start();
    output.callback( 2 * PERIOD - output.device.padding );
    output.run( 10 );
    CHECK( output.told == 0 );
    output.play( 5 );
    output.callback( 2 * PERIOD );
    output.run( 10 );
    CHECK( output.told == 1 );
  }
}

// The device plays on for 18 ms after it has taken the last frames, also if its
// periods are shorter or it has no clock. Only after that the silence is sure.
static void testReserve( void )
{
  for ( unsigned int period : { 120u, 240u, PERIOD } ) {
    for ( bool hasClock : { false, true } ) {
      Device device;
      WasapiOutputClock clock;
      UINT32 padding;
      device.hasClock = hasClock;
      testTime = 1;
      clock.open( &device, RATE, period );
      clock.begin( NULL, false );
      clock.start();
      clock.check( padding );
      clock.release( 2 * period, false );
      device.played = 2 * period;
      testTime = 1 + (double) period / RATE + 0.018;
      clock.check( padding );
      CHECK( !clock.underflow() );
      CHECK( !clock.ranEmpty() );
      testTime = 1.06;
      clock.check( padding );
      CHECK( clock.underflow() );
      CHECK( clock.ranEmpty() );
      clock.check( padding );
      CHECK( !clock.underflow() );
    }
  }
  testTime = -1;
}

// The packets of an input, as Windows Server 2025 gives them.
static void testInput( void )
{
  const DWORD MARK = AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY, NO_TIME = AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR;
  WasapiInputGaps gaps;
  unsigned long long place = 0;
  UINT64 position = 5000;
  const auto packet = [&]( DWORD flags, unsigned int lost, unsigned int frames ) {
    position += lost;
    gaps.packet( flags, position, frames, place, 441 );
    position += frames;
    place += frames;
  };
  packet( MARK, 0, 441 ); // the first one after a start
  packet( 0, 0, 441 );
  CHECK( !gaps.before( place ) );

  // One loss: the rest before it has the mark as well.
  packet( 0, 0, 441 );
  packet( MARK, 0, 88 );
  CHECK( !gaps.before( place ) );
  const unsigned long long loss = place;
  packet( MARK, 794, 441 );
  CHECK( !gaps.before( loss ) );
  CHECK( gaps.before( loss + 1 ) );
  CHECK( !gaps.before( place ) );

  // The rest can come in two parts, and its position can be a little wrong.
  packet( MARK, 0, 7 );
  gaps.packet( 0, position - 7, 81, place, 441 );
  position += 81;
  place += 81;
  CHECK( !gaps.before( place ) );
  packet( MARK, 3447, 441 );
  CHECK( gaps.before( place ) );
  for ( int i=0; i<10; i++ ) packet( 0, 0, 441 );
  CHECK( !gaps.before( place ) );

  // Two gaps for two callbacks.
  const unsigned long long first = place;
  packet( MARK, 353, 441 );
  packet( MARK, 353, 441 );
  CHECK( gaps.before( first + 441 ) );
  CHECK( gaps.before( place ) );
  CHECK( !gaps.before( place ) );

  // The rest can be a whole period, or more.
  packet( MARK, 0, 441 );
  packet( MARK, 794, 441 );
  packet( 0, 0, 441 );
  packet( 0, 0, 441 );
  CHECK( gaps.before( place ) );
  packet( MARK, 0, 220 );
  packet( 0, 0, 441 );
  packet( MARK, 794, 441 );
  packet( 0, 0, 441 );
  packet( 0, 0, 441 );
  CHECK( gaps.before( place ) );
  CHECK( !gaps.before( place ) );

  // The whole system was late: as measured, each packet that has waited has the
  // mark then, and one loss is after some of them. Its mark can be missing.
  packet( MARK, 0, 441 );
  packet( MARK, 0, 441 );
  packet( MARK, 0, 88 );
  CHECK( !gaps.before( place ) );
  const unsigned long long late = place;
  packet( 0, 353, 441 );
  packet( 0, 0, 441 );
  packet( 0, 0, 441 );
  CHECK( !gaps.before( late ) );
  CHECK( gaps.before( late + 1 ) );
  CHECK( !gaps.before( place ) );
  packet( MARK, 0, 88 );
  packet( MARK, 1235, 441 );
  for ( int i=0; i<4; i++ ) packet( MARK, 0, 441 );
  packet( MARK, 0, 88 );
  CHECK( gaps.before( place ) );
  packet( MARK, 794, 441 );
  packet( MARK, 0, 441 );
  packet( 0, 0, 441 );
  packet( 0, 0, 441 );
  CHECK( gaps.before( place ) );
  CHECK( !gaps.before( place ) );

  // The same just after a start. The marks tell nothing then, but the loss does.
  {
    WasapiInputGaps started;
    started.packet( MARK, 0, 441, 0, 441 );
    started.packet( MARK, 441, 88, 441, 441 );
    CHECK( !started.before( 529 ) );
    started.packet( 0, 882, 441, 529, 441 );
    started.packet( 0, 1323, 441, 970, 441 );
    started.packet( 0, 1764, 441, 1411, 441 );
    CHECK( started.before( 1852 ) );
    CHECK( !started.before( 1852 ) );
  }

  // The system was late, and the positions say that nothing is missing.
  packet( MARK, 0, 441 );
  packet( 0, 0, 441 );
  for ( int i=0; i<3; i++ ) packet( MARK, 0, 441 );
  packet( MARK, 0, 88 );
  for ( int i=0; i<3; i++ ) packet( 0, 0, 441 );
  CHECK( !gaps.before( place ) );

  // The rest comes in two parts with the same position.
  packet( MARK, 0, 441 );
  gaps.packet( MARK, position, 57, place, 441 );
  gaps.packet( 0, position, 31, place + 57, 441 );
  position += 88 - 57; // only for the next line: 410 more than expected
  place += 88;
  packet( 0, 410, 441 );
  for ( int i=0; i<3; i++ ) packet( 0, 0, 441 );
  CHECK( gaps.before( place ) );
  CHECK( !gaps.before( place ) );

  // Without a position there is only the mark, and it counts once, also if it
  // never ends.
  packet( MARK | NO_TIME, 1000, 441 );
  CHECK( gaps.before( place ) );
  packet( 0, 0, 441 );
  packet( 0, 0, 441 );
  CHECK( !gaps.before( place ) );
  packet( MARK, 0, 88 );
  packet( NO_TIME, 353, 441 );
  packet( 0, 0, 441 );
  CHECK( gaps.before( place ) );
  for ( int i=0; i<3; i++ ) packet( 0, 0, 441 );
  CHECK( !gaps.before( place ) );
  packet( MARK | NO_TIME, 0, 441 );
  CHECK( gaps.before( place ) );
  for ( int i=0; i<1000; i++ ) packet( MARK | NO_TIME, 100, 441 );
  CHECK( !gaps.before( place ) );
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
  testUnderflow();
  testReserve();
  testInput();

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
