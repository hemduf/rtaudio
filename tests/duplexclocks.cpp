/******************************************/
/*
  duplexclocks.cpp

  Tests a duplex stream whose input and output have
  clocks that differ. Now and then the sound has a gap
  then. The callback must get a status for each one, and
  between two gaps the sound must be whole. With dmix, the
  old sound and the new one can be heard together in a gap.

  duplexclocks.sh makes the devices, and starts this.

  usage: duplexclocks <api> <output> <input> <ppm> <source> <sink> [seconds] [frames] [stall ms]
    api = the name of an API, as from audioprobe
    output, input = the names of the devices (the "uid")
    ppm = how much faster the clock of the input is
    source = a command that gives the input the sound
      from its standard input: 48000 Hz, two channels,
      integers of 32 bits. With PulseAudio, it gets the
      sound at the speed of the input.
    sink = a command that writes what the output plays
      to its standard output
    seconds = the length of the stream (default = 40)
    frames = the size of the buffer (default = 256)
    stall ms = one callback in each 5 seconds takes so
      long (default = 0)

  With COREPIPE_GAPS, see corepipe.cpp: a gap that
  this tool has made needs no status.
*/
/******************************************/

#include "RtAudio.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

typedef std::chrono::steady_clock Clock;

static const unsigned int RATE = 48000;
static const long NEAR = RATE / 2;
static Clock::time_point begin;
static double now() { return std::chrono::duration<double>( Clock::now() - begin ).count(); }

static std::atomic<bool> heardAll( false ), closed( false );

// Each frame of the sound has its number, and zero is silence.
struct Report { double time; long number; RtAudioStreamStatus status; };
struct Gap { double first, last; long before, after, breaks, silence, lost; };

struct Test {
  std::vector<Report> reports;
  long number; // the last one of the input
  int stall;   // milliseconds
  double nextStall;
  Test() : number( 0 ), stall( 0 ), nextStall( 5 ) { reports.reserve( 100000 ); }
};

static int copy( void *output, void *input, unsigned int frames, double, RtAudioStreamStatus status, void *data )
{
  Test *test = static_cast<Test *>( data );
  const int *in = static_cast<int *>( input );
  const double time = now();
  if ( in[2*frames-2] ) test->number = in[2*frames-2];
  if ( status && test->reports.size() < test->reports.capacity() ) test->reports.push_back( Report{ time, test->number, status } );
  std::copy( in, in + 2 * frames, static_cast<int *>( output ) );
  if ( test->stall && time > test->nextStall ) {
    test->nextStall += 5;
    std::this_thread::sleep_for( std::chrono::milliseconds( test->stall ) );
  }
  return 0;
}

static void play( FILE *pipe, double rate ) // or zero, if the other end has a clock
{
  int number = 0;
  std::vector<int> samples( 2 * 480 );
  while ( !closed ) {
    for ( size_t i = 0; i < samples.size(); i += 2 ) samples[i] = samples[i+1] = ++number;
    if ( fwrite( samples.data(), 8, 480, pipe ) != 480 || fflush( pipe ) != 0 ) return;
    if ( rate > 0 ) std::this_thread::sleep_until( begin + std::chrono::duration_cast<Clock::duration>( std::chrono::duration<double>( number / rate ) ) );
  }
}

static void hear( FILE *pipe, std::vector<Gap> *gaps, long *heard, long *first )
{
  long before = 0; // the last number
  bool silent = false;
  std::vector<int> samples( 2 * 480 );
  while ( !heardAll && fread( samples.data(), 8, 480, pipe ) == 480 ) {
    const double time = now();
    for ( size_t i = 0; i < samples.size(); i += 2 ) {
      const long number = samples[i];
      if ( before == 0 && number == 0 ) continue; // the sound has not begun
      if ( before == 0 ) *first = number;
      if ( before && number != before + 1 ) {
        // What follows within a quarter of a second is the same gap.
        if ( !silent && ( gaps->empty() || time - gaps->back().last > 0.25 ) ) gaps->push_back( Gap{ time, time, before, before, 0, 0, 0 } );
        Gap &gap = gaps->back();
        gap.last = time;
        if ( !silent ) gap.breaks++;
        if ( number == 0 ) gap.silence++;
        else {
          gap.lost += number - before - 1;
          gap.after = std::max( gap.after, number );
        }
      }
      silent = number == 0;
      if ( silent ) continue;
      before = number;
      ( *heard )++;
    }
  }
}

static bool belongs( const Report &report, const Gap &gap )
{
  return report.number > gap.before - NEAR && report.number < gap.after + NEAR;
}

int main( int argc, char *argv[] )
{
  if ( argc < 7 ) {
    std::cout << "usage: duplexclocks <api> <output> <input> <ppm> <source> <sink> [seconds] [frames] [stall ms]" << std::endl;
    return 2;
  }
  const RtAudio::Api api = RtAudio::getCompiledApiByName( argv[1] );
  const bool alsa = api == RtAudio::LINUX_ALSA, core = api == RtAudio::MACOSX_CORE;
  const double ppm = atof( argv[4] );
  const int seconds = argc > 7 ? atoi( argv[7] ) : 40;
  const unsigned int wanted = argc > 8 ? atoi( argv[8] ) : 256;
  Test test;
  test.stall = argc > 9 ? atoi( argv[9] ) : 0;

  signal( SIGPIPE, SIG_IGN );
  FILE *source = popen( argv[5], "w" ), *sink = popen( argv[6], "r" );
  if ( !source || !sink ) return 2;
  std::vector<Gap> gaps;
  long heard = 0, first = 0;
  int warnings = 0;
  long latency = 0;
  bool open = false;
  begin = Clock::now();
  std::thread player( play, source, alsa || core ? 0 : RATE * ( 1 + ppm * 1e-6 ) ), hearer( hear, sink, &gaps, &heard, &first );
  {
    RtAudio audio( api, [&]( RtAudioErrorType, const std::string &text ) { warnings++; std::cout << "  " << text << std::endl; } );
    RtAudio::StreamParameters ends[2];
    for ( unsigned int id : audio.getDeviceIds() )
      for ( int i=0; i<2; i++ )
        if ( audio.getDeviceInfo( id ).uid == argv[2+i] ) ends[i].deviceId = id;
    ends[0].nChannels = ends[1].nChannels = 2;
    unsigned int frames = wanted;
    open = ends[0].deviceId && ends[1].deviceId &&
           audio.openStream( &ends[0], &ends[1], RTAUDIO_SINT32, RATE, &frames, copy, &test ) == RTAUDIO_NO_ERROR &&
           frames == wanted && audio.startStream() == RTAUDIO_NO_ERROR;
    if ( open )
      for ( int i=0; i<seconds; i++ ) {
        std::this_thread::sleep_for( std::chrono::seconds( 1 ) );
        latency = std::max( latency, audio.getStreamLatency() );
      }
    heardAll = true; // the end of the sound is not a gap
    hearer.join();
    if ( audio.isStreamOpen() ) audio.closeStream();
  }
  closed = true; // a stream without input might not end
  player.join();
  pclose( source );
  pclose( sink );
  if ( !open ) { std::cout << "the stream cannot be opened" << std::endl; return 2; }

  std::vector<double> others; // the gaps of the tools
  if ( const char *name = getenv( "COREPIPE_GAPS" ) ) {
    std::ifstream file( name );
    for ( double time; file >> time; ) others.push_back( time - std::chrono::duration<double>( begin.time_since_epoch() ).count() );
  }

  long breaks = 0, silence = 0;
  int untold = 0, alone = 0, foreign = 0;
  double longest = 0;
  bool tooLong = false;
  for ( const Gap &gap : gaps ) {
    // Silence is an output that came too late, and if some of the sound is
    // missing, input was lost. With ALSA the output that came too late is
    // missing as well.
    int reports = 0;
    RtAudioStreamStatus status = 0, wanted = 0;
    if ( gap.silence > 0 ) wanted |= RTAUDIO_OUTPUT_UNDERFLOW;
    if ( gap.lost > 0 && ( gap.silence == 0 || !alsa ) ) wanted |= RTAUDIO_INPUT_OVERFLOW;
    for ( const Report &report : test.reports ) {
      if ( !belongs( report, gap ) ) continue;
      reports++;
      status |= report.status;
    }
    // The sound is heard some time after the tool that plays it.
    const bool other = std::any_of( others.begin(), others.end(), [&]( double time ) { return time > gap.first - 0.5 && time < gap.last + 0.1; } );
    const bool told = reports > 0 && ( status & wanted ) == wanted;
    if ( !told ) ( other ? foreign : untold )++;
    longest = std::max( longest, gap.last - gap.first );
    // A gap of the clocks can come just before the one that this test makes
    // itself. hear() takes them for one within a quarter of a second.
    if ( gap.last - gap.first >= ( gap.breaks > 1 ? 0.25 + std::max( 0.25, test.stall / 1000. + 0.1 ) : 0.5 ) ) tooLong = true;
    breaks += gap.breaks;
    silence += gap.silence;
    if ( !told || gaps.size() <= 12 || &gap - &gaps[0] < 6 )
      std::cout << "  " << gap.first << " to " << gap.last << " s: " << gap.breaks << " breaks, " << gap.silence << " frames of silence, " << gap.lost << " lost, " << reports << " reports" << ( told ? "" : other ? ", from the tool" : ", NOT TOLD" ) << std::endl;
  }
  for ( const Report &report : test.reports ) {
    bool found = false;
    for ( const Gap &gap : gaps ) found = found || belongs( report, gap );
    // At the start and at the end the sound is perhaps not heard.
    if ( found || report.time < 2 || report.number < first + NEAR || report.time > seconds - 3 ) continue;
    if ( ++alone <= 6 ) std::cout << "  " << report.time << " s: report " << report.status << " without a gap" << std::endl;
  }

  std::cout << ppm << " ppm, " << seconds << " s, " << wanted << " frames, " << argv[2] << ", " << argv[3] << ": " << gaps.size() << " gaps, " << breaks << " breaks, "
            << silence << " frames of silence, up to " << longest << " s; " << untold << " gaps without a report, " << test.reports.size() << " reports, " << alone << " without a gap; "
            << test.number << " frames of input, " << heard << " heard, latency up to " << latency << ", " << warnings << " warnings";
  if ( !others.empty() ) std::cout << "; " << others.size() << " gaps from the tools, " << foreign << " of them without a report";
  bool good = heard > ( seconds - 4 ) * 0.9 * RATE && untold == 0 && alone == 0 && !tooLong;
  if ( alsa || core ) {
    // The time in which the clocks use up one buffer, or with ALSA the room of
    // five. The timer of snd-aloop has 4 ms, and takes half of that from it on
    // average.
    const double each = ppm == 0 ? 1e9 : ( core ? wanted : wanted * ( ppm < 0 ? 1 : 5 ) - 0.002 * RATE ) / ( std::abs( ppm ) * 1e-6 * RATE );
    if ( ppm != 0 ) std::cout << "; by the clocks a gap each " << each << " s";
    if ( gaps.size() > 1 ) std::cout << ", measured " << ( gaps.back().first - gaps.front().first ) / ( gaps.size() - 1 ) << " s";
    good = good && gaps.size() <= others.size() + seconds / each * 1.2 + 1 + ( test.stall ? seconds / 5 : 0 );
  }
  std::cout << std::endl << ( good ? "passed" : "FAILED" ) << std::endl;
  return good ? 0 : 1;
}
