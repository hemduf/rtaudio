# one.py <seed>: a program that prints the calls of one random run around the first failure
import sys
seed=sys.argv[1]; t=open('./tests/pipefifo.cpp').read()
def r(a,b):
    global t
    assert t.count(a)==1,(t.count(a),a); t=t.replace(a,b)
r('    if ( shown++ < 3 ) std','    if ( shown == 0 ) { for ( size_t i = trail.size() > 90 ? trail.size() - 90 : 0; i<trail.size(); i++ ) std::cout << trail[i] << std::endl; }\n    if ( shown++ < 3 ) std')
r('  long shown;        // failures\n','  long shown;        // failures\n  std::vector<std::string> trail;\n  void note( const std::string &x ) { trail.push_back( std::to_string( (long) graph ) + "+" + std::to_string( (long) off ) + " " + x ); }\n')
r('    const long frames = count( 0, cycle );\n','    const long frames = count( 0, cycle );\n    note( std::string( later ? "I " : "i " ) + std::to_string( frames ) + " from " + std::to_string( number + 1 ) );\n')
r('    const Fifo::Mark mark = fifo.pull( frames, time( graph + later ) );\n','    const size_t sil = fifo.silent;\n    const Fifo::Mark mark = fifo.pull( frames, time( graph + later ) );\n    note( std::string( later ? "O " : "o " ) + std::to_string( frames ) + " ready " + std::to_string( ready ) + " heard " + std::to_string( heard ) + " limit " + std::to_string( fifo.limit ) + " lat " + std::to_string( (long) fifo.latency ) + " silent " + std::to_string( sil ) + ">" + std::to_string( fifo.silent ) + " filled " + std::to_string( fifo.filled ) + ( quiet ? " q" : "" ) );\n')
r('    const long begin = number + 1;\n    absent = true;\n','    const long begin = number + 1;\n    absent = true;\n    note( "l " + std::to_string( cycle ) + " from " + std::to_string( begin ) );\n')
r('  void missOutput( unsigned int cycle ) { ','  void missOutput( unsigned int cycle ) { note( "x " + std::to_string( cycle ) ); ')
t=t[:t.index('int main( int argc')]+'int main() { testRandom( '+seed+' ); }\n'
open('one.t.cpp','w').write(t)
