# adds a trace to pull() and to the test; and "an <out> <trace>" prints what matters
import sys
if sys.argv[1]=='patch':
    s=open('RtAudio.cpp').read()
    head='''
struct TraceRow { double at; long long now, newest; long frames, written, read, silent, left, reserve, limit, latency; int came, missed, lost, quiet; };
static TraceRow traceRows[1<<17]; static std::atomic<size_t> traceCount(0);
static double traceNow(){ return std::chrono::duration<double,std::milli>( std::chrono::steady_clock::now().time_since_epoch() ).count(); }
struct TracePush { double at; long long now; long frames; };
static TracePush pushRows[1<<17]; static std::atomic<size_t> pushCount(0);
void traceDump(){ const char *f=getenv("TRACE"); FILE *o=f?fopen(f,"w"):0; if(!o) return;
 for(size_t i=0;i<traceCount&&i<(1<<17);i++){ TraceRow&r=traceRows[i]; fprintf(o,"P %.3f %.3f %.3f %ld %ld %ld %ld %ld %ld %ld %ld %d %d %d %d\\n",r.at,r.now/1e6,r.newest/1e6,r.frames,r.written,r.read,r.silent,r.left,r.reserve,r.limit,r.latency,r.came,r.missed,r.lost,r.quiet); }
 for(size_t i=0;i<pushCount&&i<(1<<17);i++){ TracePush&r=pushRows[i]; fprintf(o,"I %.3f %.3f %ld\\n",r.at,r.now/1e6,r.frames); } fclose(o); }
'''
    k='static size_t pipeCycle('; i=s.index(k); i=s.rindex('\n// the server makes cycles',0,i)
    # before push()
    j=s.index('// what has no room is lost. that can only be'); s=s[:j]+'#include <cstdio>\n#include <chrono>'+head+s[j:]
    a='  const size_t begin = written;\n\n  if ( frames > capacity - ( begin - read ) )'
    assert s.count(a)==1; s=s.replace(a,'  { size_t t=pushCount; if(t<(1<<17)){ pushRows[t]={traceNow(),(long long)time.now,(long)frames}; pushCount=t+1; } }\n'+a)
    a='  read = begin;\n\n  return result;'
    assert s.count(a)==1
    s=s.replace(a,'  read = begin;\n  { size_t t=traceCount; if(t<(1<<17)){ traceRows[t]={traceNow(),now,(long long)(any?marks[(newest-1)%256].time:0),(long)frames,(long)end,(long)begin,(long)silent,(long)(end-begin+silent),(long)reserve,(long)limit,(long)latency,came,gap,recent,quiet}; traceCount=t+1; } }\n  return result;')
    open('RtAudio.cpp','w').write(s)
    t=open('tests/streamchain.cpp').read()
    a='    const double input = (double) stamps.inputTime / 1e6, output'; assert t.count(a)==1
    t=t.replace(a,'    { extern double tApart[]; extern int tN; if ( ( apart > 0.1 || apart < -0.1 ) && tN < 3000 ) { tApart[3*tN]=std::chrono::duration<double,std::milli>( Clock::now().time_since_epoch() ).count(); tApart[3*tN+1]=apart; tApart[3*tN+2]=test->seconds()*1e3-test->called[1]*1e3; tN++; } }\n'+a)
    t=t.replace('static const long KEPT','double tApart[9000]; int tN=0; void traceDump();\nstatic const long KEPT',1)
    a='  std::cout << ( failures ? "failed" : "passed" ) << std::endl;'; assert t.count(a)==1
    t=t.replace(a,'  traceDump(); if ( getenv("TRACE") ) { FILE *o=fopen(getenv("TRACE"),"a"); for(int i=0;i<tN;i++) fprintf(o,"A %.3f %.3f\\n",tApart[3*i],tApart[3*i+1]); fclose(o); }\n'+a)
    a='      check( test.played - played > 40000'; assert t.count(a)==1
    t=t.replace(a,'      if ( getenv("TRACE") ) std::cout << "  part ends at " << std::fixed << std::chrono::duration<double,std::milli>( Clock::now().time_since_epoch() ).count() << std::defaultfloat << std::endl;\n'+a)
    open('tests/streamchain.cpp','w').write(t)
else:
    out=open(sys.argv[2]).read()
    if 'FAILED' not in out: sys.exit()
    P=[];I=[];A=[]
    for l in open(sys.argv[3]):
        f=l.split(); v=[float(x) for x in f[1:]]
        {'P':P,'I':I,'A':A}[f[0]].append(v)
    print('TRACE of a failed run; pulls',len(P),'pushes',len(I),'blocks with a wrong time',len(A))
    lines=out.split('\n'); T0=P[0][0]
    for l in lines:
        if 'server ' in l or 'FAILED' in l or 'once more' in l: print('TRACE   '+l.strip()[:330])
        if 'part ends' in l: print('TRACE   part ends at %.1f'%(float(l.split()[-1])-T0))
    # pulls around each wrong block (first 6)
    def rows(t,a,b):
        k=min(range(len(P)),key=lambda i:abs(P[i][0]-t))
        ev=[(p[0],'pull',p) for p in P[max(0,k-a):k+b]]
        lo,hi=ev[0][0]-1,ev[-1][0]+1
        ev+=[(i[0],'PUSH',i) for i in I if lo<=i[0]<=hi]; ev.sort(key=lambda e:e[0])
        for at,k2,v in ev:
            if k2=='pull': print('TRACE    %9.3f pull now %9.3f age %7.3f newest %7.3f n %d wait %d silent %d reserve %d limit %d lat %d came %d missed %d recent %d quiet %d'%(at-T0,v[1]-T0,at-v[1],v[2]-v[1],v[3],v[7],v[6],v[8],v[9],v[10],v[11],v[12],v[13],v[14]))
            else: print('TRACE    %9.3f PUSH now %9.3f age %7.3f n %d'%(at-T0,v[1]-T0,at-v[1],v[2]))
    lastt=-1e9;c=0
    for a in A:
        if a[0]-lastt>50 and c<5: print('TRACE  wrong time %.3f at %.3f'%(a[1],a[0]-T0)); rows(a[0],3,4); c+=1
        lastt=a[0]
    # where what waits changes for good
    c=0
    if 'not more than' in out or 'enough waits' in out:
        for k in range(1,len(P)):
            if (P[k][8]!=P[k-1][8] or P[k][3]!=P[k-1][3]) and c<10:
                print('TRACE  what waits changes %d -> %d'%(P[k-1][7],P[k][7])); rows(P[k][0],2,3); c+=1
