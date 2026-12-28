s=open('tests/streamtimes.cpp').read(); a="      const double gap = longestGap( *times, rate );\n"; assert s.count(a)==1
s=s.replace(a,a+"""      { double old = 0; int at = 0, miss = 0, f = -1; double g = 0;
        for ( int i=1; i<COUNT; i++ ) { const double d = ( times->called[i] - times->called[i-1] ) * 1e-9 * rate / times->frames[i-1]; if ( i > COUNT/3 ) old = std::max( old, d ); if ( d > g && f >= 0 ) { g = d; at = i; }
          const bool has = output ? times->stamps[i].hasOutputTime : times->stamps[i].hasInputTime; if ( has && f < 0 ) f = i; if ( !has && f >= 0 ) miss++; }
        std::cout << "SERIES " << ( output && input ? "duplex" : output ? "output" : "input" ) << ( failures > before ? " BAD" : " good" ) << " gap " << gap << " old " << old << " at " << at << " first " << f << " missing " << miss << std::endl; }
""")
open('tests/streamtimes.cpp','w').write(s)
