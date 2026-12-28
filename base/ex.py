import sys
s=open(sys.argv[1]).read()
a=s.index('  struct Fifo\n'); b=s.index('  };\n\n',s.index('void copy( char *to, size_t toFrames',a))+5
c=s.index('// not while the callbacks run.\nvoid RtApiPipe :: Fifo :: setup'); d=s.index('// this is the audio callback for input streams. if an output stream exists,')
print('''#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>
typedef unsigned long RtAudioFormat; typedef signed short Int16; typedef signed int Int32; typedef float Float32; typedef double Float64;
static const RtAudioFormat RTAUDIO_SINT8 = 1, RTAUDIO_SINT16 = 2, RTAUDIO_SINT24 = 4, RTAUDIO_SINT32 = 8, RTAUDIO_FLOAT32 = 16, RTAUDIO_FLOAT64 = 32;
#pragma pack(push, 1)
struct S24 { unsigned char c3[3]; S24 &operator=( int i ) { for ( int k=0; k<3; k++ ) c3[k] = (unsigned char) ( i >> 8 * k ); return *this; } int asInt() { int i = c3[0] | c3[1] << 8 | c3[2] << 16; return i & 0x800000 ? i | ~0xffffff : i; } };
#pragma pack(pop)
struct spa_chunk { uint32_t offset, size; int32_t stride, flags; };
struct spa_data { uint32_t type, flags; int64_t fd; uint32_t mapoffset, maxsize; void *data; spa_chunk *chunk; };
struct spa_buffer { uint32_t n_metas, n_datas; void *metas; spa_data *datas; };
struct spa_fraction { uint32_t num, denom; };
struct pw_time { int64_t now; spa_fraction rate; uint64_t ticks; int64_t delay; uint64_t queued; };
struct RtApiPipe {
'''+s[a:b]+'};\n'+s[c:d])
