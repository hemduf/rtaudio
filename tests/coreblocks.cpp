/******************************************/
/*
  coreblocks.cpp

  Tests how RtAudio cuts the cycles of a CoreAudio
  device into the blocks of a stream, when the
  device has another buffer size than the stream.
  No device is used: the test plays the part of
  the device, with sizes that change at random.
  The class is not in the interface of the library,
  so the source of the library is included here.

  usage: coreblocks <rounds>
    rounds = number of random streams (default = 300)
*/
/******************************************/

#include "../RtAudio.cpp"
#include <cstdlib>
#include <iostream>
#include <random>

static int failures = 0;

#define CHECK( condition ) check( ( condition ), #condition, __LINE__ )

static bool check( bool ok, const char *text, int line )
{
  if ( !ok && ++failures < 20 ) std::cout << "FAILED, line " << line << ": " << text << std::endl;
  return ok;
}

// The buffers of the device for one cycle, each exactly as long as it must be.
struct Cycle {
  std::vector<char> memory;
  std::vector< std::vector<Float32> > data;

  Cycle( UInt32 first, const std::vector<UInt32> &channels, UInt32 frames )
    : memory( sizeof( AudioBufferList ) + ( first + channels.size() ) * sizeof( AudioBuffer ), 0 ), data( channels.size() )
  {
    list()->mNumberBuffers = (UInt32) ( first + channels.size() );
    for ( size_t i=0; i<channels.size(); i++ ) {
      data[i].assign( frames * channels[i], 0.0f );
      AudioBuffer &buffer = list()->mBuffers[first+i];
      buffer.mNumberChannels = channels[i];
      buffer.mDataByteSize = (UInt32) ( data[i].size() * sizeof( Float32 ) );
      buffer.mData = data[i].data();
    }
  }
  AudioBufferList *list() { return (AudioBufferList *) memory.data(); }
};

static AudioTimeStamp stampAt( double frame, double ticks )
{
  AudioTimeStamp time;
  memset( &time, 0, sizeof( time ) );
  time.mFlags = kAudioTimeStampSampleHostTimeValid;
  time.mSampleTime = frame;
  time.mHostTime = (UInt64) llround( ( frame + 1e6 ) * ticks );
  return time;
}

// Every sample is the number of its frame, plus a part for the channel.
// The numbers stay below 2^20, so a float has them exactly.
static Float32 sample( long frame, size_t stream, UInt32 channel )
{
  return (Float32) ( frame + 1 ) + 0.25f * (Float32) stream + 0.0625f * (Float32) channel;
}

static void testRandom( std::mt19937 &random )
{
  static const UInt32 SIZES[] = { 1, 15, 64, 100, 128, 256, 441, 480, 512, 1000, 1024, 2048, 4096 };
  const UInt32 frames = SIZES[2 + random() % 9];
  const int directions = 1 + random() % 3; // 1 = output, 2 = input, 3 = both
  const double rate = 48000;
  std::vector<UInt32> channels[2];
  UInt32 first[2];
  CoreBlocks blocks;
  for ( int side=0; side<2; side++ ) {
    first[side] = random() % 3;
    channels[side].resize( 1 + random() % 3 );
    for ( UInt32 &count : channels[side] ) count = 1 + random() % 3;
    if ( directions & ( side + 1 ) ) blocks.setup( side, first[side], channels[side], frames, rate );
  }
  const bool hasOutput = directions & 1, hasInput = directions & 2;
  const double outputDelay = 700; // frames from the input of a cycle to its output

  long position = 0;         // of the device, in frames
  long produced = 0;         // frames of the output that the stream has made
  long played = 0;           // frames of it that the device has got
  long lastInput = 0;        // the last frame of the input that the stream has got
  bool exact = true, inOrder = true, timed = true, sized = true, late = false;
  UInt32 count = frames;
  for ( int cycle=0; cycle<60; cycle++ ) {
    if ( random() % 6 == 0 ) count = SIZES[random() % 13];
    Cycle input( first[1], channels[1], count ), output( first[0], channels[0], count );
    for ( size_t i=0; i<channels[1].size(); i++ )
      for ( UInt32 k=0; k<count*channels[1][i]; k++ ) input.data[i][k] = sample( position + k / channels[1][i], i, k % channels[1][i] );
    const AudioTimeStamp inputTime = stampAt( position, blocks.ticks ), outputTime = stampAt( position + outputDelay, blocks.ticks );
    const bool direct = ( !hasOutput || blocks.fits( output.list(), 0 ) ) && ( !hasInput || blocks.fits( input.list(), 1 ) );
    if ( direct ) CHECK( count == frames );

    auto stream = [&]( const AudioBufferList *in, const AudioTimeStamp *inTime, const AudioBufferList *out, const AudioTimeStamp *outTime ) {
      if ( hasInput ) {
        for ( size_t i=0; i<channels[1].size(); i++ ) {
          const AudioBuffer &buffer = in->mBuffers[first[1]+i];
          const Float32 *data = (const Float32 *) buffer.mData;
          sized = sized && buffer.mDataByteSize == frames * channels[1][i] * sizeof( Float32 );
          long next = lastInput;
          for ( UInt32 k=0; k<frames*channels[1][i]; k++ ) {
            const UInt32 channel = k % channels[1][i], frame = k / channels[1][i];
            if ( channel == 0 && data[k] != 0 ) {
              ++next; // no frame is lost and none comes twice
              // The time belongs to the first frame of the block.
              const double expected = next - 1 - (double) frame;
              timed = timed && std::fabs( inTime->mSampleTime - expected ) < 1e-6
                && std::fabs( (double) inTime->mHostTime - ( expected + 1e6 ) * blocks.ticks ) <= 2;
            }
            if ( data[k] != 0 ) inOrder = inOrder && data[k] == sample( next - 1, i, channel );
          }
          if ( i + 1 == channels[1].size() ) lastInput = next;
        }
      }
      if ( hasOutput ) {
        const double expected = position + outputDelay + ( produced - played );
        // What is produced now follows all that is still to be played.
        timed = timed && std::fabs( outTime->mSampleTime - expected ) < 1e-6
          && std::fabs( (double) outTime->mHostTime - ( expected + 1e6 ) * blocks.ticks ) <= 2;
        for ( size_t i=0; i<channels[0].size(); i++ ) {
          const AudioBuffer &buffer = out->mBuffers[first[0]+i];
          sized = sized && buffer.mDataByteSize == frames * channels[0][i] * sizeof( Float32 );
          for ( UInt32 k=0; k<frames*channels[0][i]; k++ )
            ( (Float32 *) buffer.mData )[k] = sample( produced + k / channels[0][i], i, k % channels[0][i] );
        }
        produced += frames;
      }
      return CoreBlocks::NEXT;
    };
    if ( direct ) stream( input.list(), &inputTime, output.list(), &outputTime );
    else blocks.run( input.list(), &inputTime, output.list(), &outputTime, hasInput, hasOutput, stream );

    if ( hasOutput ) {
      for ( size_t i=0; i<channels[0].size(); i++ )
        for ( UInt32 k=0; k<count*channels[0][i]; k++ )
          exact = exact && output.data[i][k] == sample( played + k / channels[0][i], i, k % channels[0][i] );
      played += count;
      late = late || produced < played || produced - played >= (long) frames;
    }
    position += count;
    if ( hasInput ) late = late || position - lastInput >= (long) frames;
  }
  CHECK( exact );
  CHECK( inOrder );
  CHECK( timed );
  CHECK( sized );
  CHECK( !late );
  if ( !exact || !inOrder || !timed || !sized || late ) std::cout << "  block " << frames << ", directions " << directions << std::endl;
}

// A device that gives other streams than at the start: nothing is touched
// that is not there, and what is there goes on.
static void testLayout()
{
  std::vector<UInt32> two( 1, 2 ), eight( 1, 8 ), one( 1, 1 );
  CoreBlocks blocks;
  blocks.setup( 0, 1, two, 64, 48000 );
  blocks.setup( 1, 0, two, 64, 48000 );
  int calls = 0;
  Float32 heard = 0;
  auto stream = [&]( const AudioBufferList *in, const AudioTimeStamp *, const AudioBufferList *out, const AudioTimeStamp * ) {
    ++calls;
    heard = ( (Float32 *) in->mBuffers[0].mData )[1];
    for ( int k=0; k<128; k++ ) ( (Float32 *) out->mBuffers[1].mData )[k] = (Float32) ( 1 + k % 2 );
    return CoreBlocks::NEXT;
  };
  AudioTimeStamp time = stampAt( 0, blocks.ticks );
  const std::vector<UInt32> layouts[] = { eight, one };
  for ( const std::vector<UInt32> &layout : layouts ) {
    Cycle input( 0, layout, 64 ), output( 1, layout, 64 );
    std::fill( input.data[0].begin(), input.data[0].end(), 0.5f );
    CHECK( !blocks.fits( output.list(), 0 ) );
    blocks.run( input.list(), &time, output.list(), &time, true, true, stream );
    CHECK( heard == ( layout[0] > 1 ? 0.5f : 0.0f ) );
    for ( UInt32 k=0; k<64*layout[0]; k++ ) {
      const UInt32 channel = k % layout[0];
      CHECK( output.data[0][k] == ( channel < 2 ? (Float32) ( 1 + channel ) : 0.0f ) );
    }
  }
  CHECK( calls == 2 );

  Cycle input( 0, two, 64 ), output( 1, two, 64 );
  input.list()->mBuffers[0].mData = NULL; // the device gives no input
  blocks.run( input.list(), &time, output.list(), &time, true, true, stream );
  CHECK( calls == 3 && heard == 0 && output.data[0][127] == 2 );
  blocks.run( NULL, &time, output.list(), NULL, true, true, stream );
  CHECK( calls == 4 );
  output.list()->mNumberBuffers = 1; // the stream has disappeared
  blocks.run( input.list(), &time, output.list(), &time, true, true, stream );
  CHECK( calls == 4 );
}

// The end of the sound: one more block, then silence until the device stops.
static void testEnd()
{
  const std::vector<UInt32> one( 1, 1 );
  for ( UInt32 count : { 50u, 100u, 250u, 1000u } ) {
    CoreBlocks blocks;
    blocks.setup( 0, 0, one, 100, 48000 );
    int calls = 0;
    long sounding = 0;
    const AudioTimeStamp time = stampAt( 0, blocks.ticks );
    for ( int cycle=0; cycle<8; cycle++ ) {
      Cycle output( 0, one, count );
      blocks.run( NULL, NULL, output.list(), &time, false, true,
        [&]( const AudioBufferList *, const AudioTimeStamp *, const AudioBufferList *out, const AudioTimeStamp * ) {
          if ( ++calls == 1 ) std::fill_n( (Float32 *) out->mBuffers[0].mData, 100, 1.0f );
          return CoreBlocks::PAUSE;
        } );
      for ( Float32 value : output.data[0] ) sounding += value == 1.0f;
      CHECK( calls <= cycle + 1 );
    }
    CHECK( sounding == 100 );
  }
  // The stream is closed by the callback: the object is not touched again.
  std::unique_ptr<CoreBlocks> blocks( new CoreBlocks );
  blocks->setup( 0, 0, one, 100, 48000 );
  const AudioTimeStamp time = stampAt( 0, blocks->ticks );
  Cycle output( 0, one, 1000 );
  int calls = 0;
  blocks->run( NULL, NULL, output.list(), &time, false, true,
    [&]( const AudioBufferList *, const AudioTimeStamp *, const AudioBufferList *, const AudioTimeStamp * ) {
      ++calls;
      blocks.reset();
      return CoreBlocks::CLOSED;
    } );
  CHECK( calls == 1 );
}

// A duplex stream on two devices: the input comes in the cycles of one, the
// callback runs in those of the other. The test plays both, in the order of
// their clocks, and changes the sizes at random moments.
struct TwoDevices {
  UInt32 frames;
  CoreBlocks blocks[2];         // of the output and of the input; they share no data
  CoreQueue queue;
  long recorded, produced;
  long last;                    // number of the last frame that the callback got
  bool inOrder, timed, exact;
  bool whole;                   // the frames of a block follow each other, and are newer than those before
  long newest;                  // the largest number so far, also when some are lost
  int gaps;                     // places where input is missing
  long silent;                  // callbacks without input
  bool begun;                   // false if the first input may be missing; true after the first
  bool sound;                   // the last callback had input
  bool told;                    // the queue has told each gap, and no other

  TwoDevices( UInt32 blockFrames, UInt32 largest )
    : frames( blockFrames ), recorded( 0 ), produced( 0 ), last( 0 ), inOrder( true ), timed( true ), exact( true ), whole( true ), newest( 0 ), gaps( 0 ), silent( 0 ), begun( true ), sound( false ), told( true )
  {
    const std::vector<UInt32> one( 1, 1 );
    for ( int side=0; side<2; side++ ) blocks[side].setup( side, 0, one, frames, 48000 );
    queue.setup( frames * sizeof( Float32 ), frames, largest );
  }

  void input( UInt32 count )
  {
    Cycle cycle( 0, std::vector<UInt32>( 1, 1 ), count );
    for ( UInt32 k=0; k<count; k++ ) cycle.data[0][k] = sample( recorded + k, 0, 0 );
    const AudioTimeStamp time = stampAt( recorded, blocks[1].ticks );
    recorded += count;
    auto store = [&]( const AudioBufferList *in, const AudioTimeStamp *inTime, const AudioBufferList *, const AudioTimeStamp * ) {
      char *to = queue.slot();
      if ( to ) {
        memcpy( to, in->mBuffers[0].mData, frames * sizeof( Float32 ) );
        queue.pushed( inTime->mHostTime );
      }
      return CoreBlocks::NEXT;
    };
    queue.cycle[1] = count;
    if ( blocks[1].fits( cycle.list(), 1 ) ) store( cycle.list(), &time, NULL, NULL );
    else {
      queue.uneven = true;
      blocks[1].run( cycle.list(), &time, NULL, NULL, true, false, store );
    }
  }

  void output( UInt32 count )
  {
    Cycle cycle( 0, std::vector<UInt32>( 1, 1 ), count );
    const AudioTimeStamp time = stampAt( 0, blocks[0].ticks );
    auto callback = [&]( const AudioBufferList *, const AudioTimeStamp *, const AudioBufferList *, const AudioTimeStamp * ) {
      UInt64 hostTime = 0;
      const Float32 *block = (const Float32 *) queue.next( hostTime, frames );
      told = told && queue.missing == ( sound && block[0] == 0 );
      told = told && queue.lost == ( newest > 0 && block[0] != 0 && block[0] != (Float32) ( newest + 1 ) );
      sound = block[0] != 0;
      if ( block[0] == 0 ) {
        ++silent;
        timed = timed && hostTime == 0;
        for ( UInt32 k=0; k<frames; k++ ) exact = exact && block[k] == 0;
      }
      else {
        timed = timed && std::fabs( (double) hostTime - ( block[0] - 1 + 1e6 ) * blocks[0].ticks ) <= 2;
        const long first = (long) block[0];
        whole = whole && first > newest;
        if ( !begun ) last = first - 1;
        begun = true;
        if ( first != last + 1 ) {
          ++gaps;
          inOrder = false;
          last = first - 1;
        }
        for ( UInt32 k=0; k<frames; k++ ) whole = whole && block[k] == (Float32) ( first + (long) k );
        newest = first + frames - 1;
        for ( UInt32 k=0; k<frames; k++ ) inOrder = block[k] == (Float32) ++last && inOrder;
      }
      queue.taken();
      return CoreBlocks::NEXT;
    };
    queue.cycle[0] = count;
    if ( blocks[0].fits( cycle.list(), 0 ) ) callback( NULL, NULL, cycle.list(), &time );
    else {
      queue.uneven = true;
      blocks[0].run( NULL, NULL, cycle.list(), &time, false, true, callback );
    }
  }
};

static void testTwoDevices( std::mt19937 &random )
{
  static const UInt32 SIZES[] = { 64, 128, 256, 441, 480, 512, 1024, 2048, 4096 };
  const UInt32 frames = SIZES[random() % 7];
  TwoDevices stream( frames, 4096 );
  UInt32 size[2] = { frames, frames };
  UInt32 recording = frames;
  long next[2] = { frames / 2, 0 }; // the output comes in the middle between two inputs
  int changes = 0, smaller = 0;
  long silentBefore = 0;
  bool silentOnlyAfterChange = true;
  int quiet = 0;                    // cycles since the last change
  for ( int step=0; step<600; step++ ) {
    if ( random() % 100 == 0 && step > 4 ) {
      const UInt32 before = size[0] + size[1];
      size[random() % 2] = SIZES[random() % 9];
      if ( size[0] + size[1] < before ) ++smaller;
      ++changes;
      quiet = 0;
    }
    if ( next[1] <= next[0] ) { // these frames were recorded since the last time
      stream.input( recording );
      recording = size[1];
      next[1] += recording;
    }
    else { stream.output( size[0] ); next[0] += size[0]; }
    if ( ++quiet > 300 ) silentOnlyAfterChange = silentOnlyAfterChange && stream.silent == silentBefore;
    silentBefore = stream.silent;
  }
  // Input is only lost to make the delay shorter again, once for each time.
  CHECK( stream.whole );
  CHECK( stream.gaps <= smaller );
  CHECK( stream.timed );
  CHECK( stream.told );
  CHECK( stream.exact );
  CHECK( silentOnlyAfterChange );
  CHECK( changes > 0 || stream.silent == 0 );
  if ( !stream.whole || stream.gaps > smaller ) std::cout << "  block " << frames << ", last sizes " << size[0] << " and " << size[1] << std::endl;
}

// An output device that begins late does not make the input late.
static void testLateOutput()
{
  for ( int late : { 0, 5, 40, 400 } ) {
    TwoDevices stream( 256, 4096 );
    stream.begun = false;
    for ( int i=0; i<late; i++ ) stream.input( 1024 );
    for ( int i=0; i<200; i++ ) {
      if ( i % 4 == 0 ) stream.input( 1024 );
      const long before = stream.silent;
      stream.output( 256 );
      if ( i > 100 ) CHECK( stream.silent == before );
    }
    CHECK( stream.inOrder );
    CHECK( stream.told );
    CHECK( stream.recorded - stream.last <= 2 * 1024 + 3 * 256 );
  }
}

// The output device pauses when it gets a larger buffer. The input of this
// time must not stay in the queue until the stream stops.
static void testPausedOutput()
{
  for ( int pause : { 0, 2, 28, 200 } ) {
    TwoDevices stream( 256, 4096 );
    for ( int i=0; i<100; i++ ) { stream.input( 512 ); stream.output( 512 ); }
    for ( int i=0; i<pause; i++ ) stream.input( 512 );
    for ( int i=0; i<50; i++ ) {
      for ( int k=0; k<8; k++ ) stream.input( 512 );
      stream.output( 4096 );
    }
    CHECK( stream.whole );
    CHECK( stream.told );
    CHECK( stream.queue.head - stream.queue.tail <= 2 * CoreQueue::needed( 256, 512, 4096 ) + 2 );
    const long before = stream.silent;
    for ( int k=0; k<8; k++ ) stream.input( 512 );
    stream.output( 4096 );
    CHECK( stream.silent == before );

    // The old size again: the delay of the large one must not stay.
    for ( int i=0; i<400; i++ ) { stream.input( 512 ); stream.output( 512 ); }
    CHECK( stream.whole );
    CHECK( stream.told );
    CHECK( stream.silent == before );
    CHECK( stream.queue.head - stream.queue.tail <= 2 * CoreQueue::needed( 256, 512, 512 ) + 2 );
  }
}

// Some devices have cycles that are not quite the same each time. The delay
// must not grow with the drift of the clocks then either.
static void testUnsteadyOutput( std::mt19937 &random )
{
  TwoDevices stream( 512, 4096 );
  double input = 0, output = 256;
  UInt32 most = 0;
  while ( output < 120 * 48000.0 ) {
    if ( input <= output ) { stream.input( 512 ); input += 512; }
    else {
      const UInt32 size = 512 + random() % 2;
      stream.output( size );
      output += size * 1.005; // the clock is slower
    }
    most = std::max( most, stream.queue.head - stream.queue.tail );
  }
  CHECK( stream.whole );
  CHECK( stream.told );
  CHECK( most <= 3 * CoreQueue::needed( 512, 512, 513 ) + 2 );
}

// The same with a thread for each device, whose clocks are not in step.
static void testThreads()
{
  TwoDevices stream( 128, 4096 );
  std::atomic<bool> end( false );
  std::thread input( [&] {
    for ( int i=0; i<20000; i++ ) { stream.input( 512 ); std::this_thread::yield(); }
    end = true;
  } );
  while ( !end ) stream.output( 128 );
  input.join();
  // When one thread is late, the queue may drop whole blocks or give
  // silence. It never gives a mixture of two blocks, or an old one.
  CHECK( stream.whole );
  CHECK( stream.told );
  CHECK( stream.queue.uneven );
  CHECK( stream.timed );
}

// A notice about an earlier stream does not hide the loss of this one.
struct Guards : public RtApi {
  static void test()
  {
    StreamGuard guard( NULL );
    guard.request( guard.lost, 6 );
    guard.request( guard.lost, 5 );
    CHECK( guard.lost == 6 );
    guard.request( guard.lost, 7 );
    CHECK( guard.lost == 7 );
  }
};

int main( int argc, char *argv[] )
{
  std::mt19937 random( 1822 );
  const int rounds = argc > 1 ? atoi( argv[1] ) : 300;
  for ( int i=0; i<rounds; i++ ) testRandom( random );
  for ( int i=0; i<rounds; i++ ) testTwoDevices( random );
  testLateOutput();
  testPausedOutput();
  testUnsteadyOutput( random );
  testThreads();
  testLayout();
  testEnd();
  Guards::test();
  std::cout << rounds << " streams, " << ( failures ? "FAILED" : "passed" ) << std::endl;
  return failures ? 1 : 0;
}
