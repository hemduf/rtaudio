# weak.py <variant>: takes one correction out
import sys,shutil
v=sys.argv[1]; s=open('RtAudio.cpp').read()
def r(a,b):
    global s
    assert s.count(a)==1,(s.count(a),a); s=s.replace(a,b)
if v=='strerror': r('  if ( !audioCallbackOf ) return snd_strerror( code );','  return snd_strerror( code );')
elif v=='overrun': r('            errorText_ = "RtApiAlsa::callbackEvent: audio read error, overrun.";','            ;')
elif v=='jack': r('      errorText_ = text; // openStream() reports it once more\n      return FAILURE;','      return FAILURE;')
elif v=='c': shutil.copy('base/oldc.cpp','rtaudio_c.cpp')
elif v=='cthread':
    # one result for each object, written by every thread
    t=open('rtaudio_c.cpp').read()
    for x,y in (('  std::atomic<rtaudio_error_t> errtype;\n','  std::atomic<rtaudio_error_t> errtype, callerr;\n'),('    audio->errtype = RTAUDIO_ERROR_NONE;\n','    audio->errtype = RTAUDIO_ERROR_NONE; audio->callerr = RTAUDIO_ERROR_NONE;\n'),('Call::report(audio, (rtaudio_error_t)type);','audio->callerr = (rtaudio_error_t)type;'),('  return call.error;','  return call.audio->callerr;')):
        assert t.count(x)==1,x; t=t.replace(x,y)
    open('rtaudio_c.cpp','w').write(t)
else: sys.exit(1)
open('RtAudio.cpp','w').write(s)
