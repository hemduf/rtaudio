# plants one fault each in RtAudio.cpp; pipefifo must fail
import subprocess,sys,shutil,os,concurrent.futures as cf
s=open('RtAudio.cpp').read()
F={{
'silence: at every block with less than wanted':('refill = quiet && begin + 1 != filled && left','refill = left'),
'silence: only what is missing':('silent += wanted - left;','silent += frames;'),
'silence: one frame early':('waiting + coming < frames ||','waiting + coming <= frames ||'),
'silence: one frame late':('waiting + coming < frames ||','waiting + coming + 1 < frames ||'),
'cut: over one cycle':('limit + 2 * cycle','limit + cycle'),
'cut: over three cycles':('limit + 2 * cycle','limit + 3 * cycle'),
'cut: never':('limit + 2 * cycle','limit + 2000000 * cycle'),
'cut: too little':('        excess = left - wanted;\n','        excess = left - wanted - 1;\n'),
'cut: too much':('        excess = left - wanted;\n','        excess = left - wanted + frames;\n'),
'cut: the limit does not grow with the cycles':('limit = std::max( limit, std::min( wanted, (size_t)std::max<std::ptrdiff_t>( left, 0 ) ) );',''),
'cut: a late input counts twice':('( came ? frames : 0 )','0'),
'latency: with the dips':('(double)std::max( (size_t)left, reserve )','(double)left'),
'time: late inputs are not corrected':('late = late > length / 2 ? late : 0;','late = 0;'),
'cut: longer cycles make the limit larger at once':('limit = std::max( limit, std::min( wanted, (size_t)std::max<std::ptrdiff_t>( left, 0 ) ) );','limit = std::max( limit, wanted );'),
'latency: the reserve only':('(double)std::max( (size_t)left, reserve )','(double)limit'),
'fade: none':('fading = std::min( fade, frames );','fading = 0;'),
'fade: one way':('quiet = silence;','quiet = silence; if ( !quiet ) fading = 0;'),
'full: the old frames stay':('begin = written;\n    begun = false;','begin = begin;'),
'reserve: not the size asked for':('cycle = std::max( usual, std::max<size_t>( frames, last ) )','cycle = std::max<size_t>( frames, last )'),

'loss: not sure':('const bool sure = late || ( i + 2 <= newest && marks[( i + 1 ) % 256].time < now );','const bool sure = true;'),
'loss: one input is enough':('i + 2 <= newest && marks[( i + 1 ) % 256].time < now','i + 1 <= newest'),
'loss: the last cycle is not over':('( i + 2 <= newest && marks[( i + 1 ) % 256].time < now )','i + 2 <= newest'),
'loss: a late input is not taken off':('      late++; // this one','      // this one'),
'loss: the late input is taken off, but nothing is sure':('const bool sure = late || (','const bool sure = ('),
'loss: the certain part waits, too':('gap = sure ? here.all : here.sure;','gap = sure ? here.all : 0;'),
'loss: filled twice':('const size_t had = mark.frame + 1 == filled ? given : 0,','const size_t had = 0,'),
'loss: never filled':('    if ( gap > had )\n','    if ( false )\n'),
'loss: no limit':('std::min( holes[--count].gap, room )','holes[--count].gap'),
'loss: the limit is not used up':('        room -= gap;\n',''),
'loss: the reserve is filled again too':('quiet && begin + 1 != filled &&','quiet &&'),
'loss: refill does not know what comes':('left + (std::ptrdiff_t)lost <','left <'),
'loss: absent inputs are not in the latency':('lost += missing( marks[( newest - 1 ) % 256].time, last, now, 0 ).all;',''),
'loss: the reported latency goes down':('left += std::min( lost, room );',''),
'loss: silence at the wrong place':('( count ? holes[count - 1].frame : end ) - begin','end - begin'),
'loss: one frame too much':('        silent += gap;\n','        silent += gap + 1;\n'),
'loss: longer cycles do not know what comes':('waiting + coming < frames','waiting < frames'),
'loss: a late output is not put back':('for ( size_t k = turns; now && k > 0','for ( size_t k = turns; false && k > 0'),
'loss: only one late output is put back':('    latest = output.time - (long long)( output.frame * 0.5e9 / rate );','    latest = now;'),
'loss: a late output has an exact time, below':('std::max( (double)length - 0.5 * output.frame, 0.25 * length )','(double)length - 0.01 * output.frame'),
'loss: a late output has an exact time, above':('output.time + (long long)( output.frame * 0.25e9 / rate ) < before','output.time < before'),
'loss: a short cycle in a long input':('std::max( (double)length - 0.5 * output.frame, 0.25 * length )','( (double)length - 0.5 * output.frame )'),
'loss: outputs with other cycles':('if ( !none.all || 2 * jump < (double)none.all )','if ( !none.all )'),
'loss: a late input whose output did not run':('late -= late && 2 * jump > (double)length ? 1 : 0;',';'),
'loss: inputs without a time':('if ( !mark.time || !before.time )','if ( false )'),
'ring: 20 marks':('i > 1 && i + 200 > newest','i > 1 && i + 20 > newest'),
'ring: 20 outputs':('for ( size_t k = turns; k > 0 && k + 200 > turns; k-- )','for ( size_t k = turns; k > 0 && k + 20 > turns; k-- )'),
}
def one(x):
    i,(n,(a,b))=x
    if s.count(a)!=1: return n,'NOT UNIQUE %d'%s.count(a)
    d='pl%d'%i; os.makedirs(d+'/tests'); open(d+'/RtAudio.cpp','w').write(s.replace(a,b)); shutil.copy('RtAudio.h',d); shutil.copy('tests/pipefifo.cpp',d+'/tests')
    c=subprocess.run('g++ -O1 %s %s/tests/pipefifo.cpp -o %s/f %s'%(sys.argv[1],d,d,sys.argv[2]),shell=True,capture_output=True,text=True)
    if c.returncode: return n,'COMPILE '+c.stderr[-300:]
    r=subprocess.run(['./%s/f'%d],capture_output=True,text=True); l=[x for x in r.stdout.splitlines() if x.startswith('FAILED:')]
    return n,('caught %d '%len(l)+(l[0][:110] if l else '')) if r.returncode else 'MISSED'
with cf.ThreadPoolExecutor(4) as e:
    for n,r in e.map(one,enumerate(F.items())): print('RESULT',n,'::',r,flush=True)
