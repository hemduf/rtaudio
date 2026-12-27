# fault.py <variant>: puts a fault into closeLostStream()
import sys
s=open('RtAudio.cpp').read(); v=sys.argv[1]
def r(a,b):
    global s
    assert s.count(a)==1; s=s.replace(a,b)
if v=='forget': r("  std::unique_lock<std::recursive_mutex> lock( guard.mutex );\n  RtApi *api = guard.api;\n  if ( api == 0 ||","  std::unique_lock<std::recursive_mutex> lock( guard.mutex, std::try_to_lock );\n  if ( !lock.owns_lock() ) return;\n  RtApi *api = guard.api;\n  if ( api == 0 ||")
elif v=='always': r("  if ( api == 0 || guard.stream != stream || api->stream_.state == STREAM_CLOSED )","  if ( api == 0 )")
elif v!='new': sys.exit(1)
open('RtAudio.cpp','w').write(s)
