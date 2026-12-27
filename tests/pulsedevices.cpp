/******************************************/
/*
  pulsedevices.cpp

  Checks the list of the PulseAudio devices, without a
  server: the functions below stand in front of those of
  the PulseAudio library. Two equal sound cards have the
  same description, a device can have none, and the
  server can end while it gives the list. For Linux,
  where a program comes before the libraries.
*/
/******************************************/

#include "RtAudio.h"

#include <pulse/pulseaudio.h>

#include <algorithm>
#include <iostream>
#include <string>
#include <vector>

static int failures = 0;

#define CHECK( ... ) check( ( __VA_ARGS__ ), #__VA_ARGS__, __LINE__ )

static void check( bool ok, const char *text, int line )
{
  if ( ok ) return;
  failures++;
  std::cout << "FAILED, line " << line << ": " << text << std::endl;
}

static const uint32_t NONE = PA_INVALID_INDEX;

struct Node {
  const char *name, *description;
  uint32_t index, card, monitorOf;
  uint8_t channels;
};

static std::vector<Node> sinks, sources;
static std::string defaultSink, defaultSource;
static const char *property = NULL; // what PipeWire has as a property of all of them

// How it ends: the connection breaks before the list or after the sinks, the
// server gives an error for the sinks or the sources, or the connection has
// broken when the library is asked.
enum End { NEVER, BEFORE, AFTER_SINKS, NO_SINKS, NO_SOURCES, NO_OPERATION };
static End ending = NEVER;

static pa_context_state_t state;
static pa_context_notify_cb_t stateCallback;
static void *stateData;
static pa_sink_info_cb_t sinkCallback;
static pa_source_info_cb_t sourceCallback;
static pa_server_info_cb_t serverCallback;
static void *listData;
static int result, contexts = 0, loops = 0;
static bool quit;
static pa_context_flags_t connectFlags;
static bool refuses = false; // each connection

static void quitLoop( pa_mainloop_api *, int value ) { quit = true; result = value; }
static pa_mainloop_api api;
static int something;

template <typename Info, typename Callback>
static void giveList( const std::vector<Node> &nodes, bool ends, Callback callback, void ( *set )( Info &, const Node & ) )
{
  pa_context *context = reinterpret_cast<pa_context *>( &something );
  for ( size_t i=0; i<nodes.size(); i++ ) {
    if ( ends && i > 0 ) break;
    Info info = Info();
    info.name = nodes[i].name;
    info.description = nodes[i].description;
    info.index = nodes[i].index;
    info.card = nodes[i].card;
    info.sample_spec.channels = nodes[i].channels;
    info.sample_spec.rate = 48000;
    set( info, nodes[i] );
    info.proplist = pa_proplist_new();
    if ( property ) pa_proplist_sets( info.proplist, PA_PROP_DEVICE_DESCRIPTION, property );
    else if ( nodes[i].description ) pa_proplist_sets( info.proplist, PA_PROP_DEVICE_DESCRIPTION, nodes[i].description );
    callback( context, &info, 0, listData );
    pa_proplist_free( info.proplist );
  }
  callback( context, NULL, ends ? -1 : 1, listData );
}
static void setSink( pa_sink_info &, const Node & ) {}
static void setSource( pa_source_info &info, const Node &node ) { info.monitor_of_sink = node.monitorOf; }

extern "C" {

pa_mainloop *pa_mainloop_new( void ) { loops++; quit = false; return reinterpret_cast<pa_mainloop *>( &something ); }
void pa_mainloop_free( pa_mainloop * ) { loops--; }
pa_mainloop_api *pa_mainloop_get_api( pa_mainloop * ) { api.quit = quitLoop; return &api; }
pa_context *pa_context_new_with_proplist( pa_mainloop_api *, const char *, const pa_proplist * ) { contexts++; return reinterpret_cast<pa_context *>( &something ); }
// This is the one of a stream.
pa_context *pa_context_new( pa_mainloop_api *, const char * ) { contexts++; return reinterpret_cast<pa_context *>( &something ); }
void pa_context_disconnect( pa_context * ) {}
void pa_context_unref( pa_context * ) { contexts--; }
void pa_context_set_state_callback( pa_context *, pa_context_notify_cb_t callback, void *data ) { stateCallback = callback; stateData = data; }
int pa_context_connect( pa_context *, const char *, pa_context_flags_t flags, const pa_spawn_api * ) { connectFlags = flags; return refuses ? -1 : 0; }
pa_context_state_t pa_context_get_state( const pa_context * ) { return state; }
int pa_context_errno( const pa_context * ) { return PA_ERR_CONNECTIONTERMINATED; }
void pa_operation_unref( pa_operation * ) {}

pa_operation *pa_context_get_server_info( pa_context *, pa_server_info_cb_t callback, void *data )
{
  serverCallback = callback;
  listData = data;
  return reinterpret_cast<pa_operation *>( &something );
}
pa_operation *pa_context_get_sink_info_list( pa_context *, pa_sink_info_cb_t callback, void * )
{
  sinkCallback = callback;
  return ending == NO_OPERATION ? NULL : reinterpret_cast<pa_operation *>( &something );
}
pa_operation *pa_context_get_source_info_list( pa_context *, pa_source_info_cb_t callback, void * )
{
  sourceCallback = callback;
  return ending == NO_OPERATION ? NULL : reinterpret_cast<pa_operation *>( &something );
}

int pa_mainloop_run( pa_mainloop *, int *value )
{
  pa_context *context = reinterpret_cast<pa_context *>( &something );
  serverCallback = NULL;
  sinkCallback = NULL;
  sourceCallback = NULL;
  state = ending == BEFORE ? PA_CONTEXT_FAILED : PA_CONTEXT_READY;
  stateCallback( context, stateData );
  if ( !quit && serverCallback ) {
    pa_server_info info = pa_server_info();
    info.default_sink_name = defaultSink.c_str();
    info.default_source_name = defaultSource.c_str();
    serverCallback( context, &info, listData );
  }
  if ( !quit && ending != NO_OPERATION ) giveList<pa_sink_info>( sinks, ending == NO_SINKS, sinkCallback, setSink );
  // The library forgets all that waits when the connection breaks.
  if ( !quit && ending == AFTER_SINKS ) {
    state = PA_CONTEXT_FAILED;
    stateCallback( context, stateData );
  }
  if ( !quit && ending != NO_OPERATION ) giveList<pa_source_info>( sources, ending == NO_SOURCES, sourceCallback, setSource );
  CHECK( quit ); // otherwise the real function would never return
  *value = result;
  return 0;
}

} // extern "C"

static int warnings = 0, errors = 0;
static void onError( RtAudioErrorType type, const std::string & )
{
  if ( type == RTAUDIO_WARNING ) warnings++;
  else errors++;
}

struct Expected {
  std::string name, uid;
  unsigned int outputs, inputs;
  bool defaultOutput, defaultInput;
};

// Returns the IDs in the order of the list that is expected.
static std::vector<unsigned int> checkList( RtAudio &audio, const std::vector<Expected> &expected, int line )
{
  const int before = failures;
  std::vector<unsigned int> ids = audio.getDeviceIds(), result( expected.size(), 0 );
  CHECK( ids.size() == expected.size() );
  for ( size_t i=0; i<expected.size(); i++ ) {
    int found = 0;
    for ( unsigned int id : ids ) {
      const RtAudio::DeviceInfo info = audio.getDeviceInfo( id );
      if ( info.uid != expected[i].uid ) continue;
      found++;
      result[i] = id;
      CHECK( info.name == expected[i].name );
      CHECK( info.outputChannels == expected[i].outputs );
      CHECK( info.inputChannels == expected[i].inputs );
      CHECK( info.duplexChannels == std::min( expected[i].outputs, expected[i].inputs ) );
      CHECK( info.isDefaultOutput == expected[i].defaultOutput );
      CHECK( info.isDefaultInput == expected[i].defaultInput );
    }
    CHECK( found == 1 );
  }
  if ( failures > before ) std::cout << "  in the list of line " << line << std::endl;
  return result;
}
#define LIST( audio, ... ) checkList( audio, std::vector<Expected> __VA_ARGS__, __LINE__ )

static int noCallback( void *, void *, unsigned int, double, RtAudioStreamStatus, void * ) { return 0; }

int main( void )
{
  // One card with two directions is one device, and its monitor another one.
  sinks = { { "out.a", "Card", 1, 7, NONE, 2 } };
  sources = { { "out.a.monitor", "Monitor of Card", 1, 7, 1, 2 }, { "in.a", "Card", 2, 7, NONE, 1 } };
  defaultSink = "out.a";
  defaultSource = "in.a";
  {
    RtAudio audio( RtAudio::LINUX_PULSE, onError );
    LIST( audio, { { "Card", "out.a", 2, 1, true, true }, { "Monitor of Card", "out.a.monitor", 0, 2, false, false } } );
  }

  // Two equal cards, in each order of their inputs, and one of them goes.
  for ( int order=0; order<2; order++ ) {
    RtAudio audio( RtAudio::LINUX_PULSE, onError );
    const Node outA = { "out.a", "USB Audio", 1, 7, NONE, 2 }, outB = { "out.b", "USB Audio", 2, 8, NONE, 6 };
    const Node inA = { "in.a", "USB Audio", 3, 7, NONE, 1 }, inB = { "in.b", "USB Audio", 4, 8, NONE, 4 };
    sinks = { outA, outB };
    sources = order ? std::vector<Node> { inB, inA } : std::vector<Node> { inA, inB };
    defaultSink = "out.b";
    defaultSource = "in.a";
    std::vector<unsigned int> ids = LIST( audio, { { "USB Audio", "out.a", 2, 1, false, true }, { "USB Audio", "out.b", 6, 4, true, false } } );
    CHECK( ids[0] != ids[1] );
    CHECK( LIST( audio, { { "USB Audio", "out.a", 2, 1, false, true }, { "USB Audio", "out.b", 6, 4, true, false } } ) == ids );

    sinks = { outB };
    sources = { inB };
    defaultSource = "in.b";
    CHECK( LIST( audio, { { "USB Audio", "out.b", 6, 4, true, true } } )[0] == ids[1] );

    // It comes back, and only its output works.
    sinks = { outB, outA };
    const std::vector<unsigned int> again = LIST( audio, { { "USB Audio", "out.a", 2, 0, false, false }, { "USB Audio", "out.b", 6, 4, true, true } } );
    CHECK( again[1] == ids[1] && again[0] != ids[1] );
  }

  // The input of one card is not the input of the other one.
  sinks = { { "out.a", "USB Audio", 1, 7, NONE, 2 } };
  sources = { { "in.b", "USB Audio", 4, 8, NONE, 4 } };
  defaultSink = defaultSource = "";
  {
    RtAudio audio( RtAudio::LINUX_PULSE, onError );
    LIST( audio, { { "USB Audio", "out.a", 2, 0, false, false }, { "USB Audio", "in.b", 0, 4, false, false } } );
  }

  // It gets its output, loses it again, and stays the same device.
  sinks.clear();
  sources = { { "in.a", "USB Audio", 1, 7, NONE, 1 } };
  {
    RtAudio audio( RtAudio::LINUX_PULSE, onError );
    const std::vector<unsigned int> ids = LIST( audio, { { "USB Audio", "in.a", 0, 1, false, false } } );
    sinks = { { "out.a", "USB Audio", 1, 7, NONE, 2 } };
    CHECK( LIST( audio, { { "USB Audio", "out.a", 2, 1, false, false } } ) == ids );
    sinks.clear();
    CHECK( LIST( audio, { { "USB Audio", "in.a", 0, 1, false, false } } ) == ids );
  }

  // Two equal devices without a card: nobody knows which input belongs to
  // which output.
  sinks = { { "out.a", "USB Audio", 1, NONE, NONE, 2 }, { "out.b", "USB Audio", 2, NONE, NONE, 2 } };
  sources = { { "in.b", "USB Audio", 1, NONE, NONE, 1 }, { "in.a", "USB Audio", 2, NONE, NONE, 1 } };
  {
    RtAudio audio( RtAudio::LINUX_PULSE, onError );
    LIST( audio, { { "USB Audio", "out.a", 2, 0, false, false }, { "USB Audio", "out.b", 2, 0, false, false },
                   { "USB Audio", "in.a", 0, 1, false, false }, { "USB Audio", "in.b", 0, 1, false, false } } );
  }

  // PipeWire lets two devices have the same name. A stream reaches the first.
  sinks = { { "null-sink", "First", 1, NONE, NONE, 2 }, { "null-sink", "Second", 2, NONE, NONE, 4 } };
  sources = { { "null-sink.monitor", "Monitor of First", 1, NONE, 1, 2 }, { "null-sink.monitor", "Monitor of Second", 2, NONE, 2, 4 } };
  {
    RtAudio audio( RtAudio::LINUX_PULSE, onError );
    const std::vector<unsigned int> ids = LIST( audio, { { "First", "null-sink", 2, 0, false, false }, { "Monitor of First", "null-sink.monitor", 0, 2, false, false } } );
    CHECK( LIST( audio, { { "First", "null-sink", 2, 0, false, false }, { "Monitor of First", "null-sink.monitor", 0, 2, false, false } } ) == ids );
  }

  // The monitor of a sink is not its input, whatever its description. Devices
  // without a card.
  sinks = { { "virtual", "Virtual", 1, NONE, NONE, 2 }, { "other", "Other", 2, NONE, NONE, 2 } };
  sources = { { "virtual.monitor", "Virtual", 1, NONE, 1, 2 }, { "other.monitor", "Other", 2, NONE, 2, 2 }, { "other.input", "Other", 3, NONE, NONE, 1 } };
  {
    RtAudio audio( RtAudio::LINUX_PULSE, onError );
    LIST( audio, { { "Virtual", "virtual", 2, 0, false, false }, { "Virtual", "virtual.monitor", 0, 2, false, false },
                   { "Other", "other", 2, 1, false, false }, { "Other", "other.monitor", 0, 2, false, false } } );
  }

  // The outputs of one card with PipeWire: each has a description of its own,
  // and the property is the one of the card.
  sinks = { { "card.speakers", "Card Speakers", 1, 7, NONE, 2 }, { "card.hdmi", "Card HDMI", 2, 7, NONE, 8 } };
  sources = { { "card.speakers.monitor", "Monitor of Card Speakers", 1, 7, 1, 2 }, { "card.hdmi.monitor", "Monitor of Card HDMI", 2, 7, 2, 8 },
              { "card.mic", "Card Microphone", 3, 7, NONE, 1 } };
  property = "Card";
  {
    RtAudio audio( RtAudio::LINUX_PULSE, onError );
    LIST( audio, { { "Card Speakers", "card.speakers", 2, 0, false, false }, { "Card HDMI", "card.hdmi", 8, 0, false, false },
                   { "Monitor of Card Speakers", "card.speakers.monitor", 0, 2, false, false }, { "Monitor of Card HDMI", "card.hdmi.monitor", 0, 8, false, false },
                   { "Card Microphone", "card.mic", 0, 1, false, false } } );
  }
  property = NULL;
  CHECK( warnings == 0 );

  // The server does not give a description.
  sinks = { { "bare.sink", NULL, 1, NONE, NONE, 2 } };
  sources = { { "bare.source", NULL, 2, NONE, NONE, 1 } };
  {
    RtAudio audio( RtAudio::LINUX_PULSE, onError );
    LIST( audio, { { "bare.sink", "bare.sink", 2, 0, false, false }, { "bare.source", "bare.source", 0, 1, false, false } } );
  }

  // The server ends. There are no devices then, and also not those from before.
  sinks = { { "out.a", "A", 1, 7, NONE, 2 }, { "out.b", "B", 2, 8, NONE, 2 } };
  sources = { { "in.a", "A", 3, 7, NONE, 1 }, { "in.b", "B", 4, 8, NONE, 1 } };
  for ( End when : { BEFORE, AFTER_SINKS, NO_SINKS, NO_SOURCES, NO_OPERATION } ) {
    RtAudio audio( RtAudio::LINUX_PULSE, onError );
    std::vector<unsigned int> before;
    for ( int known=0; known<2; known++ ) {
      ending = when;
      warnings = 0;
      CHECK( audio.getDeviceIds().empty() );
      CHECK( warnings == 1 );
      ending = NEVER;
      // They are there again, with new IDs.
      const std::vector<unsigned int> now = LIST( audio, { { "A", "out.a", 2, 1, false, false }, { "B", "out.b", 2, 1, false, false } } );
      for ( unsigned int id : before ) CHECK( id != now[0] && id != now[1] );
      before = now;
    }
  }

  // A plug-in must not start a server.
  {
    RtAudio audio( RtAudio::LINUX_PULSE, onError ), quiet( RtAudio::LINUX_PULSE, onError, RTAUDIO_NO_GLOBAL_CHANGES );
    CHECK( audio.getDeviceIds().size() == 2 && connectFlags == PA_CONTEXT_NOFLAGS );
    CHECK( quiet.getDeviceIds().size() == 2 && connectFlags == PA_CONTEXT_NOAUTOSPAWN );
    // Neither must a stream. The connections end there.
    const int before = errors;
    for ( RtAudio *one : { &audio, &quiet } ) {
      const unsigned int device = one->getDeviceIds().at( 0 );
      refuses = true;
      for ( int input=0; input<2; input++ ) {
        RtAudio::StreamParameters parameters;
        parameters.deviceId = device;
        parameters.nChannels = 1;
        unsigned int frames = 256;
        connectFlags = PA_CONTEXT_NOFAIL;
        CHECK( one->openStream( input ? NULL : &parameters, input ? &parameters : NULL, RTAUDIO_FLOAT32, 48000, &frames, noCallback ) != RTAUDIO_NO_ERROR );
        CHECK( connectFlags == ( one == &quiet ? PA_CONTEXT_NOAUTOSPAWN : PA_CONTEXT_NOFLAGS ) );
      }
      refuses = false;
    }
    CHECK( errors == before + 4 );
    errors = before;
  }

  CHECK( errors == 0 );
  CHECK( contexts == 0 && loops == 0 );
  std::cout << ( failures ? "pulsedevices: FAILED" : "pulsedevices: passed" ) << std::endl;
  return failures ? 1 : 0;
}
