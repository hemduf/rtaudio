s=open('RtAudio.cpp').read()
i=s.index('RtApiPipe :: deactivate( bool flush )'); a='  pw_thread_loop_stop( loop );\n'; j=s.index(a,i)
s=s[:j]+s[j+len(a):]
open('RtAudio.cpp','w').write(s)
