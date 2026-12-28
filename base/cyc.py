# records each push and pull of the buffer, and prints them for a round that starts with less than the reserve
s=open('RtAudio.cpp').read()
def r(a,b,n=1):
    global s
    assert s.count(a)==n,(s.count(a),a); s=s.replace(a,b)
r("// what has no room is lost. that can only be when nobody has taken any for\n","""struct CycRow { char what; long long wall, now; long frames, waiting, left, silent; int came; };
CycRow cycRows[4096]; std::atomic<unsigned> cycCount { 0 };
static void cyc( char what, long long now, long frames, long waiting, long left, long silent, int came )
{ timespec t; clock_gettime( CLOCK_MONOTONIC, &t ); cycRows[cycCount++ % 4096] = { what, t.tv_sec * 1000000000LL + t.tv_nsec, now, frames, waiting, left, silent, came }; }

// what has no room is lost. that can only be when nobody has taken any for
""")
r("  last = frames;\n  written = begin + frames;\n","  last = frames;\n  written = begin + frames;\n  cyc( 'i', time.now, (long) frames, (long) ( written - read ), 0, 0, 0 );\n")
r("    if ( !begun || waiting < frames || ( quiet && left","    const long cycSilent = (long) silent, cycLeft = (long) left; const bool cycBegun = begun;\n    if ( !begun || waiting < frames || ( quiet && left")
r("    // an input that is late is not a change.\n","    cyc( cycBegun ? 'o' : 'O', now, (long) frames, (long) waiting, cycLeft, (long) silent - cycSilent, came );\n    // an input that is late is not a change.\n")
open('RtAudio.cpp','w').write(s)
s=open('tests/pipecycles.cpp').read()
r('int main( int argc','struct CycRow { char what; long long wall, now; long frames, waiting, left, silent; int came; };\nextern CycRow cycRows[4096]; extern std::atomic<unsigned> cycCount;\nint main( int argc')
r("    if ( !force( few ) ) return 1;\n","    if ( !force( few ) ) return 1;\n    cycCount = 0;\n")
r("    const long begun = test.silences;\n","    const long begun = test.silences;\n    const unsigned rows = std::min<unsigned>( cycCount, 4000 );\n    static long most = 0; most = std::max( most, before );\n    std::vector<CycRow> kept( cycRows, cycRows + rows );\n")
r("    if ( test.late ) continue;\n","""    if ( before < most - 60 || test.silences || i == 1 ) {
      std::cout << "ROUND before " << before << " most " << most << " silences " << test.silences << std::endl;
      // near each change of the balance of the two directions, and the first ones
      int shown = 0; long long t0 = kept.empty() ? 0 : kept[0].wall; std::vector<bool> show( kept.size() );
      for ( size_t k=0; k<kept.size(); k++ ) {
        bool odd = k < 40;
        if ( k > 2 && kept[k].what == kept[k-1].what ) odd = true;
        if ( kept[k].silent ) odd = true;
        if ( odd ) for ( size_t m = k > 6 ? k-6 : 0; m < std::min( kept.size(), k+7 ); m++ ) show[m] = true;
      }
      for ( size_t k=0; k<kept.size() && shown<260; k++ ) if ( show[k] ) { shown++; const CycRow &c = kept[k];
        std::cout << "ROW " << k << " " << c.what << " wall " << ( c.wall - t0 ) / 1e6 << " now " << ( c.now - t0 ) / 1e6 << " n " << c.frames << " waits " << c.waiting << " left " << c.left << " silence " << c.silent << " came " << c.came << "\\n"; }
    }
    if ( test.late ) continue;
""")
r("#include <thread>\n","#include <thread>\n#include <vector>\n")
open('tests/pipecycles.cpp','w').write(s)
