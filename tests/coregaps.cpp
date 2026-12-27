/******************************************/
/*
  coregaps.cpp

  Tests that a CoreAudio stream tells each gap,
  and tells none where there is none. No device
  is used: the functions of the system that
  RtAudio calls are in this file. They have two
  devices with clocks of their own, whose time
  goes on only when the test wants it, so that
  the result is the same each time.
  The source of the library is included here,
  because its calls must find these functions
  and not those of the system.

  usage: coregaps <rounds> <all>
    rounds = number of random streams (default = 200)
    all = anything, to print the numbers of each stream
*/
/******************************************/

#include "../RtAudio.cpp"
#include <cstdlib>
#include <iostream>
#include <map>
#include <random>
#include <thread>

static const double RATE = 48000;
static const UInt32 CHANNELS = 2;
static int failures = 0;

#define CHECK( condition ) check( ( condition ), #condition, __LINE__ )

static bool check( bool ok, const char *text, int line )
{
  if ( !ok && ++failures < 40 ) std::cout << "FAILED, line " << line << ": " << text << std::endl;
  return ok;
}

// A device. All times are in seconds since the test began.
struct Device {
  AudioDeviceID id;
  const char *name;
  bool output, input;
  UInt32 streams;           // of each direction; the channels are divided among them
  UInt32 size;              // frames of a cycle
  double speed;             // of the clock
  double jitter;            // seconds that a cycle can be late
  AudioDeviceIOBlock block;
  AudioObjectPropertyListenerBlock overload;
  bool noticed;             // the notice of the last gap has come
  bool runs;
  bool busy;                // its callback has not returned yet
  bool empty;               // the buffers of its input have no frames
  double next;              // when the next cycle is due
  double wakes;             // when its thread runs, some time later
  double frame;             // the sample time of the next cycle
  double played;            // the one after the last output, or less than 0
  bool on[2];               // the streams of the output and of the input run for the callback

  Device( AudioDeviceID number, const char *text, bool out, bool in )
    : id( number ), name( text ), output( out ), input( in ), streams( 1 ), size( 256 ), speed( 1 ), jitter( 0 ),
      block( 0 ), overload( 0 ), noticed( true ), runs( false ), busy( false ), empty( false ), next( 0 ), wakes( 0 ), frame( 0 ), played( -1 ) { on[0] = on[1] = true; }
  UInt32 streamChannels() const { return CHANNELS / streams; }
};

static Device devices[] = { Device( 101, "speaker", true, false ), Device( 102, "microphone", false, true ), Device( 103, "interface", true, true ) };
static double now = 0;
enum Notice { BEFORE, AFTER, NEVER }; // when the notice of a gap comes, against the next cycle
static Notice notice = BEFORE;
static std::mt19937 noise( 2065 );
static std::function<void()> whileStarting; // runs when the second device starts

static Device *find( AudioObjectID id )
{
  for ( Device &device : devices ) if ( device.id == id ) return &device;
  return NULL;
}

static double wakeTime( const Device &device )
{
  return device.next + device.jitter * ( noise() % 1000 ) / 1000.;
}

/*************** The functions of the system ***************/

static UInt32 streamCount( const Device &device, AudioObjectPropertyScope scope )
{
  return ( scope == kAudioDevicePropertyScopeOutput ? device.output : device.input ) ? device.streams : 0;
}

extern "C" {

OSStatus AudioObjectGetPropertyDataSize( AudioObjectID id, const AudioObjectPropertyAddress *property, UInt32, const void *, UInt32 *size )
{
  const Device *device = find( id );
  switch ( property->mSelector ) {
  case kAudioHardwarePropertyDevices: *size = sizeof( AudioDeviceID ) * 3; return noErr;
  case kAudioDevicePropertyStreamConfiguration: *size = (UInt32) ( sizeof( AudioBufferList ) + 4 * sizeof( AudioBuffer ) ); return noErr;
  case kAudioDevicePropertyAvailableNominalSampleRates: *size = sizeof( AudioValueRange ); return noErr;
  case kAudioDevicePropertyStreams: *size = device ? streamCount( *device, property->mScope ) * sizeof( AudioStreamID ) : 0; return noErr;
  }
  return kAudioHardwareUnknownPropertyError;
}

OSStatus AudioObjectGetPropertyData( AudioObjectID id, const AudioObjectPropertyAddress *property, UInt32, const void *, UInt32 *size, void *data )
{
  const Device *device = find( id );
  UInt32 *number = (UInt32 *) data;
  switch ( property->mSelector ) {
  case kAudioHardwarePropertyDevices:
    for ( int i=0; i<3; i++ ) number[i] = devices[i].id;
    return noErr;
  case kAudioHardwarePropertyDefaultOutputDevice: *number = devices[0].id; return noErr;
  case kAudioHardwarePropertyDefaultInputDevice: *number = devices[1].id; return noErr;
  case kAudioDevicePropertySafetyOffset:
  case kAudioDevicePropertyLatency: *number = 0; return noErr; // also of a stream
  }
  if ( !device ) return kAudioHardwareBadObjectError;
  switch ( property->mSelector ) {
  case kAudioObjectPropertyManufacturer:
  case kAudioObjectPropertyName:
  case kAudioDevicePropertyDeviceUID:
    *(CFStringRef *) data = CFStringCreateWithCString( NULL, device->name, kCFStringEncodingUTF8 );
    return noErr;
  case kAudioDevicePropertyStreamConfiguration: {
    AudioBufferList *list = (AudioBufferList *) data;
    memset( data, 0, *size );
    list->mNumberBuffers = streamCount( *device, property->mScope );
    for ( UInt32 i=0; i<list->mNumberBuffers; i++ ) list->mBuffers[i].mNumberChannels = device->streamChannels();
    return noErr;
  }
  case kAudioDevicePropertyStreams:
    for ( UInt32 i=0; i<*size/sizeof( AudioStreamID ); i++ ) number[i] = 1000 + i;
    return noErr;
  case kAudioDevicePropertyAvailableNominalSampleRates:
    ( (AudioValueRange *) data )->mMinimum = ( (AudioValueRange *) data )->mMaximum = RATE;
    return noErr;
  case kAudioDevicePropertyNominalSampleRate: *(Float64 *) data = RATE; return noErr;
  case kAudioDevicePropertyBufferFrameSizeRange:
    ( (AudioValueRange *) data )->mMinimum = 15;
    ( (AudioValueRange *) data )->mMaximum = 4096;
    return noErr;
  case kAudioDevicePropertyBufferFrameSize: *number = device->size; return noErr;
  case kAudioDevicePropertyDeviceIsAlive: *number = 1; return noErr;
  case kAudioStreamPropertyVirtualFormat:
  case kAudioStreamPropertyPhysicalFormat: {
    AudioStreamBasicDescription *format = (AudioStreamBasicDescription *) data;
    memset( format, 0, sizeof( *format ) );
    format->mSampleRate = RATE;
    format->mFormatID = kAudioFormatLinearPCM;
    format->mBitsPerChannel = 32;
    return noErr;
  }
  }
  return kAudioHardwareUnknownPropertyError;
}

OSStatus AudioObjectSetPropertyData( AudioObjectID id, const AudioObjectPropertyAddress *property, UInt32, const void *, UInt32 size, const void *data )
{
  Device *device = find( id );
  if ( device && property->mSelector == kAudioDevicePropertyBufferFrameSize ) device->size = *(const UInt32 *) data;
  if ( device && property->mSelector == kAudioDevicePropertyIOProcStreamUsage ) {
    const AudioHardwareIOProcStreamUsage *usage = (const AudioHardwareIOProcStreamUsage *) data;
    const UInt32 streams = streamCount( *device, property->mScope );
    CHECK( usage->mIOProc == (void *) device && device->block );
    CHECK( usage->mNumberStreams == streams && size == offsetof( AudioHardwareIOProcStreamUsage, mStreamIsOn ) + streams * sizeof( UInt32 ) );
    bool any = false;
    for ( UInt32 i=0; i<streams; i++ ) any = any || usage->mStreamIsOn[i];
    device->on[property->mScope == kAudioDevicePropertyScopeInput] = any;
  }
  return noErr;
}

Boolean AudioObjectHasProperty( AudioObjectID, const AudioObjectPropertyAddress * ) { return true; }

OSStatus AudioObjectAddPropertyListenerBlock( AudioObjectID id, const AudioObjectPropertyAddress *property, dispatch_queue_t, AudioObjectPropertyListenerBlock listener )
{
  if ( property->mSelector == kAudioDeviceProcessorOverload ) find( id )->overload = Block_copy( listener );
  return noErr;
}

OSStatus AudioObjectRemovePropertyListenerBlock( AudioObjectID id, const AudioObjectPropertyAddress *property, dispatch_queue_t, AudioObjectPropertyListenerBlock )
{
  Device *device = find( id );
  if ( property->mSelector == kAudioDeviceProcessorOverload && device->overload ) {
    Block_release( device->overload );
    device->overload = 0;
  }
  return noErr;
}

OSStatus AudioDeviceCreateIOProcIDWithBlock( AudioDeviceIOProcID *proc, AudioDeviceID id, dispatch_queue_t, AudioDeviceIOBlock block )
{
  find( id )->block = Block_copy( block );
  find( id )->on[0] = find( id )->on[1] = true; // as the system does it
  *proc = (AudioDeviceIOProcID) find( id );
  return noErr;
}

OSStatus AudioDeviceDestroyIOProcID( AudioDeviceID id, AudioDeviceIOProcID )
{
  Block_release( find( id )->block );
  find( id )->block = 0;
  return noErr;
}

OSStatus AudioDeviceStart( AudioDeviceID id, AudioDeviceIOProcID )
{
  find( id )->runs = true;
  if ( id == devices[1].id && whileStarting ) whileStarting();
  return noErr;
}

OSStatus AudioDeviceStop( AudioDeviceID id, AudioDeviceIOProcID )
{
  find( id )->runs = false;
  return noErr;
}

} // extern "C"

/*************** The time, and the user of the stream ***************/

// What the callback gets and does. The frames of the input are numbered, and
// silence is 0, so that each gap can be seen.
struct User {
  enum Kind { MISSING, LOST, DAMAGED };
  struct Event { long callback; int what; };

  double load;          // seconds that each callback takes
  long every;           // one of so many takes longer,
  double slow;          // so much
  long callbacks;
  bool begun, quiet;
  double last;          // the last number
  std::vector<Event> gaps, reports;
  std::vector<float> seen;

  User() : load( 0 ), every( 0 ), slow( 0 ) { clear(); }
  void clear() { callbacks = 0; begun = quiet = false; last = 0; gaps.clear(); reports.clear(); }
  void gap( int kind )
  {
    if ( gaps.empty() || gaps.back().callback != callbacks || gaps.back().what != kind ) gaps.push_back( Event{ callbacks, kind } );
  }
  long count( int kind ) const
  {
    long n = 0;
    for ( const Event &event : gaps ) n += event.what == kind;
    return n;
  }
};

static void advance( double until );

static int callback( void *output, void *input, unsigned int frames, double, RtAudioStreamStatus status, void *data )
{
  User &user = *(User *) data;
  if ( !input ) { // an output alone
    static const std::vector<float> silence( 4096 * CHANNELS );
    input = (void *) silence.data();
  }
  const float *in = (const float *) input;
  if ( status ) user.reports.push_back( User::Event{ user.callbacks, (int) status } );
  user.seen.assign( in, in + frames * CHANNELS );
  for ( UInt32 i=0; i<frames; i++ ) {
    const float value = in[i*CHANNELS];
    for ( UInt32 c=1; c<CHANNELS; c++ ) if ( in[i*CHANNELS+c] != value ) user.gap( User::DAMAGED );
    if ( value == 0 ) {
      if ( user.begun && !user.quiet ) user.gap( User::MISSING );
      user.quiet = true;
      continue;
    }
    if ( user.begun && value != user.last + 1 ) user.gap( value > user.last ? User::LOST : User::DAMAGED );
    user.last = value;
    user.begun = true;
    user.quiet = false;
  }
  if ( output ) for ( UInt32 i=0; i<frames*CHANNELS; i++ ) ( (float *) output )[i] = 1;
  double work = user.load;
  if ( user.every && user.callbacks % user.every == user.every - 1 ) work += user.slow;
  if ( work > 0 ) advance( now + work );
  // The input must stay as it is until the callback returns.
  if ( memcmp( in, user.seen.data(), user.seen.size() * sizeof( float ) ) ) user.gap( User::DAMAGED );
  user.callbacks++;
  return 0;
}

static User *listener = NULL;

static void tellOverload( const Device &device )
{
  const AudioObjectPropertyAddress property = { kAudioDeviceProcessorOverload, kAudioObjectPropertyScopeGlobal, 0 };
  if ( device.overload ) device.overload( 0, &property );
}

// One cycle of a device, as the system runs it.
static void cycle( Device &device )
{
  const UInt32 frames = device.size, channels = device.streamChannels();
  std::vector<float> data[2][CHANNELS];
  std::vector<char> lists[2];
  AudioTimeStamp stamps[3];
  memset( stamps, 0, sizeof( stamps ) );
  for ( int side=0; side<2; side++ ) {
    const UInt32 count = ( side ? device.input : device.output ) ? device.streams : 0;
    lists[side].assign( sizeof( AudioBufferList ) + CHANNELS * sizeof( AudioBuffer ), 0 );
    AudioBufferList *list = (AudioBufferList *) lists[side].data();
    list->mNumberBuffers = count;
    for ( UInt32 i=0; i<count; i++ ) {
      data[side][i].assign( frames * channels, 0.0f );
      if ( side ) for ( UInt32 k=0; k<frames*channels; k++ ) data[side][i][k] = (float) ( device.frame + k / channels + 1 );
      list->mBuffers[i].mNumberChannels = channels;
      list->mBuffers[i].mDataByteSize = side && device.empty ? 0 : (UInt32) ( frames * channels * sizeof( float ) );
      list->mBuffers[i].mData = device.on[side] ? data[side][i].data() : NULL;
    }
    stamps[side].mFlags = kAudioTimeStampSampleHostTimeValid;
    stamps[side].mSampleTime = device.frame + ( side ? 0 : 2 * frames );
    stamps[side].mHostTime = (UInt64) ( ( 1 + device.next ) * AudioGetHostClockFrequency() );
  }
  stamps[2] = stamps[1];
  if ( device.output ) {
    if ( device.played >= 0 && device.played != stamps[0].mSampleTime ) listener->gap( User::MISSING );
    device.played = stamps[0].mSampleTime + frames;
  }
  device.busy = true;
  device.block( &stamps[2], (AudioBufferList *) lists[1].data(), &stamps[1], (AudioBufferList *) lists[0].data(), &stamps[0] );
  device.busy = false;
  device.next += frames / ( RATE * device.speed );
  device.frame += frames;
  // The device does not wait for a callback that is too slow. As measured
  // with macOS 15, its sample time jumps then, and there is a notice.
  if ( now >= device.next ) {
    const double period = device.size / ( RATE * device.speed );
    const double missed = std::floor( ( now - device.next ) / period ) + 1;
    device.next += missed * period;
    device.frame += missed * device.size;
    if ( notice == BEFORE ) tellOverload( device );
    device.noticed = notice != AFTER;
  }
  else if ( !device.noticed ) {
    tellOverload( device );
    device.noticed = true;
  }
  device.wakes = wakeTime( device );
}

// Runs what is due until then.
static void advance( double until )
{
  for ( ;; ) {
    Device *first = NULL;
    for ( Device &device : devices )
      if ( device.runs && !device.busy && device.wakes <= until && ( !first || device.wakes < first->wakes ) ) first = &device;
    if ( !first ) break;
    now = std::max( now, first->wakes );
    cycle( *first );
  }
  now = std::max( now, until );
}

/*************** The tests ***************/

struct Setup {
  const char *text;
  bool one;               // one device for both directions
  UInt32 frames;
  double ppm;             // the input is so much faster
  double phase;           // of the input against the output, in buffers
  double load;            // of a buffer
  long every;             // one callback of so many takes
  double slow;            // so many buffers more
  double jitter;          // milliseconds that a thread can be late
  UInt32 size[2];         // that another program sets for the devices after a second, or 0
  UInt32 streams;         // of each device and direction
  double seconds;
  int directions;         // 1 = output, 2 = input, 3 = both
};

static bool verbose = false;

// Each gap must be told by its callback or the next one, and nothing else.
static void compare( const User &user, const char *text )
{
  const int kinds[2] = { RTAUDIO_OUTPUT_UNDERFLOW, RTAUDIO_INPUT_OVERFLOW };
  long untold = 0, alone = 0, reports[2] = { 0, 0 };
  for ( int kind=0; kind<2; kind++ ) {
    std::vector<long> gaps, told;
    for ( const User::Event &gap : user.gaps )
      if ( ( gap.what == User::MISSING ) == ( kind == 0 ) && ( gaps.empty() || gaps.back() != gap.callback ) ) gaps.push_back( gap.callback );
    for ( const User::Event &report : user.reports ) if ( report.what & kinds[kind] ) told.push_back( report.callback );
    reports[kind] = (long) told.size();
    size_t k = 0;
    for ( long gap : gaps ) {
      while ( k < told.size() && told[k] < gap ) { k++; alone++; }
      if ( k < told.size() && told[k] <= gap + 1 ) k++;
      else if ( gap < user.callbacks ) untold++; // no callback came after the last one
    }
    alone += (long) ( told.size() - k );
  }
  CHECK( untold == 0 );
  CHECK( alone == 0 );
  if ( untold || alone || verbose )
    std::cout << "  " << text << ": " << user.callbacks << " callbacks, sound missing " << user.count( User::MISSING ) << " times, lost " << user.count( User::LOST )
              << ", damaged " << user.count( User::DAMAGED ) << "; " << reports[0] << " and " << reports[1] << " reports, " << untold << " gaps not told, " << alone << " reports without a gap" << std::endl;
}

static void start( RtAudio &audio, User &user, const Setup &setup )
{
  Device &output = devices[setup.one ? 2 : 0], &input = devices[setup.one ? 2 : 1];
  user.clear();
  input.speed = 1 + setup.ppm * 1e-6;
  output.next = now + 0.01;
  input.next = output.next + ( setup.one ? 0 : setup.phase * setup.frames / RATE );
  input.frame = 0;
  output.played = -1;
  for ( Device &device : devices ) {
    device.jitter = setup.jitter * 1e-3;
    device.wakes = wakeTime( device );
  }
  CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
}

// Opens the stream and runs it. The function is called while it runs.
template<typename Function>
static void test( const Setup &setup, User &user, Function function )
{
  user.clear();
  user.load = setup.load * setup.frames / RATE;
  user.every = setup.every;
  user.slow = setup.slow * setup.frames / RATE;
  listener = &user;
  for ( Device &device : devices ) device.streams = setup.streams ? setup.streams : 1;
  RtAudio audio( RtAudio::MACOSX_CORE, []( RtAudioErrorType, const std::string &text ) { std::cout << "  " << text << std::endl; } );
  RtAudio::StreamParameters ends[2];
  const char *names[2] = { setup.one ? "interface" : "speaker", setup.one ? "interface" : "microphone" };
  for ( unsigned int id : audio.getDeviceIds() )
    for ( int i=0; i<2; i++ ) if ( audio.getDeviceInfo( id ).uid == names[i] ) ends[i].deviceId = id;
  ends[0].nChannels = ends[1].nChannels = CHANNELS;
  unsigned int frames = setup.frames;
  if ( !CHECK( audio.openStream( setup.directions & 1 ? &ends[0] : NULL, setup.directions & 2 ? &ends[1] : NULL, RTAUDIO_FLOAT32, (unsigned int) RATE, &frames, callback, &user ) == RTAUDIO_NO_ERROR ) ) return;
  start( audio, user, setup );
  advance( now + 1 );
  for ( int i=0; i<2; i++ ) if ( setup.size[i] ) devices[setup.one ? 2 : i].size = setup.size[i];
  advance( now + setup.seconds );
  function( audio );
  audio.abortStream();
  compare( user, setup.text );
}

static void test( const Setup &setup, User &user ) { test( setup, user, []( RtAudio & ) {} ); }

static void testClocks()
{
  for ( UInt32 size : { 0u, 512u } ) {
    for ( double ppm : { -1000., -100., 100., 1000. } ) {
      for ( double load : { 0., 0.6 } ) {
        const Setup setup = { "two clocks", false, 256, ppm, 0.5, load, 0, 0, 0.05, { size, size }, 1, 120, 3 };
        User user;
        test( setup, user );
        // One block for each block that the clocks differ.
        const double slips = 121 * RATE * std::fabs( ppm ) * 1e-6 / 256;
        CHECK( user.count( ppm < 0 ? User::MISSING : User::LOST ) >= ( size ? 0 : slips - 2 ) );
        CHECK( user.gaps.size() <= slips + 2 );
        CHECK( user.count( User::DAMAGED ) == 0 );
        // The same, and the threads are late more than the clocks differ in a second.
        const Setup late = { "two clocks, late threads", false, 256, ppm, 0.5, load / 2, 0, 0, 1.5, { size, size }, 1, 120, 3 };
        test( late, user );
        CHECK( user.gaps.size() <= slips + 3 );
        CHECK( user.count( User::DAMAGED ) == 0 );
      }
    }
  }
}

static void testOneClock()
{
  for ( double phase : { 0.02, 0.25, 0.5, 0.75, 0.98 } ) {
    for ( double load : { 0., 0.4, 0.9 } ) {
      for ( UInt32 streams : { 1u, 2u } ) {
        const Setup setup = { "one clock", false, 256, 0, phase, load, 0, 0, 0.05, { 0, 0 }, streams, 5, 3 };
        User user;
        test( setup, user );
        CHECK( user.gaps.empty() );
      }
    }
  }
  // The cycles of both come at nearly the same time, and it depends on their
  // threads which one is first. That may cost one block, but not again and
  // again.
  for ( double phase : { 0., 0.02, 0.05, 0.95, 0.98 } ) {
    for ( double jitter : { 0.3, 1.5 } ) {
      const Setup setup = { "one clock, late threads", false, 256, 0, phase, 0.2, 0, 0, jitter, { 0, 0 }, 1, 60, 3 };
      User user;
      test( setup, user );
      CHECK( user.gaps.size() <= 1 );
      CHECK( user.count( User::DAMAGED ) == 0 );
    }
  }
  const Setup setup = { "one device", true, 256, 0, 0, 0.9, 0, 0, 0.05, { 0, 0 }, 1, 5, 3 };
  User user;
  test( setup, user );
  CHECK( user.gaps.empty() );
}

static void testSlow()
{
  for ( int variant=0; variant<6; variant++ ) {
    const bool one = variant % 2;
    notice = (Notice) ( variant / 2 );
    for ( UInt32 size : { 0u, 128u, 512u } ) {
      for ( double slow : { 0.7, 1.5, 3., 20. } ) {
        const Setup setup = { one ? "slow callbacks, one device" : "slow callbacks, two devices", one, 256, 0, 0.5, 0.1, 101, slow, 0.05, { size, size }, 1, 20, 3 };
        User user;
        test( setup, user );
        if ( slow > 1 && !size ) CHECK( user.count( User::MISSING ) >= 30 );
        CHECK( user.count( User::DAMAGED ) == 0 );
      }
    }
  }
  notice = BEFORE;
}

static void testSizes()
{
  for ( bool one : { false, true } ) {
    for ( UInt32 output : { 0u, 64u, 480u, 1024u } ) {
      for ( UInt32 input : { 0u, 64u, 480u, 1024u } ) {
        if ( one && input != output ) continue;
        for ( double ppm : { -500., 0., 500. } ) {
          const Setup setup = { one ? "other sizes, one device" : "other sizes, two devices", one, 256, one ? 0 : ppm, 0.5, 0.2, 0, 0, 0.05, { output, one ? 0 : input }, 1, 60, 3 };
          User user;
          test( setup, user );
          CHECK( user.count( User::DAMAGED ) == 0 );
        }
      }
    }
  }
}

// Only one direction.
static void testDirections()
{
  for ( int directions : { 1, 2 } ) {
    for ( UInt32 size : { 0u, 480u } ) {
      const Setup setup = { directions == 1 ? "output" : "input", false, 256, 0, 0, 0.1, 101, 2, 0.05, { size, size }, 1, 20, directions };
      User user;
      test( setup, user );
      CHECK( user.gaps.size() >= 30 );
    }
  }
}

// The system runs only the direction that the stream uses.
static void testUsage()
{
  for ( UInt32 streams : { 1u, 2u } ) {
    for ( int directions : { 1, 2, 3 } ) {
      const Setup setup = { "one device with both directions", true, 256, 0, 0, 0.1, 0, 0, 0.05, { 0, 0 }, streams, 5, directions };
      User user;
      test( setup, user, [&]( RtAudio &audio ) {
        CHECK( devices[2].on[0] == ( ( directions & 1 ) != 0 ) );
        CHECK( devices[2].on[1] == ( ( directions & 2 ) != 0 ) );
        CHECK( audio.stopStream() == RTAUDIO_NO_ERROR );
        start( audio, user, setup );
        CHECK( devices[2].on[0] == ( ( directions & 1 ) != 0 ) );
        CHECK( devices[2].on[1] == ( ( directions & 2 ) != 0 ) );
        advance( now + 1 );
      } );
      CHECK( user.callbacks > 100 );
      CHECK( user.gaps.empty() );
    }
  }
}

// A stream that is stopped and starts again begins without a status, also
// if the last callback was too slow and nobody was told of it any more.
static void testRestart()
{
  for ( int variant=0; variant<4; variant++ ) {
    notice = variant / 2 ? AFTER : BEFORE;
    const Setup setup = { "started again", variant % 2 == 1, 256, 0, 0.5, 0, 0, 0, 0.05, { 0, 0 }, 1, 1, 3 };
    User user;
    test( setup, user, [&]( RtAudio &audio ) {
      for ( int i=0; i<50; i++ ) {
        user.every = 1; // the last one is too slow
        user.slow = 0.1;
        advance( now + 0.01 );
        CHECK( audio.abortStream() == RTAUDIO_NO_ERROR );
        for ( Device &device : devices ) if ( device.overload ) tellOverload( device );
        user.every = 0;
        now += 0.5;
        start( audio, user, setup );
        advance( now + 0.2 );
        CHECK( user.gaps.empty() && user.reports.empty() );
      }
    } );
  }
  notice = BEFORE;
}

// One device begins later than the other, or stands still for a while.
static void testPause()
{
  for ( UInt32 size : { 0u, 1024u } ) {
    for ( int which : { 0, 1 } ) {
      for ( double pause : { 0.02, 0.5, 5. } ) {
        const Setup setup = { which ? "the input pauses" : "the output pauses", false, 256, 0, 0.5, 0.2, 0, 0, 0.05, { size, size }, 1, 3, 3 };
        User user;
        test( setup, user, [&]( RtAudio &audio ) {
          Device &device = devices[which];
          const auto stand = [&] {
            const double period = device.size / RATE, cycles = std::ceil( pause / period );
            device.next += cycles * period;
            device.wakes = wakeTime( device );
            // It goes on without a jump, or leaves out the time.
            if ( which ) device.frame += cycles * device.size;
          };
          stand();
          advance( now + pause + 3 );
          compare( user, "  after the pause" );
          audio.abortStream();
          start( audio, user, setup );
          stand();
          user.clear();
          advance( now + pause + 3 );
        } );
        CHECK( user.gaps.empty() );
      }
    }
  }
}

// The first device runs already while the second one starts. What it leaves
// out before the first callback is not a gap.
static void testStarting()
{
  for ( bool jump : { false, true } ) {
    const Setup setup = { "a gap while the second device starts", false, 256, 0, 0.5, 0, 0, 0, 0.05, { 0, 0 }, 1, 1, 3 };
    User user;
    whileStarting = [&] {
      devices[1].runs = false;
      advance( now + 0.3 );
      devices[1].runs = true;
      devices[1].next = now + 0.004;
      devices[1].wakes = wakeTime( devices[1] );
      if ( jump ) {
        devices[0].frame += 5 * 256;
        devices[0].played = -1;
      }
      tellOverload( devices[0] );
      if ( jump ) advance( now + 0.01 );
    };
    test( setup, user );
    CHECK( user.gaps.empty() );
  }
  whileStarting = NULL;
}

// The first block of the callback comes from many cycles of the device. A gap
// between them is one for the callback, and a gap before all of them is not.
static void testFirstBlock()
{
  for ( int directions : { 2, 3 } ) {
    for ( bool one : { false, true } ) {
      if ( one && directions == 2 ) continue;
      const Setup setup = { "a gap in the first block", one, 4096, 0, 0, 0, 0, 0, 0.05, { 256, 256 }, 1, 1, directions };
      Device &device = devices[one ? 2 : 1];
      long told = 0;
      User user;
      test( setup, user, [&]( RtAudio &audio ) {
        for ( int cycles=0; cycles<40; cycles++ ) {
          for ( int early : { 0, 3, 16, 20 } ) { // cycles before startStream() returns
            if ( early && directions == 3 ) continue;
            compare( user, setup.text );
            audio.abortStream();
            const auto jump = [&] {
              device.frame += 5 * 256;
              if ( user.callbacks == 0 ) device.played = -1; // nothing was played yet
            };
            const double begin = now + 0.01, period = 256 / RATE;
            whileStarting = [&] {
              if ( cycles < early ) {
                advance( begin + ( cycles - 0.5 ) * period );
                jump();
              }
              if ( early ) advance( begin + ( early - 0.5 ) * period );
            };
            start( audio, user, setup );
            whileStarting = NULL; // it uses variables from here
            if ( cycles >= early ) {
              advance( begin + ( cycles - 0.5 ) * period );
              jump();
            }
            advance( now + 0.5 );
            told += user.reports.size();
            CHECK( user.gaps.size() <= 2 );
          }
        }
      } );
      CHECK( told >= 30 );
    }
  }
}

// The buffers of the input have no frames for a while. That is one gap.
static void testNoFrames()
{
  const Setup setup = { "no frames", true, 256, 0, 0, 0, 0, 0, 0.05, { 0, 0 }, 1, 1, 3 };
  User user;
  test( setup, user, [&]( RtAudio & ) {
    CHECK( user.reports.empty() );
    devices[2].empty = true;
    advance( now + 1 );
    devices[2].empty = false;
    advance( now + 1 );
    CHECK( user.gaps.size() == 2 && user.gaps[0].what == User::MISSING ); // and its number has changed when it is there again
    CHECK( user.reports.size() == 1 && user.reports[0].what == RTAUDIO_INPUT_OVERFLOW );
    CHECK( user.count( User::DAMAGED ) == 0 );
    user.clear();
  } );
}

// The notice of a gap can come before the last cycle in front of it.
static void testNotice()
{
  AudioTimeStamp time;
  memset( &time, 0, sizeof( time ) );
  time.mFlags = kAudioTimeStampSampleTimeValid;
  CoreCycles cycles;
  const auto cycle = [&]( bool notice, UInt32 jump = 0 ) {
    time.mSampleTime += jump;
    const bool broken = cycles.broken( &time, 256, notice, 48000 );
    time.mSampleTime += 256;
    return broken;
  };
  for ( int i=0; i<100; i++ ) CHECK( !cycle( false ) );
  CHECK( cycle( true ) );
  CHECK( !cycle( false, 512 ) );
  CHECK( cycle( false, 512 ) );
  for ( int i=0; i<100; i++ ) CHECK( !cycle( false ) );
  CHECK( cycle( true, 512 ) );
  CHECK( !cycle( true ) );
}

// The output device begins so late that a block of the input has no place. A gap
// inside of that block is not one for the callback, which gets nothing of it.
static void testFull()
{
  CoreQueue queue;
  queue.setup( 256 * sizeof( float ), 256, 256 );
  while ( queue.slot() ) queue.pushed( 1 );
  queue.broken = GAP_INSIDE; // from the cycles before the end of the next block
  CHECK( !queue.slot() );
  UInt64 time;
  queue.next( time, 256 ); // all of this is too old
  queue.taken();
  CHECK( time == 0 && !queue.lost );
  for ( int i=0; i<10; i++ ) {
    CHECK( queue.slot() );
    queue.pushed( 2 );
    queue.next( time, 256 );
    CHECK( time == 2 && !queue.lost );
    queue.taken();
  }
}

// The two devices have threads of their own, which run at the same time here.
static int threadCallback( void *output, void *input, unsigned int frames, double, RtAudioStreamStatus, void *data )
{
  long *counts = (long *) data; // callbacks, and damaged blocks
  const float *in = (const float *) input;
  bool ok = true;
  if ( in[0] != 0 ) for ( UInt32 i=0; i<frames; i++ ) ok = ok && in[2*i] == in[0] + i && in[2*i+1] == in[2*i];
  counts[1] += !ok;
  const float value = (float) ( ++counts[0] );
  for ( UInt32 i=0; i<frames*CHANNELS; i++ ) ( (float *) output )[i] = value;
  return 0;
}

static void testThreads()
{
  for ( Device &device : devices ) {
    device.streams = 2;
    device.size = 256;
  }
  long counts[2] = { 0, 0 };
  RtAudio audio( RtAudio::MACOSX_CORE );
  RtAudio::StreamParameters ends[2];
  for ( unsigned int id : audio.getDeviceIds() )
    for ( int i=0; i<2; i++ ) if ( audio.getDeviceInfo( id ).uid == devices[i].name ) ends[i].deviceId = id;
  ends[0].nChannels = ends[1].nChannels = CHANNELS;
  unsigned int frames = 256;
  if ( !CHECK( audio.openStream( &ends[0], &ends[1], RTAUDIO_FLOAT32, (unsigned int) RATE, &frames, threadCallback, counts ) == RTAUDIO_NO_ERROR ) ) return;
  CHECK( audio.startStream() == RTAUDIO_NO_ERROR );
  std::atomic<long> damaged( 0 );
  const auto run = [&]( int side ) {
    std::vector<char> memory( sizeof( AudioBufferList ) + sizeof( AudioBuffer ), 0 );
    AudioBufferList *list = (AudioBufferList *) memory.data(), none;
    none.mNumberBuffers = 0;
    std::vector<float> samples[2];
    list->mNumberBuffers = 2;
    AudioTimeStamp time;
    memset( &time, 0, sizeof( time ) );
    time.mFlags = kAudioTimeStampSampleTimeValid;
    for ( long i=0; i<20000; i++ ) {
      for ( int k=0; k<2; k++ ) {
        samples[k].resize( 256 );
        for ( int n=0; n<256; n++ ) samples[k][n] = side ? (float) ( i % 1000 * 256 + n + 1 ) : -1;
        list->mBuffers[k].mNumberChannels = 1;
        list->mBuffers[k].mDataByteSize = 256 * sizeof( float );
        list->mBuffers[k].mData = samples[k].data();
      }
      time.mSampleTime = i * 256.;
      devices[side].block( &time, side ? list : &none, &time, side ? &none : list, &time );
      if ( side ) continue;
      for ( int k=0; k<2; k++ )
        for ( float value : samples[k] ) if ( value != samples[0][0] ) { damaged++; break; }
    }
  };
  std::thread other( run, 1 );
  run( 0 );
  other.join();
  CHECK( damaged == 0 );
  CHECK( counts[1] == 0 );
  CHECK( counts[0] > 1000 );
  if ( damaged || counts[1] || verbose ) std::cout << "  two threads: " << counts[0] << " callbacks, " << damaged << " blocks of the output damaged, " << counts[1] << " of the input" << std::endl;
  audio.abortStream();
}

// Everything together.
static void testRandom( int rounds )
{
  static const UInt32 SIZES[] = { 0, 0, 0, 64, 128, 441, 480, 512, 1024 };
  for ( int i=0; i<rounds; i++ ) {
    const bool one = noise() % 4 == 0;
    const UInt32 frames = 64 << noise() % 4;
    notice = (Notice) ( noise() % 3 );
    const Setup setup = { "random", one, frames, one || noise() % 2 ? 0 : (double) ( noise() % 4000 ) - 2000, noise() % 100 / 100., noise() % 90 / 100.,
                          noise() % 2 ? 0 : (long) ( 50 + noise() % 500 ), noise() % 800 / 100., noise() % 40 / 100., { SIZES[noise() % 9], one ? 0 : SIZES[noise() % 9] },
                          1 + (UInt32) noise() % 2, 20, 3 };
    User user;
    const int before = failures;
    test( setup, user );
    CHECK( user.count( User::DAMAGED ) == 0 );
    if ( failures != before )
      std::cout << "  round " << i << ": " << frames << " frames, " << setup.ppm << " ppm, load " << setup.load << ", every " << setup.every << " " << setup.slow << " more, jitter "
                << setup.jitter << " ms, sizes " << setup.size[0] << " and " << setup.size[1] << ", notice " << notice << std::endl;
  }
  notice = BEFORE;
}

int main( int argc, char *argv[] )
{
  const int rounds = argc > 1 ? atoi( argv[1] ) : 200;
  verbose = argc > 2;
  testOneClock();
  testClocks();
  testSlow();
  testSizes();
  testDirections();
  testUsage();
  testRestart();
  testPause();
  testStarting();
  testFirstBlock();
  testNoFrames();
  testNotice();
  testFull();
  testThreads();
  testRandom( rounds );
  std::cout << ( failures ? "FAILED" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
