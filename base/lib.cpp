// as in RtAudio.cpp on master: written before the callback, and read by the functions that it calls
static thread_local bool inAudioCallback = false;
extern "C" __attribute__((visibility("default"),noinline)) bool inside() { return inAudioCallback; }
bool ( *volatile function )() = inside;
extern "C" __attribute__((visibility("default"))) void callback() { inAudioCallback = true; if ( !function() ) __builtin_trap(); inAudioCallback = false; }
