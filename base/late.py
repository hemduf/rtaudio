import sys
s=open('RtAudio.cpp').read(); v=sys.argv[1]
def r(a,b):
    global s
    assert s.count(a)==1,a; s=s.replace(a,b)
if v=='none': r("  while ( guard_->calling[0] > 0 && !inAudioCallback && std::chrono::steady_clock::now() < end ) Sleep( 1 );","")
if v=='forever': r("!inAudioCallback && std::chrono::steady_clock::now() < end )","!inAudioCallback )")
if v=='nohandle': r("    if ( thread ? WaitForSingleObject( thread, 0 ) == WAIT_OBJECT_0 : std","    if ( thread ? false : std")
if v=='nolimit': r("== WAIT_OBJECT_0 : std::chrono::steady_clock::now() >= end )","== WAIT_OBJECT_0 : false )")
if v=='oldhandle': r("  if ( const HANDLE before = stopThread_.exchange( NULL ) ) CloseHandle( before );\n","")
if v=='leakclose': r("  drivers.removeCurrentDriver();\n  if ( const HANDLE thread = stopThread_.exchange( NULL ) ) CloseHandle( thread );\n","  drivers.removeCurrentDriver();\n  stopThread_ = NULL;\n")
assert v.startswith('new') or s!=open('RtAudio.cpp').read()
open('RtAudio.cpp','w').write(s)
