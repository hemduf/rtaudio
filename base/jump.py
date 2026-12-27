# probe only: patches tests/streamchain.cpp. argv[1] = count: old | new
import sys
p='tests/streamchain.cpp'; s=open(p).read()
def r(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a)); s=s.replace(a,b)
r("static int pass( void","struct J { double t, d; long server, lat, gone, lost; }; static J jumped_[4096]; static std::atomic<int> jumps_( 0 );\nstatic int pass( void")
r("    test->waited = latency;\n","""    { const double d = test->next > 0 ? ( stamps.inputTime / 1e6 - test->next ) * 48 : 0;
      if ( std::fabs( d ) > 20 && jumps_ < 4096 ) { jumped_[jumps_] = { test->seconds(), d, test->server, latency, test->gone, lost }; jumps_++; } }
    test->waited = latency;
""")
r("""        check( latency >= (long) test.frames - test.gone, "enough waits" );""","""        check( latency >= (long) test.frames - test.gone, "enough waits" );
        const bool bad = latency < (long) test.frames - test.gone;
        for ( int k = std::max( 0, jumps_ - ( bad ? 12 : 0 ) ); k < jumps_; k++ ) std::cout << "  JUMP part " << i << " size " << size << " now " << test.seconds() << ": at " << jumped_[k].t << " by " << jumped_[k].d << " server " << jumped_[k].server << " latency " << jumped_[k].lat << " counted " << jumped_[k].lost << " gone " << jumped_[k].gone << std::endl;""")
if sys.argv[1]=='new':
    r("      if ( i && !setSize( jack, sizes[i-1] ) )","      if ( size < test.server ) test.server = size;\n      if ( i && !setSize( jack, sizes[i-1] ) )")
open(p,'w').write(s)
