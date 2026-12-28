import sys
f=sys.argv[1] if len(sys.argv)>1 else ''
s=open('RtAudio.cpp').read()
def r(a,b):
    global s
    assert s.count(a)==1,(s.count(a),a); s=s.replace(a,b)
if f=='drop': r('    api->fifo.push( source, frames, time,','    static long planted = 0; if ( ++planted % 1600 != 300 ) api->fifo.push( source, frames, time,')
if f=='skip': r('  pw_buffer *input = pw_stream_dequeue_buffer( api->input );','  static long planted = 0; if ( ++planted % 1600 == 300 ) return;\n  pw_buffer *input = pw_stream_dequeue_buffer( api->input );')
if f=='silence':
    r('if ( !begun || waiting < frames || ( quiet && left < (std::ptrdiff_t)wanted ) )','static long planted = 0; const bool plant = ++planted % 1500 == 0; if ( !begun || waiting < frames || plant || ( quiet && left < (std::ptrdiff_t)wanted ) )')
    r('if ( left < (std::ptrdiff_t)wanted )\n','if ( left < (std::ptrdiff_t)wanted || plant )\n')
    r('silent += wanted - left;','silent += plant ? frames : wanted - left;')
open('RtAudio.cpp','w').write(s)
