/************************************************************************/
/*! \class RtAudio
    \brief Realtime audio i/o C++ classes.

    RtAudio provides a common API (Application Programming Interface)
    for realtime audio input/output across Linux (native ALSA, Jack,
    and OSS), Macintosh OS X (CoreAudio and Jack), and Windows
    (DirectSound, ASIO and WASAPI) operating systems.

    RtAudio GitHub site: https://github.com/thestk/rtaudio
    RtAudio WWW site: http://www.music.mcgill.ca/~gary/rtaudio/

    RtAudio: realtime audio i/o C++ classes
    Copyright (c) 2001-2023 Gary P. Scavone

    Permission is hereby granted, free of charge, to any person
    obtaining a copy of this software and associated documentation files
    (the "Software"), to deal in the Software without restriction,
    including without limitation the rights to use, copy, modify, merge,
    publish, distribute, sublicense, and/or sell copies of the Software,
    and to permit persons to whom the Software is furnished to do so,
    subject to the following conditions:

    The above copyright notice and this permission notice shall be
    included in all copies or substantial portions of the Software.

    Any person wishing to distribute modifications to the Software is
    asked to send the modifications to the original developer so that
    they can be incorporated into the canonical version.  This is,
    however, not a binding provision of this license.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
    EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
    MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
    IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR
    ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
    CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
    WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
*/
/************************************************************************/

// RtAudio: Version 6.0.1

#include "RtAudio.h"
#include <iostream>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <climits>
#include <cmath>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <locale>
#include <mutex>
#include <system_error>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#endif

using namespace rt::audio;

// Static variable definitions.
const unsigned int RtApi::MAX_SAMPLE_RATES = 14;
const unsigned int RtApi::SAMPLE_RATES[] = {
  4000, 5512, 8000, 9600, 11025, 16000, 22050,
  32000, 44100, 48000, 88200, 96000, 176400, 192000
};

template<typename T> inline
std::string convertCharPointerToStdString(const T *text);

template<> inline
std::string convertCharPointerToStdString(const char *text)
{
  return text;
}

template<> inline
std::string convertCharPointerToStdString(const wchar_t* text)
{
  if (!text)
    return std::string();
#if defined(_MSC_VER)
  const int wchars = (int)wcslen(text);
  // how many characters are required after conversion?
  const int nchars = WideCharToMultiByte(CP_UTF8, 0, text, wchars, 0, 0, 0, 0);
  if (!nchars)
    return std::string();
  // create buffer
  std::string nret(nchars, 0);
  // do the conversion
  WideCharToMultiByte(CP_UTF8, 0, text, wchars, &nret[0], nchars, 0, 0);
  return nret;
#else
  std::string result;
  // MB_LEN_MAX is a compile-time bound on MB_CUR_MAX.
  char dest[MB_LEN_MAX];
  // get number of wide characters in text
  const size_t length = wcslen(text);
  for (size_t i = 0; i < length; i++) {
    // get number of converted bytes
    const int bytes = wctomb(dest, text[i]);
    // protect against buffer overflow from conversion errors,
    // or if the buffer is full and therefore not null-terminated
    for (int j = 0; j < bytes; j++) {
      result += dest[j];
    }
  }
  return result;
#endif
}

#if defined(_MSC_VER)
  #define MUTEX_INITIALIZE(A) InitializeCriticalSection(A)
  #define MUTEX_DESTROY(A)    DeleteCriticalSection(A)
  #define MUTEX_LOCK(A)       EnterCriticalSection(A)
  #define MUTEX_UNLOCK(A)     LeaveCriticalSection(A)
#else
  #define MUTEX_INITIALIZE(A) pthread_mutex_init(A, NULL)
  #define MUTEX_DESTROY(A)    pthread_mutex_destroy(A)
  #define MUTEX_LOCK(A)       pthread_mutex_lock(A)
  #define MUTEX_UNLOCK(A)     pthread_mutex_unlock(A)
#endif

// *************************************************** //
//
// Work on the open stream that another thread asks for.
//
// *************************************************** //

// The threads that are in the callback of one stream now. A thread finds itself
// by its number. A variable of each thread (thread_local) would be shorter, but
// many systems allocate its memory when a thread uses it for the first time, and
// for an audio thread that is in its first callback.
struct CallbackThreads {
  enum { NONE = -1, STOPPER = 2 };

  std::atomic<std::thread::id> thread[3]; // the two audio threads, and with ASIO the one that stops the driver after a callback
  bool used;             // by a stream
  CallbackThreads *next; // in the list of all streams

  // Which of the two audio threads this is, or NONE.
  int current() const
  {
    const std::thread::id self = std::this_thread::get_id();
    return thread[0] == self ? 0 : thread[1] == self ? 1 : NONE;
  }

  static CallbackThreads *take();
  static void giveBack( CallbackThreads *threads );
  static bool anyIsCurrent();

  // Everybody who reads this list belongs to an object that has an entry in it. So
  // it is read without a lock, and nothing in it is freed before the last object is.
  struct List {
    std::atomic<CallbackThreads *> first;
    int streams;              // that have an entry
    std::atomic<bool> locked; // guards the number above and "used"
    constexpr List() : first( nullptr ), streams( 0 ), locked( false ) {}
    void lock() { while ( locked.exchange( true, std::memory_order_acquire ) ) std::this_thread::yield(); }
    void unlock() { locked.store( false, std::memory_order_release ); }
  };

  // A program and its plug-in can both have this library in them. All functions that
  // use the list must find the same one then. macOS uses the inline functions of one
  // of the two for both, so the list is in such a function there. Other systems treat
  // it like each other name of the library. With GCC, a variable in an inline function
  // would keep a plug-in in the memory for good.
#if defined(__APPLE__)
  static List &all()
  {
    static List list;
    return list;
  }
#else
  static List list_;
  static List &all() { return list_; }
#endif
};

#if !defined(__APPLE__)
CallbackThreads::List CallbackThreads :: list_;
#endif

CallbackThreads *CallbackThreads :: take()
{
  std::unique_ptr<CallbackThreads> added( new CallbackThreads );
  for ( std::atomic<std::thread::id> &thread : added->thread ) thread = std::thread::id();
  added->used = true;
  List &list = all();
  std::lock_guard<List> lock( list );
  list.streams++;
  CallbackThreads *threads = list.first;
  while ( threads && threads->used ) threads = threads->next;
  if ( threads ) {
    threads->used = true;
    return threads;
  }
  added->next = list.first;
  list.first = added.get();
  return added.release();
}

void CallbackThreads :: giveBack( CallbackThreads *threads )
{
  CallbackThreads *old = NULL;
  {
    List &list = all();
    std::lock_guard<List> lock( list );
    // A thread that was ended in its callback has not done this, and its number can come again.
    for ( std::atomic<std::thread::id> &thread : threads->thread ) thread = std::thread::id();
    threads->used = false;
    if ( --list.streams == 0 ) old = list.first.exchange( NULL );
  }
  while ( old ) {
    CallbackThreads *next = old->next;
    delete old;
    old = next;
  }
}

// If this thread is in a callback, of any stream. With ASIO also if it stops the
// driver after one: a wait in its error callback would wait for this thread.
bool CallbackThreads :: anyIsCurrent()
{
  const std::thread::id self = std::this_thread::get_id();
  for ( const CallbackThreads *threads = all().first; threads; threads = threads->next )
    for ( const std::atomic<std::thread::id> &thread : threads->thread ) if ( thread == self ) return true;
  return false;
}

// The system tells about a lost device on a thread of its own, at any
// moment, also while the application opens, stops, closes or destroys the
// stream. The audio callback can ask for the end of its stream. Neither of
// them can close or stop the stream itself, because these functions wait
// for it. The thread of this guard does it. It is started before the stream
// is opened, so there is nothing left that can fail when it is needed.
//
// Everything that can run at such a moment holds this guard, and never a
// bare pointer to the RtApi object.
struct RtApi::StreamGuard {
  std::recursive_mutex mutex;       // held while the stream is opened, started, stopped or closed
  RtApi *api;                       // null as soon as the object is being destroyed
  unsigned long stream;             // number of the open stream, so that a late notice about an earlier one has no effect
  std::atomic<std::thread::id> callbackThread[2]; // threads that are in the audio callback now

  std::thread worker;
  std::mutex workMutex;             // guards the members below, and is held only to read or write them
  std::condition_variable work;
  unsigned long lost;               // number of the stream whose device is gone, or 0
  unsigned long finished;           // number of the stream whose callback asked for the end, or 0
  bool quit;

  enum { NONE, UNREAD, READ } timesState; // the times below, only for the thread of the callback
  RtAudio::StreamTimestamps times;        // of the buffers of the callback that runs now

  std::atomic<unsigned long> run;         // number of the last start, raised before the state is STREAM_RUNNING
  std::atomic<unsigned long> calling[2];  // number of the run whose callback is called now, or 0. See RunScope.
                                          // With ASIO, [1] is the run that a thread stops after its callback.
  CallbackThreads *const running;         // the threads of these runs

  StreamGuard( RtApi *object ) : api( object ), stream( 0 ), lost( 0 ), finished( 0 ), quit( false ), timesState( NONE ), run( 0 ), running( CallbackThreads::take() )
  {
    calling[0] = calling[1] = 0;
    callbackThread[0] = std::thread::id();
    callbackThread[1] = std::thread::id();
  }

  ~StreamGuard() { CallbackThreads::giveBack( running ); }

  bool inCallback() const
  {
    const std::thread::id self = std::this_thread::get_id();
    return callbackThread[0] == self || callbackThread[1] == self;
  }

  // The function gets the times from the system. That is done once in each
  // callback, and only if the application asks for them.
  template<typename Function> RtAudio::StreamTimestamps readTimes( Function read )
  {
    if ( !inCallback() || timesState == NONE ) return RtAudio::StreamTimestamps();
    if ( timesState == UNREAD ) {
      times = RtAudio::StreamTimestamps();
      read( times );
      timesState = READ;
    }
    return times;
  }

  void request( unsigned long &what, unsigned long number )
  {
    std::lock_guard<std::mutex> lock( workMutex );
    if ( number > what ) what = number; // a late notice about an earlier stream hides nothing
    work.notify_one();
  }
};

// Held by the functions that control the stream. The audio callback may
// call some of them, and does not take the lock: closeStream() holds it
// while it waits for the callback to return.
class RtApi::StreamLock {
public:
  explicit StreamLock( const std::shared_ptr<StreamGuard> &guard )
    : guard_( guard ), locked_( !guard->inCallback() ) { if ( locked_ ) guard_->mutex.lock(); }
  ~StreamLock() { if ( locked_ ) guard_->mutex.unlock(); }

private:
  StreamLock( const StreamLock & );
  StreamLock &operator=( const StreamLock & );
  std::shared_ptr<StreamGuard> guard_;
  bool locked_;
};

// Marks the calling thread as being in the audio callback.
class RtApi::CallbackScope {
public:
  explicit CallbackScope( StreamGuard &guard, int slot = 0 )
    : thread_( guard.callbackThread[slot] ) { thread_ = std::this_thread::get_id(); }
  ~CallbackScope() { thread_ = std::thread::id(); }

private:
  CallbackScope( const CallbackScope & );
  CallbackScope &operator=( const CallbackScope & );
  std::atomic<std::thread::id> &thread_;
};

// Tells waitForCallbackEnd() that the callback of the user can run. It begins
// before the state is looked at for the last time, and ends when this thread has
// done what the callback asked for with its result. (With WASAPI the next start
// waits for that, and with ASIO another thread does it.) So after a stop, either
// the audio thread sees the new state, or the application sees this. "run" is the
// number that the guard had when the audio thread began with this buffer: the
// stream can be stopped and started again since then.
class RtApi::RunScope {
public:
  RunScope( StreamGuard &guard, const std::atomic<StreamState> &state, unsigned long run, int slot = 0 )
    : calling_( guard.calling[slot] ), thread_( guard.running->thread[slot] ), self_( std::this_thread::get_id() )
  {
    calling_ = run;
    runs_ = state == STREAM_RUNNING && guard.run == run;
    thread_ = self_;
  }
  ~RunScope()
  {
    std::thread::id self = self_;
    thread_.compare_exchange_strong( self, std::thread::id() ); // after a restart, another thread can be here
    calling_ = 0;
  }
  bool runs() const { return runs_; } // or nobody may call the callback of the user

private:
  RunScope( const RunScope & );
  RunScope &operator=( const RunScope & );
  std::atomic<unsigned long> &calling_;
  std::atomic<std::thread::id> &thread_;
  const std::thread::id self_;
  bool runs_;
};

// The messages of the errors, and the function that gets them. The audio thread
// neither allocates memory nor waits here: it has its own strings, and leaves
// out what needs a lock that another thread has.
struct RtApi::ErrorTexts {
  static const size_t RESERVED = 500; // characters of a message of the audio thread

  struct Entry {
    std::thread::id thread;
    std::string stream, text;
  };

  const std::string none;
  std::shared_ptr<const StreamGuard> guard; // knows the audio threads of this stream
  std::mutex mutex;                   // guards the four below, and is held only to read or write them
  std::vector<std::unique_ptr<Entry> > entries; // of the threads that prepare a message now
  std::string last;                   // the last message
  std::vector<std::unique_ptr<const std::string> > given; // what getErrorText() has returned: a text never moves or changes
  std::vector<std::shared_ptr<const RtAudioErrorCallback> > callbacks; // the last one is used, the others perhaps still run

  Entry audio[2][2];                  // only for the two audio threads: the second one while the callback has the first
  int reporting[2];                   // the callback runs on this audio thread
  std::atomic<const RtAudioErrorCallback *> callback; // the last one of the list
  std::atomic<int> calls;             // of "callback" by the audio threads, now

  ErrorTexts() : callback( NULL ), calls( 0 )
  {
    for ( int i=0; i<4; i++ ) {
      audio[i / 2][i % 2].stream.reserve( RESERVED );
      audio[i / 2][i % 2].text.reserve( RESERVED );
    }
    last.reserve( RESERVED );
    reporting[0] = reporting[1] = 0;
  }

  int audioThread() const { return guard ? guard->running->current() : CallbackThreads::NONE; } // or NONE for all others
  bool onAudioThread() const { return audioThread() != CallbackThreads::NONE; }
  Entry &audioEntry( int thread ) { return audio[thread][reporting[thread] ? 1 : 0]; }

  // The entry of this thread, or null. No other thread removes or changes it.
  Entry *find()
  {
    const int thread = audioThread();
    if ( thread != CallbackThreads::NONE ) return &audioEntry( thread );
    std::lock_guard<std::mutex> lock( mutex );
    for ( const std::unique_ptr<Entry> &entry : entries )
      if ( entry->thread == std::this_thread::get_id() ) return entry.get();
    return NULL;
  }

  Entry &get()
  {
    Entry *entry = find();
    if ( entry ) return *entry;
    std::unique_ptr<Entry> added( new Entry );
    added->thread = std::this_thread::get_id();
    std::lock_guard<std::mutex> lock( mutex );
    entries.push_back( std::move( added ) );
    return *entries.back();
  }

  void add( std::string &to, const char *text, size_t length )
  {
    if ( onAudioThread() ) length = std::min( length, RESERVED - to.size() );
    to.append( text, length );
  }

  void set( const char *text, size_t length )
  {
    Entry &entry = get();
    if ( text != entry.text.data() ) {
      entry.text.clear();
      add( entry.text, text, length );
    }
    std::unique_lock<std::mutex> lock( mutex, std::defer_lock );
    if ( !onAudioThread() ) lock.lock();
    else if ( !lock.try_lock() ) return;
    last.assign( entry.text.data(), entry.text.size() ); // it always has the reserved memory
  }

  void clear()
  {
    const int thread = audioThread();
    if ( thread != CallbackThreads::NONE ) {
      audioEntry( thread ).stream.clear();
      audioEntry( thread ).text.clear();
      return;
    }
    std::lock_guard<std::mutex> lock( mutex );
    entries.erase( std::remove_if( entries.begin(), entries.end(), []( const std::unique_ptr<Entry> &entry ) { return entry->thread == std::this_thread::get_id(); } ), entries.end() );
  }

  void setCallback( const RtAudioErrorCallback &function )
  {
    std::shared_ptr<const RtAudioErrorCallback> next( function ? new RtAudioErrorCallback( function ) : NULL );
    std::vector<std::shared_ptr<const RtAudioErrorCallback> > old; // freed without the lock
    std::lock_guard<std::mutex> lock( mutex );
    callback = next.get();
    // An audio thread that begins a call from here on finds the new one.
    if ( calls == 0 ) old.swap( callbacks );
    callbacks.push_back( next );
  }

  std::shared_ptr<const RtAudioErrorCallback> getCallback()
  {
    std::lock_guard<std::mutex> lock( mutex );
    return callbacks.empty() ? std::shared_ptr<const RtAudioErrorCallback>() : callbacks.back();
  }
};

#if defined(__LINUX_ALSA__) || defined(__LINUX_PULSE__)
// The text of an error of the system, or its number where the audio thread has no text for it.
class SystemErrorText {
public:
  SystemErrorText( const char *text ) : text_( text ), first_( 0 ) {}
  explicit SystemErrorText( int code ) : text_( NULL ), first_( sizeof( number_ ) - 1 )
  {
    number_[first_] = 0;
    unsigned int rest = code < 0 ? 0 - (unsigned int) code : (unsigned int) code;
    do number_[--first_] = (char) ( '0' + rest % 10 ); while ( rest /= 10 );
    first_ -= 6;
    memcpy( number_ + first_, "error ", 6 );
  }
  operator const char *() const { return text_ ? text_ : number_ + first_; }

private:
  const char *text_;
  size_t first_;
  char number_[24];
};
#endif

// Exists while the callback of the user runs.
class RtApi::TimesScope {
public:
  explicit TimesScope( StreamGuard &guard ) : guard_( guard ) { guard_.timesState = StreamGuard::UNREAD; }
  ~TimesScope() { guard_.timesState = StreamGuard::NONE; }

private:
  TimesScope( const TimesScope & );
  TimesScope &operator=( const TimesScope & );
  StreamGuard &guard_;
};

#if defined(__UNIX_JACK__) || defined(__LINUX_ALSA__) || defined(__LINUX_PULSE__) || defined(__WINDOWS_WASAPI__)
static unsigned long long steadyNanoseconds()
{
  return (unsigned long long) std::chrono::duration_cast<std::chrono::nanoseconds>( std::chrono::steady_clock::now().time_since_epoch() ).count();
}
#endif

#if defined(__UNIX_JACK__) || defined(__LINUX_ALSA__) || defined(__LINUX_PULSE__) || defined(__LINUX_PIPE__) || defined(__WINDOWS_WASAPI__)
// The system gives the first value, in nanoseconds, and zero if it has none.
static void setTime( bool &has, unsigned long long &time, unsigned long long system, double offset )
{
  has = system != 0;
  time = has ? system + (unsigned long long) std::llround( offset ) : 0;
}
#endif

// *************************************************** //
//
// RtApi subclass prototypes.
//
// *************************************************** //

#if defined(__MACOSX_CORE__)

#include <CoreAudio/AudioHardware.h>
#include <CoreAudio/HostTime.h>
#include <map>

class RtApiCore: public RtApi
{
public:

  explicit RtApiCore( RtAudioInstanceFlags flags );
  ~RtApiCore();
  RtAudio::Api getCurrentApi( void ) override { return RtAudio::MACOSX_CORE; }
  unsigned int getDefaultOutputDevice( void ) override;
  unsigned int getDefaultInputDevice( void ) override;
  void closeStream( void ) override;
  RtAudioErrorType startStream( void ) override;
  RtAudioErrorType stopStream( void ) override;
  RtAudioErrorType abortStream( void ) override;
  RtAudio::StreamTimestamps getStreamTimestamps( void ) const override;

  // This function is intended for internal use only.  It must be
  // public because it is called by an internal callback handler,
  // which is not a member of RtAudio.  External use of this function
  // will most likely produce highly undesirable results!
  void cycleEvent( AudioDeviceID deviceId,
                   const AudioBufferList *inBufferList,
                   const AudioTimeStamp *inputTime,
                   const AudioBufferList *outBufferList,
                   const AudioTimeStamp *outputTime );

  bool callbackEvent( AudioDeviceID deviceId,
                      const AudioBufferList *inBufferList,
                      const AudioTimeStamp *inputTime,
                      const AudioBufferList *outBufferList,
                      const AudioTimeStamp *outputTime );

 private:
  void probeDevices( void ) override;
  bool probeDeviceInfo( AudioDeviceID id, RtAudio::DeviceInfo &info );
  bool probeDeviceOpen( unsigned int deviceId, StreamMode mode, unsigned int channels, 
                        unsigned int firstChannel, unsigned int sampleRate,
                        RtAudioFormat format, unsigned int *bufferSize,
                        RtAudio::StreamOptions *options ) override;
  void updateLatency( StreamMode mode );
  OSStatus addCallbacks( AudioDeviceID id, StreamMode mode );
  bool streamIsLost( void );
  static const char* getErrorCode( OSStatus code );
  std::vector< AudioDeviceID > deviceIds_;
};

#endif

#if defined(__UNIX_JACK__)

#include <jack/jack.h>

class RtApiJack: public RtApi
{
public:

  explicit RtApiJack( RtAudioInstanceFlags flags );
  ~RtApiJack();
  RtAudio::Api getCurrentApi( void ) override { return RtAudio::UNIX_JACK; }
  void closeStream( void ) override;
  RtAudioErrorType startStream( void ) override;
  RtAudioErrorType stopStream( void ) override;
  RtAudioErrorType abortStream( void ) override;
  RtAudio::StreamTimestamps getStreamTimestamps( void ) const override;

  // This function is intended for internal use only.  It must be
  // public because it is called by the internal callback handler,
  // which is not a member of RtAudio.  External use of this function
  // will most likely produce highly undesirable results!
  bool callbackEvent( unsigned long nframes );
  bool processBuffer( unsigned long nframes, bool &written );

  private:
  RtAudioErrorType deviceIsLost( void );
  void probeDevices( void ) override;
  bool probeDeviceInfo( RtAudio::DeviceInfo &info, jack_client_t *client );
  bool probeDeviceOpen( unsigned int deviceId, StreamMode mode, unsigned int channels, 
                        unsigned int firstChannel, unsigned int sampleRate,
                        RtAudioFormat format, unsigned int *bufferSize,
                        RtAudio::StreamOptions *options ) override;

  bool shouldAutoconnect_;
};

#endif

#if defined(__WINDOWS_ASIO__)

class RtApiAsio: public RtApi
{
public:

  RtApiAsio();
  ~RtApiAsio();
  RtAudio::Api getCurrentApi( void ) override { return RtAudio::WINDOWS_ASIO; }
  void closeStream( void ) override;
  RtAudioErrorType startStream( void ) override;
  RtAudioErrorType stopStream( void ) override;
  RtAudioErrorType abortStream( void ) override;

  // This function is intended for internal use only.  It must be
  // public because it is called by the internal callback handler,
  // which is not a member of RtAudio.  External use of this function
  // will most likely produce highly undesirable results!
  bool callbackEvent( long bufferIndex );
  void stopAfterCallback( void );

  private:

  void stopFromDriver( unsigned long run );
  std::atomic<HANDLE> stopThread_; // of the last run that its callback has ended
  bool coInitialized_;
  void probeDevices( void ) override;
  bool probeDeviceInfo( RtAudio::DeviceInfo &info );
  bool probeDeviceOpen( unsigned int device, StreamMode mode, unsigned int channels, 
                        unsigned int firstChannel, unsigned int sampleRate,
                        RtAudioFormat format, unsigned int *bufferSize,
                        RtAudio::StreamOptions *options ) override;
};

#endif

#if defined(__WINDOWS_DS__)

class RtApiDs: public RtApi
{
public:

  RtApiDs();
  ~RtApiDs();
  RtAudio::Api getCurrentApi( void ) override { return RtAudio::WINDOWS_DS; }
  void closeStream( void ) override;
  RtAudioErrorType startStream( void ) override;
  RtAudioErrorType stopStream( void ) override;
  RtAudioErrorType abortStream( void ) override;

  // This function is intended for internal use only.  It must be
  // public because it is called by the internal callback handler,
  // which is not a member of RtAudio.  External use of this function
  // will most likely produce highly undesirable results!
  void callbackEvent( void );

  private:
  
  bool coInitialized_;
  bool buffersRolling;
  long duplexPrerollBytes;
  std::vector<struct DsDevice> dsDevices_;
  
  void probeDevices( void ) override;
  bool probeDeviceInfo( RtAudio::DeviceInfo &info, DsDevice &dsDevice );
  bool probeDeviceOpen( unsigned int deviceId, StreamMode mode, unsigned int channels, 
                        unsigned int firstChannel, unsigned int sampleRate,
                        RtAudioFormat format, unsigned int *bufferSize,
                        RtAudio::StreamOptions *options ) override;
};

#endif

#if defined(__WINDOWS_WASAPI__)
// The headers of WASAPI must define their identifiers, also this first one.
#ifndef INITGUID
  #define INITGUID
#endif
#include <mmdeviceapi.h>
#include <wrl/client.h>
using Microsoft::WRL::ComPtr;

class RtApiWasapi : public RtApi
{
public:
  RtApiWasapi();
  virtual ~RtApiWasapi();
  RtAudio::Api getCurrentApi( void ) override { return RtAudio::WINDOWS_WASAPI; }
  unsigned int getDefaultOutputDevice( void ) override;
  unsigned int getDefaultInputDevice( void ) override;
  void closeStream( void ) override;
  RtAudioErrorType startStream( void ) override;
  RtAudioErrorType stopStream( void ) override;
  RtAudioErrorType abortStream( void ) override;
  RtAudio::StreamTimestamps getStreamTimestamps( void ) const override;

private:
  bool coInitialized_;
  ComPtr<IMMDeviceEnumerator> deviceEnumerator_;
  std::vector< std::pair< std::string, bool> > deviceIds_;

  void probeDevices( void ) override;
  bool probeDeviceInfo( RtAudio::DeviceInfo &info, LPWSTR deviceId, bool isCaptureDevice );
  bool probeDeviceOpen( unsigned int deviceId, StreamMode mode, unsigned int channels,
                        unsigned int firstChannel, unsigned int sampleRate,
                        RtAudioFormat format, unsigned int* bufferSize,
                        RtAudio::StreamOptions* options ) override;

  static DWORD WINAPI runWasapiThread( void* wasapiPtr );
  void wasapiThread();
  void joinStreamThread( void );
};

#endif

#if defined(__LINUX_ALSA__)

class RtApiAlsa: public RtApi
{
public:

  RtApiAlsa();
  ~RtApiAlsa();
  RtAudio::Api getCurrentApi() override { return RtAudio::LINUX_ALSA; }
  void closeStream( void ) override;
  RtAudioErrorType startStream( void ) override;
  RtAudioErrorType stopStream( void ) override;
  RtAudioErrorType abortStream( void ) override;
  RtAudio::StreamTimestamps getStreamTimestamps( void ) const override;

  // This function is intended for internal use only.  It must be
  // public because it is called by the internal callback handler,
  // which is not a member of RtAudio.  External use of this function
  // will most likely produce highly undesirable results!
  void callbackEvent( void );

  private:
  std::vector<std::pair<std::string, unsigned int>> deviceIdPairs_;
  
  void probeDevices( void ) override;
  RtAudioErrorType streamFailed( int result );
  bool probeDeviceInfo( RtAudio::DeviceInfo &info, std::string name );
  bool probeDeviceOpen( unsigned int deviceId, StreamMode mode, unsigned int channels, 
                        unsigned int firstChannel, unsigned int sampleRate,
                        RtAudioFormat format, unsigned int *bufferSize,
                        RtAudio::StreamOptions *options ) override;
};

#endif

#if defined(__LINUX_PULSE__)

#include <pulse/pulseaudio.h>

class RtApiPulse: public RtApi
{
public:
  explicit RtApiPulse( RtAudioInstanceFlags flags )
    : connectFlags_( flags & RTAUDIO_NO_GLOBAL_CHANGES ? PA_CONTEXT_NOAUTOSPAWN : PA_CONTEXT_NOFLAGS ) { usesWorker_ = true; }
  ~RtApiPulse();
  RtAudio::Api getCurrentApi() override { return RtAudio::LINUX_PULSE; }
  void closeStream( void ) override;
  RtAudioErrorType startStream( void ) override;
  RtAudioErrorType stopStream( void ) override;
  RtAudioErrorType abortStream( void ) override;
  RtAudio::StreamTimestamps getStreamTimestamps( void ) const override;

  // This function is intended for internal use only.  It must be
  // public because it is called by the internal callback handler,
  // which is not a member of RtAudio.  External use of this function
  // will most likely produce highly undesirable results!
  void callbackEvent( void );

  struct PaDeviceInfo {
    std::string sinkName;
    std::string sourceName;
  };

 private:
  const pa_context_flags_t connectFlags_; // whether a server may be started
  std::vector< PaDeviceInfo > paDeviceList_;
  void updateDevices( const struct PaDeviceProbeInfo &probed );

  // Watches the device of the open stream.
  struct DeviceWatch;
  DeviceWatch *watch_ = nullptr;
  void watchDevice( StreamMode mode, const char *name );
  void stopWatching( void );
  RtAudioErrorType streamFailed( int paError );

  void probeDevices( void ) override;
  bool probeDeviceOpen( unsigned int deviceId, StreamMode mode, unsigned int channels,
                        unsigned int firstChannel, unsigned int sampleRate,
                        RtAudioFormat format, unsigned int *bufferSize,
                        RtAudio::StreamOptions *options ) override;
};

#endif

#if defined(__LINUX_OSS__)

#include <sys/soundcard.h>

class RtApiOss: public RtApi
{
public:

  RtApiOss();
  ~RtApiOss();
  RtAudio::Api getCurrentApi() override { return RtAudio::LINUX_OSS; }
  void closeStream( void ) override;
  RtAudioErrorType startStream( void ) override;
  RtAudioErrorType stopStream( void ) override;
  RtAudioErrorType abortStream( void ) override;

  // This function is intended for internal use only.  It must be
  // public because it is called by the internal callback handler,
  // which is not a member of RtAudio.  External use of this function
  // will most likely produce highly undesirable results!
  void callbackEvent( void );

  private:

  void probeDevices( void ) override;
  bool probeDeviceInfo( RtAudio::DeviceInfo &info, oss_audioinfo &ainfo );
  bool probeDeviceOpen( unsigned int deviceId, StreamMode mode, unsigned int channels, 
                        unsigned int firstChannel, unsigned int sampleRate,
                        RtAudioFormat format, unsigned int *bufferSize,
                        RtAudio::StreamOptions *options ) override;
};

#endif

#if defined(__LINUX_PIPE__)

#include <list>
#include <map>
#include <set>
#include <unordered_map>

#include <pipewire/extensions/metadata.h>
#include <pipewire/impl.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/utils/json.h>
#include <spa/utils/result.h>
#include <spa/utils/string.h>
#include <unistd.h>

class RtApiPipe : public RtApi
{

public:
  RtApiPipe();
  ~RtApiPipe();

  RtAudio::Api getCurrentApi() override { return RtAudio::LINUX_PIPE; }

  void closeStream( void ) override;

  RtAudioErrorType startStream( void ) override;
  RtAudioErrorType stopStream( void ) override;
  RtAudioErrorType abortStream( void ) override;
  RtAudio::StreamTimestamps getStreamTimestamps( void ) const override;

private:
  static void inputAddBuffer( void *data, pw_buffer *buffer );
  static void outputAddBuffer( void *data, pw_buffer *buffer );

  static void processInput( void *data );
  static void processOutput( void *data );

  RtAudioErrorType deactivate( bool flush );

  void probeDevices( void ) override;
  bool probeDeviceOpen( unsigned int deviceId, StreamMode mode, unsigned int channels, 
                        unsigned int firstChannel, unsigned int sampleRate,
                        RtAudioFormat format, unsigned int *bufferSize,
                        RtAudio::StreamOptions *options ) override;

  const std::unordered_map<RtAudioFormat, spa_audio_format> pFormats =
  {
    { RTAUDIO_SINT8, SPA_AUDIO_FORMAT_S8P },
    { RTAUDIO_SINT16, SPA_AUDIO_FORMAT_S16P },
    { RTAUDIO_SINT24, SPA_AUDIO_FORMAT_S24_32P },
    { RTAUDIO_SINT32, SPA_AUDIO_FORMAT_S32P },
    { RTAUDIO_FLOAT32, SPA_AUDIO_FORMAT_F32P },
    { RTAUDIO_FLOAT64, SPA_AUDIO_FORMAT_F64P }
  };

  const std::unordered_map<RtAudioFormat, spa_audio_format> iFormats =
  {
    { RTAUDIO_SINT8, SPA_AUDIO_FORMAT_S8 },
    { RTAUDIO_SINT16, SPA_AUDIO_FORMAT_S16 },
    { RTAUDIO_SINT24, SPA_AUDIO_FORMAT_S24_32 },
    { RTAUDIO_SINT32, SPA_AUDIO_FORMAT_S32 },
    { RTAUDIO_FLOAT32, SPA_AUDIO_FORMAT_F32 },
    { RTAUDIO_FLOAT64, SPA_AUDIO_FORMAT_F64 }
  };

  pw_thread_loop *loop = nullptr;
  pw_context *context = nullptr;
  pw_core *core = nullptr;

  pw_stream *input = nullptr;
  pw_stream *output = nullptr;

  spa_hook inputListener;
  spa_hook outputListener;

  pw_stream_events inputEvents = { 0 };
  pw_stream_events outputEvents = { 0 };

  // the buffers for the user's callback where those of PipeWire do not fit:
  // the input of a duplex stream, which the output callback needs, and
  // non-interleaved channels, which PipeWire has in a buffer for each.
  // they grow on one thread while another can use them: read the capacity
  // before the data, which is then at least as large.
  struct Staging
  {
    std::atomic<char *> data { nullptr };
    std::atomic<size_t> capacity { 0 };
    std::vector<char *> old;

    void reserve( size_t size );
    void clear();
  };

  Staging staging[2];

public: // for the test
  // the input of a duplex stream on its way to the output callback. one thread
  // puts frames in, and perhaps another one takes them. nobody waits. PipeWire
  // does not say which of the two runs first in a cycle, and that can change at
  // any moment. so the frames of one cycle are kept in reserve.
  struct Fifo
  {
    // the time of a frame: that of the graph and the nanoseconds after it.
    struct Mark
    {
      size_t frame;
      long long time;
      double offset;
    };

    std::vector<char> data;     // the ring, and one after the other if planar
    std::vector<char> block;    // what the callback gets
    size_t capacity = 0;        // frames of each
    RtAudioFormat format = 0;
    size_t size = 0;            // bytes of a sample
    size_t channels = 0;
    bool planar = false;
    std::atomic<size_t> written { 0 }, read { 0 }; // frames since the start
    std::atomic<size_t> last { 0 };                // frames that came at once
    std::atomic<bool> full { false };              // some had no room
    std::atomic<bool> resampled { false };         // so that number can change by a few frames
    Mark marks[256];
    std::atomic<size_t> marked { 0 };
    unsigned int rate = 0;
    size_t asked = 0;       // the frames that the stream has asked for
    size_t usual = 0;       // the cycle that the server makes of them, only for the thread that takes them

    // only for the thread that takes them.
    bool begun = false;     // some were taken
    Mark taken[256];        // how many each time, and the time
    size_t turns = 0;
    struct Hole { size_t frame, gap; };
    Hole holes[200];        // where input is lost: the frame after it, and the silence that is still to come there
    size_t filled = 0;      // the frame after the last one that had silence, and one more
    size_t given = 0;       // and how much it had
    size_t reserve = 0;     // what waits when both directions have run
    size_t limit = 0;       // the same as it should be
    size_t silent = 0;      // frames of silence that go in before those that wait
    bool quiet = false;     // the last block ended with silence
    size_t fade = 0;        // frames in which the sound goes over to silence and back, so that it does not click
    size_t fading = 0, faded = 0; // the length of the last one, and how much of it is over
    std::vector<double> heard, held; // the last frame, and the one before the fade
    double latency = 0;     // frames from the connector to the output callback

    void setup( size_t frames, RtAudioFormat sampleFormat, size_t sampleSize, size_t count, bool noninterleaved, unsigned int sampleRate, size_t wanted );
    void clear();
    void push( const spa_buffer &source, size_t frames, const pw_time &time, double offset );
    Mark pull( size_t frames, const pw_time &time );

  private:
    void copy( char *to, size_t toFrames, size_t toPlace, const char *from, size_t fromFrames, size_t fromPlace, size_t frames );
    size_t place( size_t frame, size_t channel, size_t frames ) const;
    double sample( const char *from ) const;
    void blend( char *to, double other, double part ) const;
    void soften( size_t frames, size_t done, size_t part );
  };

private:
  Fifo fifo;
  Fifo::Mark inputMark = { 0, 0, 0 }; // of the input that the callback gets

  // cycles of silence to play before the stream stops, so that the last buffer
  // of the callback is heard; -1 if the callback did not ask for the end.
  int finishing = -1;

  // what the callback has asked for with stopStream() (1) or abortStream() (2).
  std::atomic<int> asked { 0 };

  bool finished();
  void handleResult( int result );

  // tell when the device or the server goes away. the main loop does that also
  // while the stream is stopped, but not before the first start.
  void deviceIsLost();
  bool lost = false; // only for the main loop, or with its lock
  static void globalFound( void *data, uint32_t id, uint32_t permissions,
                           const char *type, uint32_t version, const spa_dict *props );
  static void registryDone( void *data, uint32_t id, int seq );
  static void globalRemoved( void *data, uint32_t id );
  static void coreError( void *data, uint32_t id, int seq, int result, const char *message );
  static void stateChanged( void *data, pw_stream_state old, pw_stream_state state, const char *error );

  pw_registry *registry = nullptr;

  spa_hook registryListener = {};
  spa_hook coreListener = {};

  pw_registry_events registryEvents = { 0 };
  pw_core_events coreEvents = { 0 };

  // the names of the sink and the source of the stream, their numbers when the
  // registry has listed them, and the number of the request whose answer comes
  // after the whole list.
  std::string openedNode[2];
  uint32_t nodeId[2] = { SPA_ID_INVALID, SPA_ID_INVALID };

  // a connection of a stream. PipeWire 1.0 also lists one that has failed.
  struct Link
  {
    RtApiPipe *api;
    int direction;
    uint32_t node; // the other one
    bool broken;
    pw_proxy *proxy;
    spa_hook listener;
  };

  // only for the main loop, or while it stands still.
  std::map<uint32_t, Link> links;
  std::set<uint32_t> devices[2]; // the sinks and the sources of the server, also those of filters
  pw_link_events linkEvents = { 0 };
  uint32_t home[2] = { SPA_ID_INVALID, SPA_ID_INVALID }; // the node that the stream must stay connected to
  bool failed = false;                                   // the server has reported an error of a stream
  bool waiting = false;                                  // the timer runs
  spa_source *timer = nullptr;

  bool isAway() const;
  void checkLinks( bool again = false );
  void removeLink( std::map<uint32_t, Link>::iterator link );
  static void linkInfo( void *data, const pw_link_info *info );
  static void awayTooLong( void *data, uint64_t expirations );
  int registrySync = 0;

  // the devices of the list whose input belongs to a node with both directions.
  std::set<std::string> duplexNodes;
};

#endif

#if defined(__RTAUDIO_DUMMY__)

class RtApiDummy: public RtApi
{
public:

  RtApiDummy() { errorText_ = "RtApiDummy: This class provides no functionality."; error( RTAUDIO_WARNING ); }
  RtAudio::Api getCurrentApi( void ) override { return RtAudio::RTAUDIO_DUMMY; }
  void closeStream( void ) override {}
  RtAudioErrorType startStream( void ) override { return RTAUDIO_NO_ERROR; }
  RtAudioErrorType stopStream( void ) override { return RTAUDIO_NO_ERROR; }
  RtAudioErrorType abortStream( void ) override { return RTAUDIO_NO_ERROR; }

  private:

  bool probeDeviceOpen( unsigned int /*deviceId*/, StreamMode /*mode*/, unsigned int /*channels*/, 
                        unsigned int /*firstChannel*/, unsigned int /*sampleRate*/,
                        RtAudioFormat /*format*/, unsigned int * /*bufferSize*/,
                        RtAudio::StreamOptions * /*options*/ ) override { return false; }
};

#endif

// *************************************************** //
//
// RtAudio definitions.
//
// *************************************************** //

std::string RtAudio :: getVersion( void )
{
  return RTAUDIO_VERSION;
}

// Define API names and display names.
// Must be in same order as API enum.
extern "C" {
const char* rtaudio_api_names[][2] = {
  { "unspecified" , "Unknown" },
  { "core"        , "CoreAudio" },
  { "alsa"        , "ALSA" },
  { "jack"        , "Jack" },
  { "pulse"       , "Pulse" },
  { "oss"         , "OpenSoundSystem" },
  { "pipe"        , "PipeWire" },
  { "asio"        , "ASIO" },
  { "wasapi"      , "WASAPI" },
  { "ds"          , "DirectSound" },
  { "dummy"       , "Dummy" },
};

const unsigned int rtaudio_num_api_names = 
  sizeof(rtaudio_api_names)/sizeof(rtaudio_api_names[0]);

// The order here will control the order of RtAudio's API search in
// the constructor.
extern "C" const RtAudio::Api rtaudio_compiled_apis[] = {
#if defined(__MACOSX_CORE__)
  RtAudio::MACOSX_CORE,
#endif
#if defined(__LINUX_ALSA__)
  RtAudio::LINUX_ALSA,
#endif
#if defined(__UNIX_JACK__)
  RtAudio::UNIX_JACK,
#endif
#if defined(__LINUX_PULSE__)
  RtAudio::LINUX_PULSE,
#endif
#if defined(__LINUX_OSS__)
  RtAudio::LINUX_OSS,
#endif
#if defined(__LINUX_PIPE__)
  RtAudio::LINUX_PIPE,
#endif
#if defined(__WINDOWS_ASIO__)
  RtAudio::WINDOWS_ASIO,
#endif
#if defined(__WINDOWS_WASAPI__)
  RtAudio::WINDOWS_WASAPI,
#endif
#if defined(__WINDOWS_DS__)
  RtAudio::WINDOWS_DS,
#endif
#if defined(__RTAUDIO_DUMMY__)
  RtAudio::RTAUDIO_DUMMY,
#endif
  RtAudio::UNSPECIFIED,
};

extern "C" const unsigned int rtaudio_num_compiled_apis =
  sizeof(rtaudio_compiled_apis)/sizeof(rtaudio_compiled_apis[0])-1;
}

// This is a compile-time check that rtaudio_num_api_names == RtAudio::NUM_APIS.
// If the build breaks here, check that they match.
template<bool b> class StaticAssert { private: StaticAssert() {} };
template<> class StaticAssert<true>{ public: StaticAssert() {} };
class StaticAssertions { StaticAssertions() {
  StaticAssert<rtaudio_num_api_names == RtAudio::NUM_APIS>();
}};

void RtAudio :: getCompiledApi( std::vector<RtAudio::Api> &apis )
{
  apis = std::vector<RtAudio::Api>(rtaudio_compiled_apis,
                                   rtaudio_compiled_apis + rtaudio_num_compiled_apis);
}

std::string RtAudio :: getApiName( RtAudio::Api api )
{
  if (api < 0 || api >= RtAudio::NUM_APIS)
    return "";
  return rtaudio_api_names[api][0];
}

std::string RtAudio :: getApiDisplayName( RtAudio::Api api )
{
  if (api < 0 || api >= RtAudio::NUM_APIS)
    return "Unknown";
  return rtaudio_api_names[api][1];
}

RtAudio::Api RtAudio :: getCompiledApiByName( const std::string &name )
{
  unsigned int i=0;
  for (i = 0; i < rtaudio_num_compiled_apis; ++i)
    if (name == rtaudio_api_names[rtaudio_compiled_apis[i]][0])
      return rtaudio_compiled_apis[i];
  return RtAudio::UNSPECIFIED;
}

RtAudio::Api RtAudio :: getCompiledApiByDisplayName( const std::string &name )
{
  unsigned int i=0;
  for (i = 0; i < rtaudio_num_compiled_apis; ++i)
    if (name == rtaudio_api_names[rtaudio_compiled_apis[i]][1])
      return rtaudio_compiled_apis[i];
  return RtAudio::UNSPECIFIED;
}

void RtAudio :: openRtApi( RtAudio::Api api, const RtAudioErrorCallback& errorCallback, RtAudioInstanceFlags flags )
{
  rtapi_.reset();
  (void) flags; // not all APIs have a use for them
#if defined(__UNIX_JACK__)
  if ( api == UNIX_JACK )
    rtapi_.reset(new RtApiJack( flags ));
#endif
#if defined(__LINUX_ALSA__)
  if ( api == LINUX_ALSA )
    rtapi_.reset(new RtApiAlsa());
#endif
#if defined(__LINUX_PULSE__)
  if ( api == LINUX_PULSE )
    rtapi_.reset(new RtApiPulse( flags ));
#endif
#if defined(__LINUX_OSS__)
  if ( api == LINUX_OSS )
    rtapi_.reset(new RtApiOss());
#endif
#if defined(__LINUX_PIPE__)
  if ( api == LINUX_PIPE )
    rtapi_.reset(new RtApiPipe());
#endif
#if defined(__WINDOWS_ASIO__)
  if ( api == WINDOWS_ASIO )
    rtapi_.reset(new RtApiAsio());
#endif
#if defined(__WINDOWS_WASAPI__)
  if ( api == WINDOWS_WASAPI )
    rtapi_.reset(new RtApiWasapi());
#endif
#if defined(__WINDOWS_DS__)
  if ( api == WINDOWS_DS )
    rtapi_.reset(new RtApiDs());
#endif
#if defined(__MACOSX_CORE__)
  if ( api == MACOSX_CORE )
    rtapi_.reset(new RtApiCore( flags ));
#endif
#if defined(__RTAUDIO_DUMMY__)
  if ( api == RTAUDIO_DUMMY )
    rtapi_.reset(new RtApiDummy());
#endif

  // Install the error callback (if any) as soon as the API object exists, so
  // that warnings and errors emitted while the caller probes the API (e.g.
  // RtAudio constructor device enumeration) are routed to the user's
  // callback rather than being printed to stderr.
  if ( rtapi_ && errorCallback )
    rtapi_->setErrorCallback( errorCallback );
}

RtAudio :: RtAudio( RtAudio::Api api, RtAudioErrorCallback&& errorCallback )
  : RtAudio( api, std::move( errorCallback ), 0 )
{
}

RtAudio :: RtAudio( RtAudio::Api api, RtAudioErrorCallback&& errorCallback, RtAudioInstanceFlags flags )
{
  rtapi_ = 0;

  std::string errorMessage;
  if ( api != UNSPECIFIED ) {
    // Attempt to open the specified API.  Any error callback is
    // installed by openRtApi() as soon as the API object is created.
    openRtApi( api, errorCallback, flags );

    if ( rtapi_ ) {
      return;
    }

    // No compiled support for specified API value.  Issue a warning
    // and continue as if no API was specified.
    errorMessage = "RtAudio: no compiled support for specified API argument!";
    if ( errorCallback )
      errorCallback( RTAUDIO_INVALID_USE, errorMessage );
    else
      std::cerr << '\n' << errorMessage << '\n' << std::endl;
  }

  // Iterate through the compiled APIs and return as soon as we find
  // one with at least one device or we reach the end of the list.
  std::vector< RtAudio::Api > apis;
  getCompiledApi( apis );
  for ( unsigned int i=0; i<apis.size(); i++ ) {
    openRtApi( apis[i], errorCallback, flags );
    if ( rtapi_ && (rtapi_->getDeviceNames()).size() > 0 )
      break;
  }

  if ( rtapi_ ) {
    return;
  }

  // It should not be possible to get here because the preprocessor
  // definition __RTAUDIO_DUMMY__ is automatically defined in RtAudio.h
  // if no API-specific definitions are passed to the compiler. But just
  // in case something weird happens, issue an error message and abort.
  errorMessage = "RtAudio: no compiled API support found ... critical error!";
  if ( errorCallback )
    errorCallback( RTAUDIO_INVALID_USE, errorMessage );
  else
    std::cerr << '\n' << errorMessage << '\n' << std::endl;
  abort();
}

RtAudioErrorType RtAudio :: openStream( RtAudio::StreamParameters *outputParameters,
                                        RtAudio::StreamParameters *inputParameters,
                                        RtAudioFormat format, unsigned int sampleRate,
                                        unsigned int *bufferFrames,
                                        RtAudioCallback callback, void *userData,
                                        RtAudio::StreamOptions *options )
{
  return rtapi_->openStream( outputParameters, inputParameters, format,
                             sampleRate, bufferFrames, callback,
                             userData, options );
}

// *************************************************** //
//
// Public RtApi definitions (see end of file for
// private or protected utility functions).
//
// *************************************************** //

RtApi :: RtApi()
  : errorTexts_( new ErrorTexts ), errorStream_( *errorTexts_ ), errorText_( *errorTexts_ ), guard_( new StreamGuard( this ) )
{
  errorTexts_->guard = guard_;
  clearStreamInfo();
  MUTEX_INITIALIZE( &stream_.mutex );
  showWarnings_ = true;
  currentDeviceId_ = 129;
}

RtApi :: ~RtApi()
{
  MUTEX_DESTROY( &stream_.mutex );
}

// The thread that reports a lost device takes the callback under the lock.
void RtApi :: setErrorCallback( RtAudioErrorCallback errorCallback )
{
  StreamLock lock( guard_ );
  errorTexts_->setCallback( errorCallback );
}

// Called first in the destructor of a backend that has a worker thread.
// The error callback of the application can be running on that thread, and
// may use things that the application frees after this object. It may also
// be the one that destroys the object; then the thread ends after it.
void RtApi :: detachGuard( void )
{
  {
    std::lock_guard<std::recursive_mutex> lock( guard_->mutex );
    guard_->api = 0;
  }
  {
    std::lock_guard<std::mutex> lock( guard_->workMutex );
    guard_->quit = true;
    guard_->work.notify_one();
  }
  if ( !guard_->worker.joinable() ) return;
  if ( guard_->worker.get_id() == std::this_thread::get_id() ) guard_->worker.detach();
  else guard_->worker.join();
}

// Called by openStream(), before there is a stream that can need it.
bool RtApi :: startWorker( void )
{
  if ( guard_->worker.joinable() ) return true;
  try {
    guard_->worker = std::thread( runWorker, guard_ );
  }
  catch ( std::system_error& ) {
    return false;
  }
  return true;
}

void RtApi :: runWorker( std::shared_ptr<StreamGuard> guard )
{
#if defined(__WINDOWS_WASAPI__)
  // For the interfaces that closeStream() releases, and for an error
  // callback that opens another stream.
  struct ComScope {
    HRESULT result;
    ComScope() : result( CoInitializeEx( NULL, COINIT_MULTITHREADED ) ) {}
    ~ComScope() { if ( SUCCEEDED( result ) ) CoUninitialize(); }
  } com;
#elif defined(__linux__)
  // Linux passes on the realtime priority of a thread that opens the stream.
  // Its only priority for SCHED_OTHER is 0; elsewhere that can be the lowest
  // of many, and this thread would not run on a busy system.
  struct sched_param normal = {};
  pthread_setschedparam( pthread_self(), SCHED_OTHER, &normal );
#endif

  for ( ;; ) {
    unsigned long lost, finished;
    {
      std::unique_lock<std::mutex> lock( guard->workMutex );
      guard->work.wait( lock, [&guard] { return guard->quit || guard->lost || guard->finished; } );
      if ( guard->quit ) return;
      lost = guard->lost;
      finished = guard->finished;
      guard->lost = guard->finished = 0;
    }

    if ( finished ) {
      // The application may be faster and stop, start, close or destroy the
      // stream itself; then there is nothing left to do.
      std::lock_guard<std::recursive_mutex> lock( guard->mutex );
      RtApi *api = guard->api;
      if ( api && guard->stream == finished && api->stream_.state == STREAM_STOPPING )
        api->stopStream();
    }
    if ( lost ) closeLostStream( *guard, lost );
  }
}

// Closes the stream of a lost device and reports it, once.
void RtApi :: closeLostStream( StreamGuard &guard, unsigned long stream )
{
  std::unique_lock<std::recursive_mutex> lock( guard.mutex );
  RtApi *api = guard.api;
  if ( api == 0 || guard.stream != stream || api->stream_.state == STREAM_CLOSED )
    return; // the application was faster

  api->stream_.callbackInfo.deviceDisconnected = true;
  api->closeStream();

  // Report without the lock and without touching the object again: the
  // callback may open another stream or destroy the object.
  const std::string text = "RtAudio: the stream device was disconnected (and closed)!";
  const std::shared_ptr<const RtAudioErrorCallback> callback = api->errorTexts_->getCallback();
  lock.unlock();

  if ( callback ) ( *callback )( RTAUDIO_DEVICE_DISCONNECT, text );
  else std::cerr << '\n' << text << "\n\n";
}

// For the thread that finds that the device is gone: the audio thread of
// a backend, or a listener of the system.
void RtApi :: reportLostDevice( std::shared_ptr<StreamGuard> guard, unsigned long stream )
{
  guard->request( guard->lost, stream );
}

bool RtApi :: waitForCallbackEnd( unsigned int milliseconds )
{
  if ( CallbackThreads::anyIsCurrent() ) return false; // it would wait for itself, or two callbacks for each other
  const std::shared_ptr<StreamGuard> guard = guard_;
  const unsigned long run = guard->run;
  if ( stream_.state == STREAM_RUNNING && guard->run == run ) return false; // nobody has stopped it

  const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now() + std::chrono::milliseconds( milliseconds );
  for ( ;; ) {
    // Perhaps another thread was just starting that run. Then the one that was
    // stopped is the run before.
    const unsigned long stopped = stream_.state == STREAM_RUNNING && guard->run == run ? run - 1 : run;
    bool over = true;
    for ( int i=0; i<2; i++ ) {
      const unsigned long calling = guard->calling[i];
      if ( calling > 0 && calling <= stopped ) over = false;
    }
    if ( over ) return true;
    if ( std::chrono::steady_clock::now() >= end ) return false;
    // The audio thread only sets a value, so that it never has to wake anybody.
    std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
  }
}

// For the audio callback: the user callback asked for the end of the stream.
// A later stopStream(), startStream() or closeStream() of the application
// finds the state and does the same.
void RtApi :: stopFromCallback( void )
{
  stream_.state = STREAM_STOPPING;
  guard_->request( guard_->finished, guard_->stream );
}

RtAudioErrorType RtApi :: openStream( RtAudio::StreamParameters *oParams,
                                      RtAudio::StreamParameters *iParams,
                                      RtAudioFormat format, unsigned int sampleRate,
                                      unsigned int *bufferFrames,
                                      RtAudioCallback callback, void *userData,
                                      RtAudio::StreamOptions *options )
{
  StreamLock lock( guard_ );
  if ( stream_.state != STREAM_CLOSED ) {
    errorText_ = "RtApi::openStream: a stream is already open!";
    return error( RTAUDIO_INVALID_USE );
  }

  // Clear stream information potentially left from a previously open stream.
  clearStreamInfo();
  guard_->stream++;

  if ( usesWorker_ && !startWorker() ) {
    errorText_ = "RtApi::openStream: unable to start the thread that closes the stream of a lost device!";
    return error( RTAUDIO_THREAD_ERROR );
  }

  if ( oParams && oParams->nChannels < 1 ) {
    errorText_ = "RtApi::openStream: a non-NULL output StreamParameters structure cannot have an nChannels value less than one.";
    return error( RTAUDIO_INVALID_PARAMETER );
  }

  if ( iParams && iParams->nChannels < 1 ) {
    errorText_ = "RtApi::openStream: a non-NULL input StreamParameters structure cannot have an nChannels value less than one.";
    return error( RTAUDIO_INVALID_PARAMETER );
  }

  if ( oParams == NULL && iParams == NULL ) {
    errorText_ = "RtApi::openStream: input and output StreamParameters structures are both NULL!";
    return error( RTAUDIO_INVALID_PARAMETER );
  }

  if ( formatBytes(format) == 0 ) {
    errorText_ = "RtApi::openStream: 'format' parameter value is undefined.";
    return error( RTAUDIO_INVALID_PARAMETER );
  }

  // Scan devices if none currently listed.
  if ( deviceList_.size() == 0 ) probeDevices();
  
  unsigned int m, oChannels = 0;
  if ( oParams ) {
    oChannels = oParams->nChannels;
    // Verify that the oParams->deviceId is found in our list
    for ( m=0; m<deviceList_.size(); m++ ) {
      if ( deviceList_[m].ID == oParams->deviceId ) break;
    }
    if ( m == deviceList_.size() ) {
      errorText_ = "RtApi::openStream: output device ID is invalid.";
      return error( RTAUDIO_INVALID_PARAMETER );
    }
  }

  unsigned int iChannels = 0;
  if ( iParams ) {
    iChannels = iParams->nChannels;
    for ( m=0; m<deviceList_.size(); m++ ) {
      if ( deviceList_[m].ID == iParams->deviceId ) break;
    }
    if ( m == deviceList_.size() ) {
      errorText_ = "RtApi::openStream: input device ID is invalid.";
      return error( RTAUDIO_INVALID_PARAMETER );
    }
  }

  bool result;

  if ( oChannels > 0 ) {

    result = probeDeviceOpen( oParams->deviceId, OUTPUT, oChannels, oParams->firstChannel,
                              sampleRate, format, bufferFrames, options );
    if ( result == false )
      return openFailed();
  }

  if ( iChannels > 0 ) {

    result = probeDeviceOpen( iParams->deviceId, INPUT, iChannels, iParams->firstChannel,
                              sampleRate, format, bufferFrames, options );
    if ( result == false )
      return openFailed();
  }

  stream_.callbackInfo.callback = callback;
  stream_.callbackInfo.userData = userData;

  if ( options ) options->numberOfBuffers = stream_.nBuffers;
  stream_.state = STREAM_STOPPED;
  return RTAUDIO_NO_ERROR;
}

// The first direction of a duplex stream can be open already when the
// second one fails, for example because its device was just unplugged.
RtAudioErrorType RtApi :: openFailed( void )
{
  if ( stream_.state != STREAM_CLOSED ) {
    const std::string text = errorText_;
    closeStream();
    errorText_ = text;
  }
  return error( RTAUDIO_SYSTEM_ERROR );
}

void RtApi :: probeDevices( void )
{
  // This function MUST be implemented in all subclasses! Within each
  // API, this function will be used to:
  // - enumerate the devices and fill or update our
  //   std::vector< RtAudio::DeviceInfo> deviceList_ class variable
  // - store corresponding (usually API-specific) identifiers that
  //   are needed to open each device
  // - make sure that the default devices are properly identified
  //   within the deviceList_ (unless API-specific functions are
  //   available for this purpose).
  //
  // The function should not reprobe devices that have already been
  // found. The function must properly handle devices that are removed
  // or added.
  //
  // Ideally, we would also configure callback functions to be invoked
  // when devices are added or removed (which could be used to inform
  // clients about changes). However, none of the APIs currently
  // support notification of _new_ devices and I don't see the
  // usefulness of having this work only for device removal.
  return;
}

unsigned int RtApi :: getDeviceCount( void )
{
  probeDevices();
  return (unsigned int)deviceList_.size();
}

std::vector<unsigned int> RtApi :: getDeviceIds( void )
{
  probeDevices();

  // Copy device IDs into output vector.
  std::vector<unsigned int> deviceIds;
  for ( unsigned int m=0; m<deviceList_.size(); m++ )
    deviceIds.push_back( deviceList_[m].ID );

  return deviceIds;
}

std::vector<std::string> RtApi :: getDeviceNames( void )
{
  probeDevices();

  // Copy device names into output vector.
  std::vector<std::string> deviceNames;
  for ( unsigned int m=0; m<deviceList_.size(); m++ )
    deviceNames.push_back( deviceList_[m].name );

  return deviceNames;
}

unsigned int RtApi :: getDefaultInputDevice( void )
{
  // Should be reimplemented in subclasses if necessary.
  if ( deviceList_.size() == 0 ) probeDevices();
  for ( unsigned int i = 0; i < deviceList_.size(); i++ ) {
    if ( deviceList_[i].isDefaultInput )
      return deviceList_[i].ID;
  }

  // If not found, find the first device with input channels, set it
  // as the default, and return the ID.
  for ( unsigned int i = 0; i < deviceList_.size(); i++ ) {
    if ( deviceList_[i].inputChannels > 0 ) {
      deviceList_[i].isDefaultInput = true;
      return deviceList_[i].ID;
    }
  }

  return 0;
}

unsigned int RtApi :: getDefaultOutputDevice( void )
{
  // Should be reimplemented in subclasses if necessary.
  if ( deviceList_.size() == 0 ) probeDevices();
  for ( unsigned int i = 0; i < deviceList_.size(); i++ ) {
    if ( deviceList_[i].isDefaultOutput )
      return deviceList_[i].ID;
  }

  // If not found, find the first device with output channels, set it
  // as the default, and return the ID.
  for ( unsigned int i = 0; i < deviceList_.size(); i++ ) {
    if ( deviceList_[i].outputChannels > 0 ) {
      deviceList_[i].isDefaultOutput = true;
      return deviceList_[i].ID;
    }
  }

  return 0;
}

RtAudio::DeviceInfo RtApi :: getDeviceInfo( unsigned int deviceId )
{
  if ( deviceList_.size() == 0 ) probeDevices();
  for ( unsigned int m=0; m<deviceList_.size(); m++ ) {
    if ( deviceList_[m].ID == deviceId )
      return deviceList_[m];
  }

  errorText_ = "RtApi::getDeviceInfo: deviceId argument not found.";
  error( RTAUDIO_INVALID_PARAMETER );
  return RtAudio::DeviceInfo();
}

void RtApi :: closeStream( void )
{
  // MUST be implemented in subclasses!
  return;
}

bool RtApi :: probeDeviceOpen( unsigned int /*deviceId*/, StreamMode /*mode*/, unsigned int /*channels*/,
                               unsigned int /*firstChannel*/, unsigned int /*sampleRate*/,
                               RtAudioFormat /*format*/, unsigned int * /*bufferSize*/,
                               RtAudio::StreamOptions * /*options*/ )
{
  // MUST be implemented in subclasses!
  return FAILURE;
}

void RtApi :: tickStreamTime( void )
{
  // Subclasses that do not provide their own implementation of
  // getStreamTime should call this function once per buffer I/O to
  // provide basic stream time support.

  stream_.streamTime += ( stream_.bufferSize * 1.0 / stream_.sampleRate );

  /*
#if defined( HAVE_GETTIMEOFDAY )
  gettimeofday( &stream_.lastTickTimestamp, NULL );
#endif
  */
}

long RtApi :: getStreamLatency( void )
{
  long totalLatency = 0;
  if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX )
    totalLatency = stream_.latency[0];
  if ( stream_.mode == INPUT || stream_.mode == DUPLEX )
    totalLatency += stream_.latency[1];

  return totalLatency;
}

/*
double RtApi :: getStreamTime( void )
{
#if defined( HAVE_GETTIMEOFDAY )
  // Return a very accurate estimate of the stream time by
  // adding in the elapsed time since the last tick.
  struct timeval then;
  struct timeval now;

  if ( stream_.state != STREAM_RUNNING || stream_.streamTime == 0.0 )
    return stream_.streamTime;

  gettimeofday( &now, NULL );
  then = stream_.lastTickTimestamp;
  return stream_.streamTime +
    ((now.tv_sec + 0.000001 * now.tv_usec) -
     (then.tv_sec + 0.000001 * then.tv_usec));     
#else
  return stream_.streamTime;
  #endif
}
*/

void RtApi :: setStreamTime( double time )
{
  if ( time >= 0.0 )
    stream_.streamTime = time;
  /*
#if defined( HAVE_GETTIMEOFDAY )
  gettimeofday( &stream_.lastTickTimestamp, NULL );
#endif
  */
}

unsigned int RtApi :: getStreamSampleRate( void )
{
  if ( isStreamOpen() ) return stream_.sampleRate;
  else return 0;
}


// *************************************************** //
//
// OS/API-specific methods.
//
// *************************************************** //

#if defined(__MACOSX_CORE__)

#include <unistd.h>
#include <Block.h>
#include <dispatch/dispatch.h>

// The OS X CoreAudio API is designed to use a separate callback
// procedure for each of its audio devices.  A single RtAudio duplex
// stream using two different devices is supported here, though it
// cannot be guaranteed to always behave correctly because we cannot
// synchronize these two callbacks.
//
// A property listener is installed for over/underrun information.
// However, no functionality is currently provided to allow property
// listeners to trigger user handlers because it is unclear what could
// be done if a critical stream parameter (buffer size, sample rate,
// device disconnect) notification arrived.  The listeners entail
// quite a bit of extra code and most likely, a user program wouldn't
// be prepared for the result anyway.  However, we do provide a flag
// to the client callback function to inform of an over/underrun.
//
// The one exception is a device that is gone: the stream is then closed
// and RTAUDIO_DEVICE_DISCONNECT is reported.

// What the callback and the listeners share with the stream. They hold a
// reference, because the HAL can call them once more after they were
// removed: for a device that is gone, AudioDeviceStop() fails and does
// not wait for a callback that is running.
struct CoreShared {
  std::atomic<bool> xrun[2];   // set by the overload listener, read and cleared by cycleEvent()
  std::atomic<bool> closing;   // from now on the callback does not touch the stream
  std::atomic<int> active;     // callbacks that are running
  std::mutex mutex;            // guards the two flags below
  std::condition_variable condition;
  bool drained;                // the callback has played out the buffers for stopStream()
  bool lost;                   // the device is gone: no callback will drain anything

  CoreShared() : closing( false ), active( 0 ), drained( false ), lost( false ) { xrun[0] = false; xrun[1] = false; }

  void signal( bool &flag )
  {
    std::lock_guard<std::mutex> lock( mutex );
    flag = true;
    condition.notify_all();
  }
};

// Cuts the cycles of a device into blocks of the size of the stream.
//
// Other code in the same process can change the buffer size of the device
// while the stream is open, and the streams of a device can get another
// number of channels. Our buffers and the callback of the user keep the
// size they have from openStream(), so the samples pass through one block
// for each direction then. Nothing is lost or repeated. A duplex stream on
// one device needs some frames in reserve: they are silence, put into the
// input once after the size has changed. With two devices, CoreQueue does
// that.
struct CoreBlocks {
  enum Result { NEXT, PAUSE, CLOSED };

  UInt32 frames;                 // of one block
  double ticks;                  // of the host clock for one frame
  UInt32 cycle;                  // frames of the last cycle of the device
  UInt32 first[2];               // stream of the device
  UInt32 fill[2];                // output: frames still to be played, input: frames that wait
  UInt32 single[2];              // channels if one stream is used, or 0. A cycle that fits needs only the members up to here
  bool padded;                   // the reserve was put in; the user of the class sets it back
  std::vector<UInt32> channels[2];              // of each stream that is used
  std::vector< std::vector<Float32> > data[2];  // one block for each of them
  std::vector<char> list[2];                    // the AudioBufferList of the block

  CoreBlocks() : frames( 0 ), ticks( 0 ), cycle( 0 ), padded( false ) { first[0] = first[1] = fill[0] = fill[1] = single[0] = single[1] = 0; }

  // Throws std::bad_alloc.
  void setup( int side, UInt32 firstStream, const std::vector<UInt32> &streamChannels, UInt32 blockFrames, double sampleRate )
  {
    frames = blockFrames;
    ticks = AudioGetHostClockFrequency() / sampleRate;
    first[side] = firstStream;
    channels[side] = streamChannels;
    const size_t count = streamChannels.size();
    single[side] = count == 1 ? streamChannels[0] : 0;
    data[side].resize( count );
    list[side].assign( sizeof( AudioBufferList ) + ( firstStream + count ) * sizeof( AudioBuffer ), 0 );
    buffers( side )->mNumberBuffers = (UInt32) ( firstStream + count );
    for ( size_t i=0; i<count; i++ ) {
      data[side][i].assign( (size_t) blockFrames * streamChannels[i], 0.0f );
      AudioBuffer &buffer = buffers( side )->mBuffers[firstStream+i];
      buffer.mNumberChannels = streamChannels[i];
      buffer.mDataByteSize = (UInt32) ( data[side][i].size() * sizeof( Float32 ) );
      buffer.mData = data[side][i].data();
    }
  }

  void reset( void ) { cycle = fill[0] = fill[1] = 0; padded = false; }

  AudioBufferList *buffers( int side ) { return (AudioBufferList *) list[side].data(); }

  // The frames that the device gives for one of our streams.
  UInt32 available( const AudioBufferList *device, int side, size_t i ) const
  {
    if ( !device || first[side] + i >= device->mNumberBuffers ) return 0;
    const AudioBuffer &buffer = device->mBuffers[first[side]+i];
    if ( !buffer.mData || buffer.mNumberChannels == 0 ) return 0;
    return buffer.mDataByteSize / ( buffer.mNumberChannels * (UInt32) sizeof( Float32 ) );
  }

  UInt32 available( const AudioBufferList *device, int side ) const
  {
    UInt32 most = 0;
    for ( size_t i=0; i<channels[side].size(); i++ ) most = std::max( most, available( device, side, i ) );
    return most;
  }

  // True if the buffers of the device can be used as they are.
  bool fits( const AudioBufferList *device, int side ) const
  {
    if ( fill[side] ) return false;
    if ( single[side] ) return available( device, side, 0 ) == frames && device->mBuffers[first[side]].mNumberChannels == single[side];
    for ( size_t i=0; i<channels[side].size(); i++ ) {
      if ( available( device, side, i ) != frames || device->mBuffers[first[side]+i].mNumberChannels != channels[side][i] ) return false;
    }
    return true;
  }

  // The device has set its output to zero already.
  void write( const AudioBufferList *device, UInt32 offset, UInt32 count )
  {
    for ( size_t i=0; i<channels[0].size(); i++ ) {
      const UInt32 there = available( device, 0, i );
      if ( there <= offset ) continue;
      const AudioBuffer &buffer = device->mBuffers[first[0]+i];
      copy( (Float32 *) buffer.mData + (size_t) offset * buffer.mNumberChannels, buffer.mNumberChannels,
            &data[0][i][(size_t) ( frames - fill[0] ) * channels[0][i]], channels[0][i], std::min( count, there - offset ) );
    }
  }

  // What the device does not give is silence.
  void read( const AudioBufferList *device, UInt32 offset, UInt32 count )
  {
    for ( size_t i=0; i<channels[1].size(); i++ ) {
      if ( count == 0 ) return;
      Float32 *block = &data[1][i][(size_t) fill[1] * channels[1][i]];
      memset( block, 0, (size_t) count * channels[1][i] * sizeof( Float32 ) );
      const UInt32 there = available( device, 1, i );
      if ( there <= offset ) continue;
      const AudioBuffer &buffer = device->mBuffers[first[1]+i];
      copy( block, channels[1][i], (const Float32 *) buffer.mData + (size_t) offset * buffer.mNumberChannels,
            buffer.mNumberChannels, std::min( count, there - offset ) );
    }
  }

  static void copy( Float32 *to, UInt32 toChannels, const Float32 *from, UInt32 fromChannels, UInt32 count )
  {
    const size_t bytes = std::min( toChannels, fromChannels ) * sizeof( Float32 );
    if ( toChannels == fromChannels ) memcpy( to, from, bytes * count );
    else for ( UInt32 i=0; i<count; i++ ) memcpy( to + (size_t) i * toChannels, from + (size_t) i * fromChannels, bytes );
  }

  AudioTimeStamp shifted( const AudioTimeStamp *time, double offset ) const
  {
    AudioTimeStamp result;
    memset( &result, 0, sizeof( result ) );
    if ( !time ) return result;
    result = *time;
    const double scale = ( time->mFlags & kAudioTimeStampRateScalarValid ) ? time->mRateScalar : 1.0;
    if ( time->mFlags & kAudioTimeStampHostTimeValid ) result.mHostTime += (UInt64) (SInt64) llround( offset * ticks * scale );
    if ( time->mFlags & kAudioTimeStampSampleTimeValid ) result.mSampleTime += offset;
    return result;
  }

  // One cycle of the device. The function is called for each block with
  // the time of its first frame.
  template<typename Function>
  void run( const AudioBufferList *input, const AudioTimeStamp *inputTime,
            const AudioBufferList *output, const AudioTimeStamp *outputTime,
            bool hasInput, bool hasOutput, Function function )
  {
    const UInt32 count = hasOutput ? available( output, 0 ) : available( input, 1 );
    if ( count == 0 ) return;

    if ( hasInput && hasOutput && count != cycle ) {
      // With this reserve, a whole block of input is there each time when
      // the output needs one. It is always less than one block.
      UInt32 a = frames, b = count;
      while ( b ) { const UInt32 rest = a % b; a = b; b = rest; }
      const UInt32 reserve = frames - a + fill[0] % a;
      if ( fill[0] + fill[1] < reserve ) {
        // In front, so that the time of the block fits every frame that waits.
        const UInt32 missing = reserve - fill[0] - fill[1];
        for ( size_t i=0; i<channels[1].size(); i++ ) {
          Float32 *block = data[1][i].data();
          memmove( block + (size_t) missing * channels[1][i], block, (size_t) fill[1] * channels[1][i] * sizeof( Float32 ) );
          memset( block, 0, (size_t) missing * channels[1][i] * sizeof( Float32 ) );
        }
        fill[1] += missing;
        padded = true;
      }
    }
    if ( hasInput && hasOutput ) cycle = count;

    UInt32 written = 0, taken = 0;
    bool pause = false;
    for ( ;; ) {
      if ( hasOutput ) {
        const UInt32 now = std::min( fill[0], count - written );
        if ( now ) write( output, written, now );
        fill[0] -= now;
        written += now;
        if ( pause || written == count ) break;
      }
      else if ( pause || fill[1] + ( count - taken ) < frames ) break;

      if ( hasInput ) {
        const UInt32 now = frames - fill[1];
        read( input, taken, now );
        taken += now;
        fill[1] = 0;
      }
      if ( hasOutput ) {
        for ( size_t i=0; i<data[0].size(); i++ ) std::fill( data[0][i].begin(), data[0][i].end(), 0.0f );
      }
      const AudioTimeStamp in = shifted( hasInput ? inputTime : NULL, (double) taken - frames );
      const AudioTimeStamp out = shifted( hasOutput ? outputTime : NULL, written );
      const Result result = function( hasInput ? buffers( 1 ) : NULL, &in, hasOutput ? buffers( 0 ) : NULL, &out );
      if ( result == CLOSED ) return; // this object is gone
      pause = result == PAUSE;
      if ( hasOutput ) fill[0] = frames;
    }

    if ( hasInput && !pause && taken < count ) {
      const UInt32 rest = std::min( count - taken, frames - fill[1] );
      read( input, taken, rest );
      fill[1] += rest;
    }
  }
};

// Finds the gaps that a device has made, because a callback was too slow or
// its thread was late. The device leaves out cycles then, and its sample
// time jumps. The system gives a notice as well, on another thread. It
// mostly comes just before the jump, but it can come after it.
struct CoreCycles {
  double next;   // sample time of the next cycle
  bool known;    // there is one
  bool told;     // only a notice was there before the last cycle
  double since;  // frames since the last jump, or the start

  CoreCycles() { reset(); }

  void reset( void ) { next = 0; known = told = false; since = 0; }

  // True if there is a gap before this cycle.
  bool broken( const AudioTimeStamp *time, UInt32 frames, bool notice, unsigned int sampleRate )
  {
    if ( frames == 0 ) { // the device has no buffers now, which is one gap
      const bool first = known;
      known = told = false;
      return first;
    }
    const bool valid = time && ( time->mFlags & kAudioTimeStampSampleTimeValid );
    const bool jump = valid && known && std::fabs( time->mSampleTime - next ) > 0.5;
    const bool wasTold = told;
    known = valid;
    if ( valid ) next = time->mSampleTime + frames;
    since = jump ? 0 : since + frames;
    // A notice soon after a jump is about the same gap, and one soon after
    // the start can be about the time before it.
    told = !jump && notice && since > 0.1 * sampleRate;
    return told || ( jump && !wasTold );
  }
};

// A gap in the input, for the next block that the callback gets. The first
// block after the start only has one if there are frames in it from before the
// gap, which can be when it comes from more than one cycle of the device.
enum CoreGap { WHOLE, GAP_BEFORE, GAP_INSIDE };

// The input of a duplex stream on two devices, on its way from the thread
// of one to the thread of the other.
//
// While both devices have the buffer size of the stream, the callback gets
// the newest block, or after a gap the one before. After another size was
// set, one device gives or needs several blocks at once. From then on until
// the stream stops, so many blocks wait that neither device has to wait for
// the other. The callback gets silence once, until they are there.
struct CoreQueue {
  std::atomic<bool> uneven;       // set by the first device with another size
  std::atomic<UInt32> cycle[2];   // frames of the last cycle of each device
  std::atomic<UInt32> head, tail; // number of blocks put in and taken out
  UInt32 mask;                    // capacity - 1, a power of two
  size_t blockBytes;
  std::vector<char> data;         // the blocks, and one more for the silence
  std::vector<UInt64> times;      // of the first frame of each block
  std::vector<CoreGap> breaks;    // where some input was lost
  CoreGap broken;                 // the same for the next one; only for the input device
  // The rest is only for the output device.
  UInt32 reserve;                 // blocks that must wait before a cycle, 0 at the start
  UInt32 most, before;            // the largest need in this period, and in the last one
  UInt32 least;                   // blocks that waited at least, in this period
  UInt32 count, period;           // blocks of this period so far, and of a whole one, about a second
  bool filling;                   // the callback gets silence until the reserve waits
  bool given;                     // the callback has got a block since the start
  bool cut;                       // some blocks before the next one were left out
  bool missing, lost;             // the last block is the first silence after others, or some input before it was lost
  bool late;                      // the output has a gap now, so what is too much can go

  CoreQueue() : mask( 0 ), blockBytes( 0 ), period( 0 ) { cycle[0] = cycle[1] = 0; reset(); }

  void reset( void ) { broken = WHOLE; uneven = given = cut = missing = lost = late = filling = false; head = tail = 0; reserve = most = before = least = count = 0; }

  // Throws std::bad_alloc. The device can have cycles of up to "largest" frames.
  void setup( size_t bytes, UInt32 frames, UInt32 largest )
  {
    UInt32 capacity = 1;
    while ( capacity < 4 * needed( frames, largest, largest ) ) capacity *= 2;
    mask = capacity - 1;
    blockBytes = bytes;
    period = 48000 / frames + 1;
    data.assign( bytes * ( capacity + 1 ), 0 );
    times.assign( capacity, 0 );
    breaks.assign( capacity, WHOLE );
  }

  // Blocks that must wait before a cycle of the output, whenever the next
  // cycle of the input comes.
  static UInt32 needed( UInt32 frames, UInt32 input, UInt32 output ) { return ( input + output + frames - 1 ) / frames + 1; }

  // The place for the next block, or NULL if the output device has not
  // taken any for a long time. Followed by pushed().
  char *slot( void )
  {
    if ( head - tail <= mask ) return &data[( head & mask ) * blockBytes];
    broken = GAP_BEFORE; // also if the gap was inside of the block that is lost now
    return NULL;
  }
  void pushed( UInt64 time )
  {
    times[head & mask] = time;
    breaks[head & mask] = broken;
    broken = WHOLE;
    head++;
  }

  // The next block for the callback, or silence. It stays as it is until
  // taken() is called. Then "missing" and "lost" say if there is a gap
  // before it.
  char *next( UInt64 &time, UInt32 frames )
  {
    const bool wasFilling = filling;
    const UInt32 need = uneven ? std::min( needed( frames, cycle[1], cycle[0] ), ( mask + 1 ) / 2 ) : 1;
    UInt32 waiting = head - tail;
    missing = lost = false;
    if ( ( !given || late ) && waiting > need ) {
      // The output device began later, or did not play for a while. What
      // came before is too old, and if the queue was full, newer blocks are
      // missing.
      const UInt32 keep = waiting > mask ? 0 : need;
      tail += waiting - keep;
      waiting = keep;
      cut = given;
    }
    late = false;
    most = std::max( most, need );
    if ( waiting == 0 || need > reserve ) {
      filling = waiting < need;
      reserve = need;
    }
    if ( filling && waiting < need ) {
      missing = given && !wasFilling;
      time = 0;
      return silence();
    }
    filling = false;
    // More than the reserve can wait after a change. If twice as much waits
    // all the time, the output device has paused, or its clock is slower.
    least = std::min( least, waiting );
    if ( ++count >= period ) {
      reserve = most; // less than before, if a device has a smaller buffer again
      // The period in which a device gets a larger buffer does not say how
      // much waits after it. With one size, one block more may wait after
      // a gap. Without it, threads that are a little late could make a gap
      // each second when the cycles of both devices come at the same time.
      const UInt32 enough = uneven ? reserve : reserve + 1;
      if ( least > ( uneven ? 2 * reserve + 2 : enough ) && most <= before ) {
        tail += least - enough;
        cut = true;
      }
      before = most;
      most = 0;
      least = mask;
      count = 0;
    }
    const UInt32 index = tail & mask;
    lost = cut || breaks[index] == GAP_INSIDE || ( given && breaks[index] == GAP_BEFORE );
    cut = false;
    given = true;
    time = times[index];
    return &data[index * blockBytes];
  }

  void taken( void ) { if ( !filling ) tail++; }

  char *silence( void )
  {
    char *block = &data[( (size_t) mask + 1 ) * blockBytes];
    memset( block, 0, blockBytes );
    return block;
  }
};

#if defined( MAC_OS_VERSION_12_0 ) && ( MAC_OS_X_VERSION_MIN_REQUIRED >= MAC_OS_VERSION_12_0 )
  #define KAUDIOOBJECTPROPERTYELEMENT kAudioObjectPropertyElementMain
#else
  #define KAUDIOOBJECTPROPERTYELEMENT kAudioObjectPropertyElementMaster // deprecated with macOS 12
#endif

// Exclusive access to a device belongs to the whole process. This counts the
// streams that want it, and gives the device back with the last one. A device
// that the application has taken by itself is left alone.
class CoreHog {
public:
  CoreHog() : id_( kAudioObjectUnknown ) {}
  CoreHog( const CoreHog & ) = delete;
  CoreHog &operator=( const CoreHog & ) = delete;
  ~CoreHog()
  {
    if ( id_ == kAudioObjectUnknown ) return;
    std::lock_guard<std::mutex> lock( mutex() );
    std::map<AudioDeviceID, unsigned int>::iterator user = users().find( id_ );
    if ( --user->second > 0 ) return;
    users().erase( user );
    pid_t owner = -1;
    if ( get( id_, owner ) == noErr && owner == getpid() ) set( id_, -1 );
  }

  OSStatus take( AudioDeviceID id )
  {
    std::lock_guard<std::mutex> lock( mutex() );
    pid_t owner = -1;
    OSStatus result = get( id, owner );
    if ( result != noErr ) return result;
    if ( owner != getpid() ) {
      result = set( id, getpid() );
      if ( result != noErr ) return result;
      if ( get( id, owner ) == noErr && owner != -1 && owner != getpid() ) return noErr; // another process keeps it
    }
    else if ( users().count( id ) == 0 ) return noErr; // the application has it
    users()[id]++;
    id_ = id;
    return noErr;
  }

  void swap( CoreHog &other ) { std::swap( id_, other.id_ ); }

private:
  AudioDeviceID id_;

  // These stay to the end, for a stream that the end of the program closes.
  static std::mutex &mutex() { static std::mutex &object = *new std::mutex; return object; }
  static std::map<AudioDeviceID, unsigned int> &users()
  {
    static std::map<AudioDeviceID, unsigned int> &object = *new std::map<AudioDeviceID, unsigned int>;
    return object;
  }

  static AudioObjectPropertyAddress address()
  {
    AudioObjectPropertyAddress property = { kAudioDevicePropertyHogMode, kAudioObjectPropertyScopeGlobal, KAUDIOOBJECTPROPERTYELEMENT };
    return property;
  }
  static OSStatus get( AudioDeviceID id, pid_t &owner )
  {
    UInt32 dataSize = sizeof( owner );
    const AudioObjectPropertyAddress property = address();
    return AudioObjectGetPropertyData( id, &property, 0, NULL, &dataSize, &owner );
  }
  static OSStatus set( AudioDeviceID id, pid_t owner )
  {
    const AudioObjectPropertyAddress property = address();
    return AudioObjectSetPropertyData( id, &property, 0, NULL, sizeof( owner ), &owner );
  }
};

// A structure to hold various information related to the CoreAudio API
// implementation.
struct CoreHandle {
  AudioDeviceID id[2];    // device ids
  AudioDeviceIOProcID procId[2];
  UInt32 iStream[2];      // device stream index (or first if using multiple)
  UInt32 nStreams[2];     // number of streams to use
  char *deviceBuffer;     // of the input; the output uses the one of the stream, as two devices have two threads
  std::atomic<int> drainCounter;   // Tracks callback counts when draining
  std::atomic<bool> internalDrain; // Indicates if stop is initiated from callback or not.
  std::atomic<bool> drainHandled;  // The end of the drain was signaled, by one of the callbacks
  std::atomic<UInt64> hostTime[2]; // of the buffers of the current callback, 0 if the system gives none
  std::shared_ptr<CoreShared> shared;
  CoreBlocks blocks;      // used when the device has another buffer size than the stream
  CoreQueue queued;       // the input of a duplex stream on two devices
  CoreCycles cycles[2];   // of the output and the input
  bool broken;            // there is a gap of the output before the next callback; only for the thread of the callback
  CoreGap brokenInput;    // the same for the input, if it does not go through the queue
  bool begun;             // there was a callback since the start
  dispatch_queue_t queue; // runs the listeners, one at a time
  AudioObjectPropertyListenerBlock xrunListener[2];
  AudioObjectPropertyListenerBlock disconnectListener[2];
  CoreHog hog[2];         // the devices that the stream has for itself

  CoreHandle()
    :deviceBuffer(0), drainCounter(0), internalDrain(false), drainHandled(false), shared(new CoreShared), broken(false), brokenInput(WHOLE), begun(false), queue(0)
  {
    for ( int i=0; i<2; i++ ) {
      id[i] = 0; procId[i] = 0; hostTime[i] = 0; iStream[i] = 0; nStreams[i] = 1; xrunListener[i] = 0; disconnectListener[i] = 0;
    }
  }
  ~CoreHandle() { free( deviceBuffer ); }

  // Only for the thread of the input device.
  CoreGap &gapOfInput( bool duplex ) { return duplex && id[0] != id[1] ? queued.broken : brokenInput; }
};

RtApiCore:: RtApiCore( RtAudioInstanceFlags flags )
{
  usesWorker_ = true;
  if ( flags & RTAUDIO_NO_GLOBAL_CHANGES ) return;
#if defined( AVAILABLE_MAC_OS_X_VERSION_10_6_AND_LATER )
  // This is a largely undocumented but absolutely necessary
  // requirement starting with OS-X 10.6.  If not called, queries and
  // updates to various audio device properties are not handled
  // correctly.
  CFRunLoopRef theRunLoop = NULL;
  AudioObjectPropertyAddress property = { kAudioHardwarePropertyRunLoop,
                                          kAudioObjectPropertyScopeGlobal,
                                          KAUDIOOBJECTPROPERTYELEMENT };
  OSStatus result = AudioObjectSetPropertyData( kAudioObjectSystemObject, &property, 0, NULL, sizeof(CFRunLoopRef), &theRunLoop);
  if ( result != noErr ) {
    errorText_ = "RtApiCore::RtApiCore: error setting run loop property!";
    error( RTAUDIO_SYSTEM_ERROR );
  }
#endif
}

RtApiCore :: ~RtApiCore()
{
  // The subclass destructor gets called before the base class
  // destructor, so close an existing stream before deallocating
  // apiDeviceId memory.
  detachGuard();
  if ( stream_.state != STREAM_CLOSED ) closeStream();
}

unsigned int RtApiCore :: getDefaultOutputDevice( void )
{
  AudioDeviceID id;
  UInt32 dataSize = sizeof( AudioDeviceID );
  AudioObjectPropertyAddress property = { kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal, KAUDIOOBJECTPROPERTYELEMENT };
  OSStatus result = AudioObjectGetPropertyData( kAudioObjectSystemObject, &property, 0, NULL, &dataSize, &id );
  if ( result != noErr ) {
    errorText_ = "RtApiCore::getDefaultOutputDevice: OS-X system error getting device.";
    error( RTAUDIO_SYSTEM_ERROR );
    return 0;
  }

  for ( unsigned int m=0; m<deviceIds_.size(); m++ ) {
    if ( deviceIds_[m] == id ) {
      if ( deviceList_[m].isDefaultOutput == false ) {
        deviceList_[m].isDefaultOutput = true;
        for ( unsigned int j=m+1; j<deviceIds_.size(); j++ ) {
          // make sure any remaining devices are not listed as the default
          deviceList_[j].isDefaultOutput = false;
        }
      }
      return deviceList_[m].ID;
    }
    deviceList_[m].isDefaultOutput = false;
  }

  // If not found above, then do system probe of devices and try again.
  probeDevices();
  for ( unsigned int m=0; m<deviceIds_.size(); m++ ) {
    if ( deviceIds_[m] == id ) return deviceList_[m].ID;
  }
  return 0;
}

unsigned int RtApiCore :: getDefaultInputDevice( void )
{
  AudioDeviceID id;
  UInt32 dataSize = sizeof( AudioDeviceID );
  AudioObjectPropertyAddress property = { kAudioHardwarePropertyDefaultInputDevice, kAudioObjectPropertyScopeGlobal, KAUDIOOBJECTPROPERTYELEMENT };
  OSStatus result = AudioObjectGetPropertyData( kAudioObjectSystemObject, &property, 0, NULL, &dataSize, &id );
  if ( result != noErr ) {
    errorText_ = "RtApiCore::getDefaultInputDevice: OS-X system error getting device.";
    error( RTAUDIO_SYSTEM_ERROR );
    return 0;
  }

  for ( unsigned int m=0; m<deviceIds_.size(); m++ ) {
    if ( deviceIds_[m] == id ) {
      if ( deviceList_[m].isDefaultInput == false ) {
        deviceList_[m].isDefaultInput = true;
        for ( unsigned int j=m+1; j<deviceIds_.size(); j++ ) {
          // make sure any remaining devices are not listed as the default
          deviceList_[j].isDefaultInput = false;
        }
      }
      return deviceList_[m].ID;
    }
    deviceList_[m].isDefaultInput = false;
  }

  // If not found above, then do system probe of devices and try again.
  probeDevices();
  for ( unsigned int m=0; m<deviceIds_.size(); m++ ) {
    if ( deviceIds_[m] == id ) return deviceList_[m].ID;
  }
  return 0;
}

// Returns true if the device does not exist any more. An error counts as
// gone: the HAL gives one for the ID of a device that was removed.
static bool deviceIsGone( AudioDeviceID id )
{
  UInt32 alive = 0;
  UInt32 dataSize = sizeof( alive );
  AudioObjectPropertyAddress property = { kAudioDevicePropertyDeviceIsAlive, kAudioObjectPropertyScopeGlobal, KAUDIOOBJECTPROPERTYELEMENT };
  OSStatus result = AudioObjectGetPropertyData( id, &property, 0, NULL, &dataSize, &alive );
  return result != noErr || alive == 0;
}

void RtApiCore :: probeDevices( void )
{
  // See list of required functionality in RtApi::probeDevices().
  
  // Find out how many audio devices there are.
  UInt32 dataSize;
  AudioObjectPropertyAddress property = { kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, KAUDIOOBJECTPROPERTYELEMENT };
  OSStatus result = AudioObjectGetPropertyDataSize( kAudioObjectSystemObject, &property, 0, NULL, &dataSize );
  if ( result != noErr ) {
    errorText_ = "RtApiCore::probeDevices: OS-X system error getting device info!";
    error( RTAUDIO_SYSTEM_ERROR );
    return;
  }

  unsigned int nDevices = dataSize / sizeof( AudioDeviceID );
  if ( nDevices == 0 ) {
    deviceList_.clear();
    deviceIds_.clear();
    return;
  }

  std::vector<AudioDeviceID> ids( nDevices );
  property.mSelector = kAudioHardwarePropertyDevices;
  result = AudioObjectGetPropertyData( kAudioObjectSystemObject, &property, 0, NULL, &dataSize, (void *) ids.data() );
  if ( result != noErr ) {
    errorText_ = "RtApiCore::probeDevices: OS-X system error getting device IDs.";
    error( RTAUDIO_SYSTEM_ERROR );
    return;
  }

  // Fill or update the deviceList_ and also save a corresponding list of Ids.
  for ( unsigned int n=0; n<nDevices; n++ ) {
    if ( std::find( deviceIds_.begin(), deviceIds_.end(), ids[n] ) != deviceIds_.end() ) {
      continue; // We already have this device.
    }
    else { // There is a new device to probe.
      RtAudio::DeviceInfo info;
      if ( probeDeviceInfo( ids[n], info ) == false ) continue; // ignore if probe fails
      deviceIds_.push_back( ids[n] );
      info.ID = currentDeviceId_++;  // arbitrary internal device ID
      deviceList_.push_back( info );
      // We could set a property listener here for each device to know
      // if it is removed. However, we cannot detect (AFAIK) when a new
      // device is plugged in. If we cannot detect BOTH cases, I'm not
      // going to bother with only the one.
    }
  }

  // Remove any devices left in the list that are no longer available.
  unsigned int m;
  for ( std::vector<AudioDeviceID>::iterator it=deviceIds_.begin(); it!=deviceIds_.end(); ) {
    for ( m=0; m<nDevices; m++ ) {
      if ( ids[m] == *it ) {
        ++it;
        break;
      }
    }
    if ( m == nDevices ) { // not found so remove it from our two lists
      it = deviceIds_.erase(it);
      deviceList_.erase( deviceList_.begin() + distance(deviceIds_.begin(), it ) );
    }
  }

  // Get default devices and set flags in deviceList_.
  AudioDeviceID defaultOutputId, defaultInputId;
  dataSize = sizeof( AudioDeviceID );
  property.mSelector = kAudioHardwarePropertyDefaultOutputDevice;
  result = AudioObjectGetPropertyData( kAudioObjectSystemObject, &property, 0, NULL, &dataSize, &defaultOutputId );
  if ( result != noErr ) {
    errorText_ = "RtApiCore::probeDeviceInfo: OS-X system error getting default output device.";
    error( RTAUDIO_WARNING );
    defaultOutputId = 0;
  }

  property.mSelector = kAudioHardwarePropertyDefaultInputDevice;
  result = AudioObjectGetPropertyData( kAudioObjectSystemObject, &property, 0, NULL, &dataSize, &defaultInputId );
  if ( result != noErr ) {
    errorText_ = "RtApiCore::probeDeviceInfo: OS-X system error getting default input device.";
    error( RTAUDIO_WARNING );
    defaultInputId = 0;
  }

  for ( m=0; m<deviceList_.size(); m++ ) {
    if ( deviceIds_[m] == defaultOutputId )
      deviceList_[m].isDefaultOutput = true;
    else
      deviceList_[m].isDefaultOutput = false;
    if ( deviceIds_[m] == defaultInputId )
      deviceList_[m].isDefaultInput = true;
    else
      deviceList_[m].isDefaultInput = false;
  }
}

bool RtApiCore :: probeDeviceInfo( AudioDeviceID id, RtAudio::DeviceInfo& info )
{
  // Get the device name.  A driver can say that there is no error and give no
  // text, and the encoding of the system does not have all characters.
  info.name.erase();
  CFStringRef cfname = NULL;
  UInt32 dataSize = sizeof( CFStringRef );
  AudioObjectPropertyAddress property = { kAudioObjectPropertyManufacturer,
                                          kAudioObjectPropertyScopeGlobal,
                                          KAUDIOOBJECTPROPERTYELEMENT };
  OSStatus result = AudioObjectGetPropertyData( id, &property, 0, NULL, &dataSize, &cfname );
  if ( result != noErr ) {
    errorStream_ << "RtApiCore::probeDeviceInfo: system error (" << getErrorCode( result ) << ") getting device manufacturer.";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  if ( cfname != NULL ) {
    long length = CFStringGetLength(cfname);
    char *mname = (char *)malloc(length * 3 + 1);
#if defined( UNICODE ) || defined( _UNICODE )
    const bool converted = CFStringGetCString(cfname, mname, length * 3 + 1, kCFStringEncodingUTF8);
#else
    const bool converted = CFStringGetCString(cfname, mname, length * 3 + 1, CFStringGetSystemEncoding());
#endif
    if ( converted ) info.name.append( (const char *)mname, strlen(mname) );
    info.name.append( ": " );
    CFRelease( cfname );
    free(mname);
  }

  cfname = NULL;
  property.mSelector = kAudioObjectPropertyName;
  result = AudioObjectGetPropertyData( id, &property, 0, NULL, &dataSize, &cfname );
  if ( result != noErr ) {
    errorStream_ << "RtApiCore::probeDeviceInfo: system error (" << getErrorCode( result ) << ") getting device name.";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  if ( cfname != NULL ) {
    long length = CFStringGetLength(cfname);
    char *name = (char *)malloc(length * 3 + 1);
#if defined( UNICODE ) || defined( _UNICODE )
    const bool converted = CFStringGetCString(cfname, name, length * 3 + 1, kCFStringEncodingUTF8);
#else
    const bool converted = CFStringGetCString(cfname, name, length * 3 + 1, CFStringGetSystemEncoding());
#endif
    if ( converted ) info.name.append( (const char *)name, strlen(name) );
    CFRelease( cfname );
    free(name);
  }

  // Get the persistent identifier.  A device without one is still usable.
  info.uid.clear();
  CFStringRef cfuid = NULL;
  dataSize = sizeof( CFStringRef );
  property.mSelector = kAudioDevicePropertyDeviceUID;
  result = AudioObjectGetPropertyData( id, &property, 0, NULL, &dataSize, &cfuid );
  if ( result == noErr && cfuid != NULL ) {
    std::vector<char> uid( CFStringGetMaximumSizeForEncoding( CFStringGetLength( cfuid ), kCFStringEncodingUTF8 ) + 1 );
    if ( CFStringGetCString( cfuid, uid.data(), uid.size(), kCFStringEncodingUTF8 ) )
      info.uid = uid.data();
    CFRelease( cfuid );
  }

  // Get the output stream "configuration".
  AudioBufferList	*bufferList = nil;
  property.mSelector = kAudioDevicePropertyStreamConfiguration;
  property.mScope = kAudioDevicePropertyScopeOutput;
  dataSize = 0;
  result = AudioObjectGetPropertyDataSize( id, &property, 0, NULL, &dataSize );
  if ( result != noErr || dataSize == 0 ) {
    errorStream_ << "RtApiCore::probeDeviceInfo: system error (" << getErrorCode( result ) << ") getting output stream configuration info for device (" << info.name << ").";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  // Allocate the AudioBufferList.
  bufferList = (AudioBufferList *) malloc( dataSize );
  if ( bufferList == NULL ) {
    errorText_ = "RtApiCore::probeDeviceInfo: memory error allocating output AudioBufferList.";
    error( RTAUDIO_WARNING );
    return false;
  }

  result = AudioObjectGetPropertyData( id, &property, 0, NULL, &dataSize, bufferList );
  if ( result != noErr || dataSize == 0 ) {
    free( bufferList );
    errorStream_ << "RtApiCore::probeDeviceInfo: system error (" << getErrorCode( result ) << ") getting output stream configuration for device (" << info.name << ").";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  // Get output channel information.
  unsigned int i, nStreams = bufferList->mNumberBuffers;
  for ( i=0; i<nStreams; i++ )
    info.outputChannels += bufferList->mBuffers[i].mNumberChannels;
  free( bufferList );

  // Get the input stream "configuration".
  property.mScope = kAudioDevicePropertyScopeInput;
  result = AudioObjectGetPropertyDataSize( id, &property, 0, NULL, &dataSize );
  if ( result != noErr || dataSize == 0 ) {
    errorStream_ << "RtApiCore::probeDeviceInfo: system error (" << getErrorCode( result ) << ") getting input stream configuration info for device (" << info.name << ").";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  // Allocate the AudioBufferList.
  bufferList = (AudioBufferList *) malloc( dataSize );
  if ( bufferList == NULL ) {
    errorText_ = "RtApiCore::probeDeviceInfo: memory error allocating input AudioBufferList.";
    error( RTAUDIO_WARNING );
    return false;
  }

  result = AudioObjectGetPropertyData( id, &property, 0, NULL, &dataSize, bufferList );
  if (result != noErr || dataSize == 0) {
    free( bufferList );
    errorStream_ << "RtApiCore::probeDeviceInfo: system error (" << getErrorCode( result ) << ") getting input stream configuration for device (" << info.name << ").";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  // Get input channel information.
  nStreams = bufferList->mNumberBuffers;
  for ( i=0; i<nStreams; i++ )
    info.inputChannels += bufferList->mBuffers[i].mNumberChannels;
  free( bufferList );

  // If device opens for both playback and capture, we determine the channels.
  if ( info.outputChannels > 0 && info.inputChannels > 0 )
    info.duplexChannels = (info.outputChannels > info.inputChannels) ? info.inputChannels : info.outputChannels;

  // Probe the device sample rates.
  bool isInput = false;
  if ( info.outputChannels == 0 ) isInput = true;

  // Determine the supported sample rates.
  property.mSelector = kAudioDevicePropertyAvailableNominalSampleRates;
  if ( isInput == false ) property.mScope = kAudioDevicePropertyScopeOutput;
  result = AudioObjectGetPropertyDataSize( id, &property, 0, NULL, &dataSize );
  if ( result != kAudioHardwareNoError || dataSize == 0 ) {
    errorStream_ << "RtApiCore::probeDeviceInfo: system error (" << getErrorCode( result ) << ") getting sample rate info.";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  UInt32 nRanges = dataSize / sizeof( AudioValueRange );
  std::vector<AudioValueRange> rangeList( nRanges );
  result = AudioObjectGetPropertyData( id, &property, 0, NULL, &dataSize, rangeList.data() );
  if ( result != kAudioHardwareNoError ) {
    errorStream_ << "RtApiCore::probeDeviceInfo: system error (" << getErrorCode( result ) << ") getting sample rates.";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  // The sample rate reporting mechanism is a bit of a mystery.  It
  // seems that it can either return individual rates or a range of
  // rates.  I assume that if the min / max range values are the same,
  // then that represents a single supported rate and if the min / max
  // range values are different, the device supports an arbitrary
  // range of values (though there might be multiple ranges, so we'll
  // use the most conservative range).
  Float64 minimumRate = 1.0, maximumRate = 10000000000.0;
  bool haveValueRange = false;
  info.sampleRates.clear();
  for ( UInt32 i=0; i<nRanges; i++ ) {
    if ( rangeList[i].mMinimum == rangeList[i].mMaximum ) {
      unsigned int tmpSr = (unsigned int) rangeList[i].mMinimum;
      info.sampleRates.push_back( tmpSr );

      if ( !info.preferredSampleRate || ( tmpSr <= 48000 && tmpSr > info.preferredSampleRate ) )
        info.preferredSampleRate = tmpSr;

    } else {
      haveValueRange = true;
      if ( rangeList[i].mMinimum > minimumRate ) minimumRate = rangeList[i].mMinimum;
      if ( rangeList[i].mMaximum < maximumRate ) maximumRate = rangeList[i].mMaximum;
    }
  }

  if ( haveValueRange ) {
    for ( unsigned int k=0; k<MAX_SAMPLE_RATES; k++ ) {
      if ( SAMPLE_RATES[k] >= (unsigned int) minimumRate && SAMPLE_RATES[k] <= (unsigned int) maximumRate ) {
        info.sampleRates.push_back( SAMPLE_RATES[k] );

        if ( !info.preferredSampleRate || ( SAMPLE_RATES[k] <= 48000 && SAMPLE_RATES[k] > info.preferredSampleRate ) )
          info.preferredSampleRate = SAMPLE_RATES[k];
      }
    }
  }

  // Sort and remove any redundant values
  std::sort( info.sampleRates.begin(), info.sampleRates.end() );
  info.sampleRates.erase( unique( info.sampleRates.begin(), info.sampleRates.end() ), info.sampleRates.end() );

  if ( info.sampleRates.size() == 0 ) {
    errorStream_ << "RtApiCore::probeDeviceInfo: No supported sample rates found for device (" << info.name << ").";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  // Probe the currently configured sample rate
  Float64 nominalRate;
  dataSize = sizeof( Float64 );
  property.mSelector = kAudioDevicePropertyNominalSampleRate;
  result = AudioObjectGetPropertyData( id, &property, 0, NULL, &dataSize, &nominalRate );
  if ( result == noErr ) info.currentSampleRate = (unsigned int) nominalRate;
    
  // CoreAudio always uses 32-bit floating point data for PCM streams.
  // Thus, any other "physical" formats supported by the device are of
  // no interest to the client.
  info.nativeFormats = RTAUDIO_FLOAT32;

  return true;
}

// Installs the callback and the listeners of one device. In case of an
// error, closeStream() removes what is there.
OSStatus RtApiCore :: addCallbacks( AudioDeviceID id, StreamMode mode )
{
  CoreHandle *handle = (CoreHandle *) stream_.apiHandle;
  std::shared_ptr<CoreShared> shared = handle->shared;
  std::shared_ptr<StreamGuard> guard = guard_;
  const unsigned long stream = guard_->stream;
  RtApiCore *object = this;

  // Without a queue, the HAL runs the block on its IO thread, like an
  // AudioDeviceIOProc.
  OSStatus result = AudioDeviceCreateIOProcIDWithBlock( &handle->procId[mode], id, NULL,
    ^( const AudioTimeStamp * /*inNow*/, const AudioBufferList *inInputData, const AudioTimeStamp *inInputTime,
       AudioBufferList *outOutputData, const AudioTimeStamp *inOutputTime ) {
      shared->active++;
      if ( !shared->closing ) {
        CallbackScope scope( *guard, mode );
        object->cycleEvent( id, inInputData, inInputTime, outOutputData, inOutputTime );
      }
      shared->active--;
    } );
  if ( result != noErr ) {
    handle->procId[mode] = 0;
    return result;
  }

  if ( handle->queue == 0 ) handle->queue = dispatch_queue_create( "RtAudio.CoreAudio", DISPATCH_QUEUE_SERIAL );

  // Setup the device property listener for over/underload.
  AudioObjectPropertyAddress property = { kAudioDeviceProcessorOverload, kAudioObjectPropertyScopeGlobal, KAUDIOOBJECTPROPERTYELEMENT };
  AudioObjectPropertyListenerBlock listener = Block_copy( ^( UInt32, const AudioObjectPropertyAddress * ) {
    shared->xrun[mode] = true;
  } );
  result = AudioObjectAddPropertyListenerBlock( id, &property, handle->queue, listener );
  if ( result != noErr ) {
    Block_release( listener );
    return result;
  }
  handle->xrunListener[mode] = listener;

  // Setup a listener to detect a possible device disconnect.
  property.mSelector = kAudioDevicePropertyDeviceIsAlive;
  listener = Block_copy( ^( UInt32, const AudioObjectPropertyAddress * ) {
    // The HAL waits for this block, and closeStream() waits for the HAL,
    // so the block must not wait for the guard.
    if ( !deviceIsGone( id ) ) return;
    shared->signal( shared->lost ); // wakes stopStream()
    reportLostDevice( guard, stream );
  } );
  result = AudioObjectAddPropertyListenerBlock( id, &property, handle->queue, listener );
  if ( result != noErr ) {
    Block_release( listener );
    return result;
  }
  handle->disconnectListener[mode] = listener;

  // There is no notice for a device that was lost before this point.
  return deviceIsGone( id ) ? (OSStatus) kAudioHardwareBadDeviceError : (OSStatus) noErr;
}

bool RtApiCore :: probeDeviceOpen( unsigned int deviceId, StreamMode mode, unsigned int channels,
                                   unsigned int firstChannel, unsigned int sampleRate,
                                   RtAudioFormat format, unsigned int *bufferSize,
                                   RtAudio::StreamOptions *options )
{
  CoreHog hog; // until the stream has it
  AudioDeviceID id = 0;
  for ( unsigned int m=0; m<deviceList_.size(); m++ ) {
    if ( deviceList_[m].ID == deviceId ) {
      id = deviceIds_[m];
      break;
    }
  }

  if ( id == 0 ) {
    errorText_ = "RtApiCore::probeDeviceOpen: the device ID was not found!";
    return FAILURE;
  }

  AudioObjectPropertyAddress property = { kAudioHardwarePropertyDevices,
                                          kAudioDevicePropertyScopeOutput,
                                          KAUDIOOBJECTPROPERTYELEMENT };

  // Setup for stream mode.
  if ( mode == INPUT ) {
    property.mScope = kAudioDevicePropertyScopeInput;
  }

  // Get the stream "configuration".
  AudioBufferList	*bufferList = nil;
  UInt32 dataSize = 0;
  property.mSelector = kAudioDevicePropertyStreamConfiguration;
  OSStatus result = AudioObjectGetPropertyDataSize( id, &property, 0, NULL, &dataSize );
  if ( result != noErr || dataSize == 0 ) {
    errorStream_ << "RtApiCore::probeDeviceOpen: system error (" << getErrorCode( result ) << ") getting stream configuration info for the device.";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  // Allocate the AudioBufferList.
  bufferList = (AudioBufferList *) malloc( dataSize );
  if ( bufferList == NULL ) {
    errorText_ = "RtApiCore::probeDeviceOpen: memory error allocating AudioBufferList.";
    return FAILURE;
  }

  result = AudioObjectGetPropertyData( id, &property, 0, NULL, &dataSize, bufferList );
  if (result != noErr || dataSize == 0) {
    free( bufferList );
    errorStream_ << "RtApiCore::probeDeviceOpen: system error (" << getErrorCode( result ) << ") getting stream configuration for the device.";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  // Search for one or more streams that contain the desired number of
  // channels. CoreAudio devices can have an arbitrary number of
  // streams and each stream can have an arbitrary number of channels.
  // For each stream, a single buffer of interleaved samples is
  // provided.  RtAudio prefers the use of one stream of interleaved
  // data or multiple consecutive single-channel streams.  However, we
  // now support multiple consecutive multi-channel streams of
  // interleaved data as well.
  UInt32 iStream, offsetCounter = firstChannel;
  UInt32 nStreams = bufferList->mNumberBuffers;
  bool monoMode = false;
  bool foundStream = false;

  // First check that the device supports the requested number of
  // channels.
  UInt32 deviceChannels = 0;
  for ( iStream=0; iStream<nStreams; iStream++ )
    deviceChannels += bufferList->mBuffers[iStream].mNumberChannels;

  if ( deviceChannels < ( channels + firstChannel ) ) {
    free( bufferList );
    errorStream_ << "RtApiCore::probeDeviceOpen: the device does not support the requested channel count.";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  // Look for a single stream meeting our needs.
  UInt32 firstStream = 0, streamCount = 1, streamChannels = 0, channelOffset = 0;
  for ( iStream=0; iStream<nStreams; iStream++ ) {
    streamChannels = bufferList->mBuffers[iStream].mNumberChannels;
    if ( streamChannels >= channels + offsetCounter ) {
      firstStream = iStream;
      channelOffset = offsetCounter;
      foundStream = true;
      break;
    }
    if ( streamChannels > offsetCounter ) break;
    offsetCounter -= streamChannels;
  }

  // If we didn't find a single stream above, then we should be able
  // to meet the channel specification with multiple streams.
  if ( foundStream == false ) {
    monoMode = true;
    offsetCounter = firstChannel;
    for ( iStream=0; iStream<nStreams; iStream++ ) {
      streamChannels = bufferList->mBuffers[iStream].mNumberChannels;
      if ( streamChannels > offsetCounter ) break;
      offsetCounter -= streamChannels;
    }

    firstStream = iStream;
    channelOffset = offsetCounter;
    Int32 channelCounter = channels + offsetCounter - streamChannels;

    if ( streamChannels > 1 ) monoMode = false;
    while ( channelCounter > 0 ) {
      streamChannels = bufferList->mBuffers[++iStream].mNumberChannels;
      if ( streamChannels > 1 ) monoMode = false;
      channelCounter -= streamChannels;
      streamCount++;
    }
  }

  std::vector<UInt32> streamSizes;
  for ( UInt32 i=0; i<streamCount; i++ )
    streamSizes.push_back( bufferList->mBuffers[firstStream+i].mNumberChannels );
  free( bufferList );

  // Determine the buffer size.
  AudioValueRange	bufferRange;
  dataSize = sizeof( AudioValueRange );
  property.mSelector = kAudioDevicePropertyBufferFrameSizeRange;
  result = AudioObjectGetPropertyData( id, &property, 0, NULL, &dataSize, &bufferRange );

  if ( result != noErr ) {
    errorStream_ << "RtApiCore::probeDeviceOpen: system error (" << getErrorCode( result ) << ") getting buffer size range for the device.";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  if ( bufferRange.mMinimum > *bufferSize ) *bufferSize = (unsigned int) bufferRange.mMinimum;
  else if ( bufferRange.mMaximum < *bufferSize ) *bufferSize = (unsigned int) bufferRange.mMaximum;
  if ( options && options->flags & RTAUDIO_MINIMIZE_LATENCY ) *bufferSize = (unsigned int) bufferRange.mMinimum;

  // Set the buffer size.  For multiple streams, I'm assuming we only
  // need to make this setting for the master channel.
  UInt32 theSize = (UInt32) *bufferSize;
  dataSize = sizeof( UInt32 );
  property.mSelector = kAudioDevicePropertyBufferFrameSize;
  result = AudioObjectSetPropertyData( id, &property, 0, NULL, dataSize, &theSize );

  if ( result != noErr ) {
    errorStream_ << "RtApiCore::probeDeviceOpen: system error (" << getErrorCode( result ) << ") setting the buffer size for the device.";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  // If attempting to setup a duplex stream, the bufferSize parameter
  // MUST be the same in both directions!
  *bufferSize = theSize;
  if ( stream_.mode == OUTPUT && mode == INPUT && *bufferSize != stream_.bufferSize ) {
    errorStream_ << "RtApiCore::probeDeviceOpen: system error setting buffer size for duplex stream on the device.";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  stream_.bufferSize = *bufferSize;
  stream_.nBuffers = 1;

  // Try to get exclusive access.  It is given back at the end of this
  // function if the stream does not open.
  if ( options && options->flags & RTAUDIO_HOG_DEVICE ) {
    result = hog.take( id );
    if ( result != noErr ) {
      errorStream_ << "RtApiCore::probeDeviceOpen: system error (" << getErrorCode( result ) << ") setting 'hog' state!";
      errorText_ = errorStream_.str();
      return FAILURE;
    }
  }

  // Check and if necessary, change the sample rate for the device.
  Float64 nominalRate;
  dataSize = sizeof( Float64 );
  property.mSelector = kAudioDevicePropertyNominalSampleRate;
  result = AudioObjectGetPropertyData( id, &property, 0, NULL, &dataSize, &nominalRate );
  if ( result != noErr ) {
    errorStream_ << "RtApiCore::probeDeviceOpen: system error (" << getErrorCode( result ) << ") getting current sample rate.";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  // Only try to change the sample rate if off by more than 1 Hz.
  if ( fabs( nominalRate - (double)sampleRate ) > 1.0 ) {

    nominalRate = (Float64) sampleRate;
    result = AudioObjectSetPropertyData( id, &property, 0, NULL, dataSize, &nominalRate );
    if ( result != noErr ) {
      errorStream_ << "RtApiCore::probeDeviceOpen: system error (" << getErrorCode( result ) << ") setting sample rate for the device.";
      errorText_ = errorStream_.str();
      return FAILURE;
    }

    // Now wait until the reported nominal rate is what we just set.
    UInt32 microCounter = 0;
    Float64 reportedRate = 0.0;
    while ( reportedRate != nominalRate ) {
      microCounter += 5000;
      if ( microCounter > 2000000 ) break;
      // The system may tell the new rate on the run loop of the main thread
      // (see RTAUDIO_NO_GLOBAL_CHANGES), which waits here.  In this mode only
      // the events of the audio system are handled.
      if ( microCounter > 100000 && pthread_main_np() )
        CFRunLoopRunInMode( CFSTR( kAudioHardwareRunLoopMode ), 0, false );
      usleep( 5000 );
      result = AudioObjectGetPropertyData( id, &property, 0, NULL, &dataSize, &reportedRate );
    }

    if ( microCounter > 2000000 ) {
      errorStream_ << "RtApiCore::probeDeviceOpen: timeout waiting for sample rate update for the device.";
      errorText_ = errorStream_.str();
      return FAILURE;
    }
  }

  // Now set the stream format for all streams.  Also, check the
  // physical format of the device and change that if necessary.
  AudioStreamBasicDescription	description;
  dataSize = sizeof( AudioStreamBasicDescription );
  property.mSelector = kAudioStreamPropertyVirtualFormat;
  result = AudioObjectGetPropertyData( id, &property, 0, NULL, &dataSize, &description );
  if ( result != noErr ) {
    errorStream_ << "RtApiCore::probeDeviceOpen: system error (" << getErrorCode( result ) << ") getting stream format for the device.";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  // Set the sample rate and data format id.  However, only make the
  // change if the sample rate is not within 1.0 of the desired
  // rate and the format is not linear pcm.
  bool updateFormat = false;
  if ( fabs( description.mSampleRate - (Float64)sampleRate ) > 1.0 ) {
    description.mSampleRate = (Float64) sampleRate;
    updateFormat = true;
  }

  if ( description.mFormatID != kAudioFormatLinearPCM ) {
    description.mFormatID = kAudioFormatLinearPCM;
    updateFormat = true;
  }

  if ( updateFormat ) {
    result = AudioObjectSetPropertyData( id, &property, 0, NULL, dataSize, &description );
    if ( result != noErr ) {
      errorStream_ << "RtApiCore::probeDeviceOpen: system error (" << getErrorCode( result ) << ") setting sample rate or data format for the device.";
      errorText_ = errorStream_.str();
      return FAILURE;
    }
  }

  // Now check the physical format.
  property.mSelector = kAudioStreamPropertyPhysicalFormat;
  result = AudioObjectGetPropertyData( id, &property, 0, NULL,  &dataSize, &description );
  if ( result != noErr ) {
    errorStream_ << "RtApiCore::probeDeviceOpen: system error (" << getErrorCode( result ) << ") getting stream physical format for the device.";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  //std::cout << "Current physical stream format:" << std::endl;
  //std::cout << "   mBitsPerChan = " << description.mBitsPerChannel << std::endl;
  //std::cout << "   aligned high = " << (description.mFormatFlags & kAudioFormatFlagIsAlignedHigh) << ", isPacked = " << (description.mFormatFlags & kAudioFormatFlagIsPacked) << std::endl;
  //std::cout << "   bytesPerFrame = " << description.mBytesPerFrame << std::endl;
  //std::cout << "   sample rate = " << description.mSampleRate << std::endl;

  if ( description.mFormatID != kAudioFormatLinearPCM || description.mBitsPerChannel < 16 ) {
    description.mFormatID = kAudioFormatLinearPCM;
    //description.mSampleRate = (Float64) sampleRate;
    AudioStreamBasicDescription	testDescription = description;
    UInt32 formatFlags;

    // We'll try higher bit rates first and then work our way down.
    std::vector< std::pair<UInt32, UInt32>  > physicalFormats;
    formatFlags = (description.mFormatFlags | kLinearPCMFormatFlagIsFloat) & ~kLinearPCMFormatFlagIsSignedInteger;
    physicalFormats.push_back( std::pair<Float32, UInt32>( 32, formatFlags ) );
    formatFlags = (description.mFormatFlags | kLinearPCMFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked) & ~kLinearPCMFormatFlagIsFloat;
    physicalFormats.push_back( std::pair<Float32, UInt32>( 32, formatFlags ) );
    physicalFormats.push_back( std::pair<Float32, UInt32>( 24, formatFlags ) );   // 24-bit packed
    formatFlags &= ~( kAudioFormatFlagIsPacked | kAudioFormatFlagIsAlignedHigh );
    physicalFormats.push_back( std::pair<Float32, UInt32>( 24.2, formatFlags ) ); // 24-bit in 4 bytes, aligned low
    formatFlags |= kAudioFormatFlagIsAlignedHigh;
    physicalFormats.push_back( std::pair<Float32, UInt32>( 24.4, formatFlags ) ); // 24-bit in 4 bytes, aligned high
    formatFlags = (description.mFormatFlags | kLinearPCMFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked) & ~kLinearPCMFormatFlagIsFloat;
    physicalFormats.push_back( std::pair<Float32, UInt32>( 16, formatFlags ) );
    physicalFormats.push_back( std::pair<Float32, UInt32>( 8, formatFlags ) );

    bool setPhysicalFormat = false;
    for( unsigned int i=0; i<physicalFormats.size(); i++ ) {
      testDescription = description;
      testDescription.mBitsPerChannel = (UInt32) physicalFormats[i].first;
      testDescription.mFormatFlags = physicalFormats[i].second;
      if ( (24 == (UInt32)physicalFormats[i].first) && ~( physicalFormats[i].second & kAudioFormatFlagIsPacked ) )
        testDescription.mBytesPerFrame =  4 * testDescription.mChannelsPerFrame;
      else
        testDescription.mBytesPerFrame =  testDescription.mBitsPerChannel/8 * testDescription.mChannelsPerFrame;
      testDescription.mBytesPerPacket = testDescription.mBytesPerFrame * testDescription.mFramesPerPacket;
      result = AudioObjectSetPropertyData( id, &property, 0, NULL, dataSize, &testDescription );
      if ( result == noErr ) {
        setPhysicalFormat = true;
        //std::cout << "Updated physical stream format:" << std::endl;
        //std::cout << "   mBitsPerChan = " << testDescription.mBitsPerChannel << std::endl;
        //std::cout << "   aligned high = " << (testDescription.mFormatFlags & kAudioFormatFlagIsAlignedHigh) << ", isPacked = " << (testDescription.mFormatFlags & kAudioFormatFlagIsPacked) << std::endl;
        //std::cout << "   bytesPerFrame = " << testDescription.mBytesPerFrame << std::endl;
        //std::cout << "   sample rate = " << testDescription.mSampleRate << std::endl;
        break;
      }
    }

    if ( !setPhysicalFormat ) {
      errorStream_ << "RtApiCore::probeDeviceOpen: system error (" << getErrorCode( result ) << ") setting physical data format for the device.";
      errorText_ = errorStream_.str();
      return FAILURE;
    }
  } // done setting virtual/physical formats.

  // Byte-swapping: According to AudioHardware.h, the stream data will
  // always be presented in native-endian format, so we should never
  // need to byte swap.
  stream_.doByteSwap[mode] = false;

  // From the CoreAudio documentation, PCM data must be supplied as
  // 32-bit floats.
  stream_.userFormat = format;
  stream_.deviceFormat[mode] = RTAUDIO_FLOAT32;

  if ( streamCount == 1 )
    stream_.nDeviceChannels[mode] = streamChannels;
  else // multiple streams
    stream_.nDeviceChannels[mode] = channels;
  stream_.nUserChannels[mode] = channels;
  stream_.channelOffset[mode] = channelOffset;  // offset within a CoreAudio stream
  if ( options && options->flags & RTAUDIO_NONINTERLEAVED ) stream_.userInterleaved = false;
  else stream_.userInterleaved = true;
  stream_.deviceInterleaved[mode] = true;
  if ( monoMode == true ) stream_.deviceInterleaved[mode] = false;

  // Set flags for buffer conversion.
  stream_.doConvertBuffer[mode] = false;
  if ( stream_.userFormat != stream_.deviceFormat[mode] )
    stream_.doConvertBuffer[mode] = true;
  if ( stream_.nUserChannels[mode] < stream_.nDeviceChannels[mode] )
    stream_.doConvertBuffer[mode] = true;
  if ( streamCount == 1 ) {
    if ( stream_.nUserChannels[mode] > 1 &&
         stream_.userInterleaved != stream_.deviceInterleaved[mode] )
      stream_.doConvertBuffer[mode] = true;
  }
  else if ( monoMode && stream_.userInterleaved )
    stream_.doConvertBuffer[mode] = true;

  // Allocate our CoreHandle structure for the stream.
  CoreHandle *handle = 0;
  if ( stream_.apiHandle == 0 ) {
    try {
      handle = new CoreHandle;
    }
    catch ( std::bad_alloc& ) {
      errorText_ = "RtApiCore::probeDeviceOpen: error allocating CoreHandle memory.";
      goto error;
    }

    stream_.apiHandle = (void *) handle;
  }
  else
    handle = (CoreHandle *) stream_.apiHandle;
  handle->iStream[mode] = firstStream;
  handle->nStreams[mode] = streamCount;
  handle->id[mode] = id;
  handle->hog[mode].swap( hog );
  updateLatency( mode );
  try {
    handle->blocks.setup( mode == INPUT ? 1 : 0, firstStream, streamSizes, *bufferSize, sampleRate );
  }
  catch ( std::bad_alloc& ) {
    errorText_ = "RtApiCore::probeDeviceOpen: error allocating block memory.";
    goto error;
  }

  // Allocate necessary internal buffers.
  unsigned long bufferBytes;
  bufferBytes = stream_.nUserChannels[mode] * *bufferSize * formatBytes( stream_.userFormat );
  stream_.userBuffer[mode] = (char *) calloc( bufferBytes, 1 );
  if ( stream_.userBuffer[mode] == NULL ) {
    errorText_ = "RtApiCore::probeDeviceOpen: error allocating user buffer memory.";
    goto error;
  }

  if ( stream_.mode == OUTPUT && mode == INPUT && handle->id[0] != id ) {
    UInt32 largest = 4096;
    for ( int i=0; i<2; i++ ) {
      AudioValueRange range = { 0, 0 };
      UInt32 size = sizeof( range );
      AudioObjectPropertyAddress address = { kAudioDevicePropertyBufferFrameSizeRange, kAudioObjectPropertyScopeGlobal, KAUDIOOBJECTPROPERTYELEMENT };
      if ( AudioObjectGetPropertyData( handle->id[i], &address, 0, NULL, &size, &range ) == noErr )
        largest = std::max( largest, (UInt32) std::min( range.mMaximum, 16384.0 ) );
    }
    try {
      handle->queued.setup( bufferBytes, *bufferSize, largest );
    }
    catch ( std::bad_alloc& ) {
      errorText_ = "RtApiCore::probeDeviceOpen: error allocating queue memory.";
      goto error;
    }
  }

  // If possible, we will make use of the CoreAudio stream buffers as
  // "device buffers".  However, we can't do this if using multiple
  // streams.
  if ( stream_.doConvertBuffer[mode] && handle->nStreams[mode] > 1 ) {

    char *&deviceBuffer = mode == INPUT ? handle->deviceBuffer : stream_.deviceBuffer;
    bufferBytes = stream_.nDeviceChannels[mode] * *bufferSize * formatBytes( stream_.deviceFormat[mode] );
    deviceBuffer = (char *) calloc( bufferBytes, 1 );
    if ( deviceBuffer == NULL ) {
      errorText_ = "RtApiCore::probeDeviceOpen: error allocating device buffer memory.";
      goto error;
    }
  }

  stream_.sampleRate = sampleRate;
  stream_.deviceId[mode] = deviceId;
  stream_.state = STREAM_STOPPED;
  stream_.callbackInfo.object = (void *) this;

  // Setup the buffer conversion information structure.
  if ( stream_.doConvertBuffer[mode] ) {
    if ( streamCount > 1 ) setConvertInfo( mode, 0 );
    else setConvertInfo( mode, channelOffset );
  }

  if ( mode == INPUT && stream_.mode == OUTPUT && stream_.deviceId[0] == deviceId )
    // Only one callback procedure and property listener per device.
    stream_.mode = DUPLEX;
  else {
    result = addCallbacks( id, mode );
    if ( result != noErr ) {
      errorStream_ << "RtApiCore::probeDeviceOpen: system error (" << getErrorCode( result ) << ") setting callback and listeners for the device.";
      errorText_ = errorStream_.str();
      goto error;
    }
    if ( stream_.mode == OUTPUT && mode == INPUT )
      stream_.mode = DUPLEX;
    else
      stream_.mode = mode;
  }

  return SUCCESS;

 error:
  // This should safely clear out procedures, listeners and memory, even
  // for a duplex stream, and for one that is not completely open.
  const std::string text = errorText_;
  stream_.state = STREAM_STOPPED;
  closeStream();
  errorText_ = text;
  return FAILURE;
}

// Reads one UInt32 property. A property that the object does not have
// counts as 0; an error of the system does not.
static OSStatus getUInt32Property( AudioObjectID id, AudioObjectPropertySelector selector,
                                   AudioObjectPropertyScope scope, UInt32 &value )
{
  value = 0;
  AudioObjectPropertyAddress property = { selector, scope, KAUDIOOBJECTPROPERTYELEMENT };
  if ( !AudioObjectHasProperty( id, &property ) ) return noErr;
  UInt32 dataSize = sizeof( value );
  return AudioObjectGetPropertyData( id, &property, 0, NULL, &dataSize, &value );
}

// The latency of one direction is the sum of four parts: the buffer, the
// safety offset (how far from the hardware the HAL reads or writes), the
// device and the stream. If the system fails to give one of them, the
// latency is 0, which means "not reported", and not a sum with a hole.
void RtApiCore :: updateLatency( StreamMode mode )
{
  CoreHandle *handle = (CoreHandle *) stream_.apiHandle;
  AudioObjectPropertyScope scope = ( mode == INPUT ) ? kAudioDevicePropertyScopeInput : kAudioDevicePropertyScopeOutput;
  AudioDeviceID id = handle->id[mode];
  UInt32 buffer, safetyOffset, device, streamMax = 0;

  OSStatus result = getUInt32Property( id, kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal, buffer );
  if ( result == noErr ) result = getUInt32Property( id, kAudioDevicePropertySafetyOffset, scope, safetyOffset );
  if ( result == noErr ) result = getUInt32Property( id, kAudioDevicePropertyLatency, scope, device );

  // Of the streams that we use, the slowest one counts.
  std::vector<AudioStreamID> streams;
  AudioObjectPropertyAddress property = { kAudioDevicePropertyStreams, scope, KAUDIOOBJECTPROPERTYELEMENT };
  UInt32 dataSize = 0;
  if ( result == noErr ) result = AudioObjectGetPropertyDataSize( id, &property, 0, NULL, &dataSize );
  if ( result == noErr && dataSize >= sizeof( AudioStreamID ) ) {
    streams.resize( dataSize / sizeof( AudioStreamID ) );
    result = AudioObjectGetPropertyData( id, &property, 0, NULL, &dataSize, streams.data() );
    if ( result == noErr ) streams.resize( dataSize / sizeof( AudioStreamID ) );
  }
  for ( UInt32 i=handle->iStream[mode]; result == noErr && i<handle->iStream[mode]+handle->nStreams[mode] && i<streams.size(); i++ ) {
    UInt32 latency;
    result = getUInt32Property( streams[i], kAudioStreamPropertyLatency, kAudioObjectPropertyScopeGlobal, latency );
    if ( latency > streamMax ) streamMax = latency;
  }

  if ( result == noErr )
    stream_.latency[mode] = (unsigned long) buffer + safetyOffset + device + streamMax;
  else {
    stream_.latency[mode] = 0;
    errorStream_ << "RtApiCore::updateLatency: system error (" << getErrorCode( result ) << ") getting the latency of the device.";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
  }
}

void RtApiCore :: closeStream( void )
{
  StreamLock lock( guard_ );
  if ( stream_.state == STREAM_CLOSED ) {
    errorText_ = "RtApiCore::closeStream(): no open stream to close!";
    error( RTAUDIO_WARNING );
    return;
  }

  CoreHandle *handle = (CoreHandle *) stream_.apiHandle;
  if ( handle ) {
    handle->shared->closing = true;

    // A duplex stream on one device has its callback and listeners in the
    // first place only.
    for ( int i=0; i<2; i++ ) {
      AudioObjectPropertyAddress property = { kAudioDeviceProcessorOverload,
                                              kAudioObjectPropertyScopeGlobal,
                                              KAUDIOOBJECTPROPERTYELEMENT };
      // The HAL has already dropped the listeners of a device that is gone.
      const bool warn = !stream_.callbackInfo.deviceDisconnected;
      if ( handle->xrunListener[i] ) {
        if ( AudioObjectRemovePropertyListenerBlock( handle->id[i], &property, handle->queue, handle->xrunListener[i] ) != noErr && warn ) {
          errorText_ = "RtApiCore::closeStream(): error removing xrun property listener!";
          error( RTAUDIO_WARNING );
        }
        Block_release( handle->xrunListener[i] );
      }
      if ( handle->disconnectListener[i] ) {
        property.mSelector = kAudioDevicePropertyDeviceIsAlive;
        if ( AudioObjectRemovePropertyListenerBlock( handle->id[i], &property, handle->queue, handle->disconnectListener[i] ) != noErr && warn ) {
          errorText_ = "RtApiCore::closeStream(): error removing disconnect property listener!";
          error( RTAUDIO_WARNING );
        }
        Block_release( handle->disconnectListener[i] );
      }
      if ( handle->procId[i] && stream_.state != STREAM_STOPPED )
        AudioDeviceStop( handle->id[i], handle->procId[i] );
    }

    // AudioDeviceStop() waits for a running callback, but not when the
    // device is gone. The memory below must stay until it has returned.
    const int own = guard_->inCallback() ? 1 : 0;
    while ( handle->shared->active > own ) usleep( 500 );

    for ( int i=0; i<2; i++ ) {
      if ( handle->procId[i] ) AudioDeviceDestroyIOProcID( handle->id[i], handle->procId[i] );
    }
    if ( handle->queue ) dispatch_release( handle->queue );
    delete handle;
    stream_.apiHandle = 0;
  }

  for ( int i=0; i<2; i++ ) {
    if ( stream_.userBuffer[i] ) {
      free( stream_.userBuffer[i] );
      stream_.userBuffer[i] = 0;
    }
  }

  if ( stream_.deviceBuffer ) {
    free( stream_.deviceBuffer );
    stream_.deviceBuffer = 0;
  }

  clearStreamInfo();
}

RtAudioErrorType RtApiCore :: startStream( void )
{
  StreamLock lock( guard_ );
  // The callback asked for a stop, and the thread for it did not run yet.
  if ( stream_.state == STREAM_STOPPING ) stopStream();

  if ( stream_.state != STREAM_STOPPED ) {
    if ( stream_.state == STREAM_RUNNING )
      errorText_ = "RtApiCore::startStream(): the stream is already running!";
    else if ( stream_.state == STREAM_STOPPING || stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiCore::startStream(): the stream is stopping or closed!";
    return error( RTAUDIO_WARNING );
  }

  /*
  #if defined( HAVE_GETTIMEOFDAY )
  gettimeofday( &stream_.lastTickTimestamp, NULL );
  #endif
  */

  CoreHandle *handle = (CoreHandle *) stream_.apiHandle;
  if ( streamIsLost() ) return RTAUDIO_DEVICE_DISCONNECT;

  // The latency can change while the stream is stopped, for example with
  // the data source of the device.
  if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX ) updateLatency( OUTPUT );
  if ( stream_.mode == INPUT || stream_.mode == DUPLEX ) updateLatency( INPUT );

  // Reset the drain state before the callback can run.
  handle->drainCounter = 0;
  handle->internalDrain = false;
  handle->drainHandled = false;
  handle->hostTime[0] = 0; // no times from before the stop
  handle->hostTime[1] = 0;
  handle->blocks.reset();
  handle->queued.reset();
  handle->cycles[0].reset();
  handle->cycles[1].reset();
  handle->broken = handle->begun = false;
  handle->brokenInput = WHOLE;
  handle->shared->xrun[0] = handle->shared->xrun[1] = false;
  {
    std::lock_guard<std::mutex> drainLock( handle->shared->mutex );
    handle->shared->drained = false;
  }

  OSStatus result = noErr;
  if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX ) {
    result = AudioDeviceStart( handle->id[0], handle->procId[0] );
    if ( result != noErr ) {
      errorStream_ << "RtApiCore::startStream: system error (" << getErrorCode( result ) << ") starting callback procedure on the device.";
      errorText_ = errorStream_.str();
      goto unlock;
    }
  }

  if ( stream_.mode == INPUT ||
       ( stream_.mode == DUPLEX && stream_.deviceId[0] != stream_.deviceId[1] ) ) {

    // Clear user input buffer
    unsigned long bufferBytes;
    bufferBytes = stream_.nUserChannels[1] * stream_.bufferSize * formatBytes( stream_.userFormat );
    memset( stream_.userBuffer[1], 0, bufferBytes * sizeof(char) );

    result = AudioDeviceStart( handle->id[1], handle->procId[1] );
    if ( result != noErr ) {
      if ( stream_.mode == DUPLEX ) AudioDeviceStop( handle->id[0], handle->procId[0] );
      errorStream_ << "RtApiCore::startStream: system error starting input callback procedure on the device.";
      errorText_ = errorStream_.str();
      goto unlock;
    }
  }

  guard_->run++;
  stream_.state = STREAM_RUNNING;

 unlock:
  if ( result == noErr ) return RTAUDIO_NO_ERROR;
  if ( streamIsLost() ) return RTAUDIO_DEVICE_DISCONNECT;
  return error( RTAUDIO_SYSTEM_ERROR );
}

// Returns true if a device of the open stream is gone. The listener closes
// the stream and reports it, so the caller only returns the error.
bool RtApiCore :: streamIsLost( void )
{
  CoreHandle *handle = (CoreHandle *) stream_.apiHandle;
  if ( !( handle->procId[0] && deviceIsGone( handle->id[0] ) ) &&
       !( handle->procId[1] && deviceIsGone( handle->id[1] ) ) ) return false;
  errorText_ = "RtApiCore: the stream device was disconnected!";
  errorText_.clear();
  return true;
}

RtAudioErrorType RtApiCore :: stopStream( void )
{
  StreamLock lock( guard_ );
  if ( stream_.state != STREAM_RUNNING && stream_.state != STREAM_STOPPING ) {
    if ( stream_.state == STREAM_STOPPED )
      errorText_ = "RtApiCore::stopStream(): the stream is already stopped!";
    else if ( stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiCore::stopStream(): the stream is closed!";
    return error( RTAUDIO_WARNING );
  }

  OSStatus result = noErr;
  CoreHandle *handle = (CoreHandle *) stream_.apiHandle;
  if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX ) {

    // Wait until the callback has drained the output. The wait ends when
    // the device is gone, and it is bounded in case the callback is not
    // called any more for another reason.
    int expected = 0;
    if ( handle->drainCounter.compare_exchange_strong( expected, 2 ) && !guard_->inCallback() ) {
      CoreShared &shared = *handle->shared;
      const double seconds = 1.0 + 20.0 * stream_.bufferSize / ( stream_.sampleRate ? stream_.sampleRate : 1 );
      std::unique_lock<std::mutex> drainLock( shared.mutex );
      shared.condition.wait_for( drainLock, std::chrono::duration<double>( seconds ),
                                 [&shared] { return shared.drained || shared.lost; } );
    }

    result = AudioDeviceStop( handle->id[0], handle->procId[0] );
    if ( result != noErr ) {
      errorStream_ << "RtApiCore::stopStream: system error (" << getErrorCode( result ) << ") stopping callback procedure on the device.";
      errorText_ = errorStream_.str();
      goto unlock;
    }
  }

  if ( stream_.mode == INPUT || ( stream_.mode == DUPLEX && stream_.deviceId[0] != stream_.deviceId[1] ) ) {
    result = AudioDeviceStop( handle->id[1], handle->procId[1] );
    if ( result != noErr ) {
      errorStream_ << "RtApiCore::stopStream: system error (" << getErrorCode( result ) << ") stopping input callback procedure on the device.";
      errorText_ = errorStream_.str();
      goto unlock;
    }
  }

  stream_.state = STREAM_STOPPED;

 unlock:
  if ( result == noErr ) return RTAUDIO_NO_ERROR;
  if ( streamIsLost() ) return RTAUDIO_DEVICE_DISCONNECT;
  return error( RTAUDIO_SYSTEM_ERROR );
}

RtAudioErrorType RtApiCore :: abortStream( void )
{
  StreamLock lock( guard_ );
  if ( stream_.state != STREAM_RUNNING ) {
    if ( stream_.state == STREAM_STOPPED )
      errorText_ = "RtApiCore::abortStream(): the stream is already stopped!";
    else if ( stream_.state == STREAM_STOPPING || stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiCore::abortStream(): the stream is stopping or closed!";
    return error( RTAUDIO_WARNING );
  }

  // Skip the drain, unless a drain or stop is already in progress.
  CoreHandle *handle = (CoreHandle *) stream_.apiHandle;
  int expected = 0;
  handle->drainCounter.compare_exchange_strong( expected, 2 );

  stream_.state = STREAM_STOPPING;
  return stopStream();
}

static UInt64 validHostTime( const AudioTimeStamp *time )
{
  return time && ( time->mFlags & kAudioTimeStampHostTimeValid ) ? time->mHostTime : 0;
}

RtAudio::StreamTimestamps RtApiCore :: getStreamTimestamps( void ) const
{
  RtAudio::StreamTimestamps times;
  if ( !guard_->inCallback() ) return times;

  const CoreHandle *handle = (const CoreHandle *) stream_.apiHandle;
  if ( !handle ) return times; // closed by this callback
  if ( UInt64 time = handle->hostTime[0] ) {
    times.hasOutputTime = true;
    times.outputTime = AudioConvertHostTimeToNanos( time );
  }
  if ( UInt64 time = handle->hostTime[1] ) {
    times.hasInputTime = true;
    times.inputTime = AudioConvertHostTimeToNanos( time );
  }
  return times;
}

// One cycle of a device. Nearly always it is one buffer of the stream.
void RtApiCore :: cycleEvent( AudioDeviceID deviceId,
                              const AudioBufferList *inBufferList,
                              const AudioTimeStamp *inputTime,
                              const AudioBufferList *outBufferList,
                              const AudioTimeStamp *outputTime )
{
  CoreHandle *handle = (CoreHandle *) stream_.apiHandle;
  const bool hasOutput = stream_.mode == OUTPUT || ( stream_.mode == DUPLEX && deviceId == handle->id[0] );
  const bool hasInput = stream_.mode == INPUT || ( stream_.mode == DUPLEX && deviceId == handle->id[1] );

  // One device has one listener for both directions. An input device that has
  // its own thread marks the block after the gap.
  const bool notice = handle->shared->xrun[hasOutput ? 0 : 1].exchange( false );
  if ( hasOutput && handle->cycles[0].broken( outputTime, handle->blocks.available( outBufferList, 0 ), notice, stream_.sampleRate ) )
    handle->broken = handle->queued.late = true;
  if ( hasInput && handle->cycles[1].broken( inputTime, handle->blocks.available( inBufferList, 1 ), notice, stream_.sampleRate ) )
    handle->gapOfInput( stream_.mode == DUPLEX ) = handle->blocks.fill[1] ? GAP_INSIDE : GAP_BEFORE;

  if ( ( !hasOutput || handle->blocks.fits( outBufferList, 0 ) ) && ( !hasInput || handle->blocks.fits( inBufferList, 1 ) ) ) {
    if ( stream_.mode == DUPLEX && hasInput != hasOutput ) handle->queued.cycle[hasInput] = stream_.bufferSize;
    callbackEvent( deviceId, inBufferList, inputTime, outBufferList, outputTime );
    return;
  }

  if ( stream_.mode == DUPLEX && hasInput != hasOutput ) {
    handle->queued.cycle[hasInput] = hasInput ? handle->blocks.available( inBufferList, 1 ) : handle->blocks.available( outBufferList, 0 );
    handle->queued.uneven = true;
  }
  const unsigned long stream = guard_->stream;
  handle->blocks.run( inBufferList, inputTime, outBufferList, outputTime, hasInput, hasOutput,
    [&]( const AudioBufferList *in, const AudioTimeStamp *inTime, const AudioBufferList *out, const AudioTimeStamp *outTime ) {
      callbackEvent( deviceId, in, inTime, out, outTime );
      if ( guard_->stream != stream || stream_.apiHandle != handle ) return CoreBlocks::CLOSED; // closed by the callback of the user
      // The end of the sound is counted in cycles of the device, because
      // the device plays the last one while it asks for the next.
      return handle->drainCounter > 1 ? CoreBlocks::PAUSE : CoreBlocks::NEXT;
    } );
}

bool RtApiCore :: callbackEvent( AudioDeviceID deviceId,
                                 const AudioBufferList *inBufferList,
                                 const AudioTimeStamp *inputTime,
                                 const AudioBufferList *outBufferList,
                                 const AudioTimeStamp *outputTime )
{
  const unsigned long run = guard_->run;
  if ( stream_.state == STREAM_STOPPED || stream_.state == STREAM_STOPPING ) {
    // Nobody gets this block, and so no gap in it. The devices already run
    // while startStream() is not yet done.
    CoreHandle *handle = (CoreHandle *) stream_.apiHandle;
    if ( stream_.mode == INPUT || ( stream_.mode == DUPLEX && deviceId == handle->id[1] ) ) handle->gapOfInput( stream_.mode == DUPLEX ) = WHOLE;
    return SUCCESS;
  }
  if ( stream_.state == STREAM_CLOSED ) {
    errorText_ = "RtApiCore::callbackEvent(): the stream is closed ... this shouldn't happen!";
    error( RTAUDIO_WARNING );
    return FAILURE;
  }

  CallbackInfo *info = (CallbackInfo *) &stream_.callbackInfo;
  CoreHandle *handle = (CoreHandle *) stream_.apiHandle;

  // The end of the sound is counted in the cycles of the output device.
  const bool inputOfTwo = stream_.mode == DUPLEX && handle->id[0] != handle->id[1] && deviceId == handle->id[1];
  if ( inputOfTwo && handle->drainCounter ) return SUCCESS;

  RunScope scopeOfRun( *guard_, stream_.state, run, inputOfTwo ? 1 : 0 );
  if ( !scopeOfRun.runs() ) return SUCCESS;

  // Check if we were draining the stream and signal is finished.
  if ( handle->drainCounter > 3 ) {
    if ( handle->drainHandled.exchange( true ) ) return SUCCESS; // once for each stop
    if ( handle->internalDrain ) stopFromCallback();
    else handle->shared->signal( handle->shared->drained ); // external call to stopStream()
    return SUCCESS;
  }

  AudioDeviceID outputDevice = handle->id[0];
  AudioDeviceID inputDevice = handle->id[1];

  // With two different devices, the input time stays with the input until
  // the callback of the output device passes both on.
  if ( stream_.mode == OUTPUT || ( stream_.mode == DUPLEX && deviceId == outputDevice ) )
    handle->hostTime[0] = validHostTime( outputTime );
  CoreQueue &queued = handle->queued;
  const bool twoDevices = stream_.mode == DUPLEX && inputDevice != outputDevice;
  const bool queueInput = twoDevices && deviceId == inputDevice;
  if ( stream_.mode == INPUT || ( stream_.mode == DUPLEX && inputDevice == outputDevice ) )
    handle->hostTime[1] = validHostTime( inputTime );

  // Read the input before invoking the user callback, so that the
  // callback receives the input of the current cycle, not the input
  // of the previous one. With two different devices, this function
  // is called separately for the input device and only stores the
  // input here, at a place that a callback which still runs does not
  // use. Don't bother draining input.
  char *inputBuffer = queueInput ? queued.slot() : stream_.userBuffer[1];
  if ( handle->drainCounter == 0 && inputBuffer &&
       ( stream_.mode == INPUT || ( stream_.mode == DUPLEX && deviceId == inputDevice ) ) ) {

    if ( handle->nStreams[1] == 1 ) {
      if ( stream_.doConvertBuffer[1] ) { // convert directly from CoreAudio stream buffer
        convertBuffer( inputBuffer,
                       (char *) inBufferList->mBuffers[handle->iStream[1]].mData,
                       stream_.convertInfo[1] );
      }
      else { // copy to user buffer
        memcpy( inputBuffer,
                inBufferList->mBuffers[handle->iStream[1]].mData,
                inBufferList->mBuffers[handle->iStream[1]].mDataByteSize );
      }
    }
    else { // read from multiple streams
      Float32 *outBuffer = (Float32 *) inputBuffer;
      if ( stream_.doConvertBuffer[1] ) outBuffer = (Float32 *) handle->deviceBuffer;

      if ( stream_.deviceInterleaved[1] == false ) { // mono mode
        UInt32 bufferBytes = inBufferList->mBuffers[handle->iStream[1]].mDataByteSize;
        for ( unsigned int i=0; i<stream_.nUserChannels[1]; i++ ) {
          memcpy( (void *)&outBuffer[i*stream_.bufferSize],
                  inBufferList->mBuffers[handle->iStream[1]+i].mData, bufferBytes );
        }
      }
      else { // read from multiple multi-channel streams
        UInt32 streamChannels, channelsLeft, inJump, outJump, outOffset;
        Float32 *out, *in;

        bool outInterleaved = ( stream_.userInterleaved ) ? true : false;
        UInt32 outChannels = stream_.nUserChannels[1];
        if ( stream_.doConvertBuffer[1] ) {
          outInterleaved = true; // device buffer will always be interleaved for nStreams > 1 and not mono mode
          outChannels = stream_.nDeviceChannels[1];
        }

        if ( outInterleaved ) outOffset = 1;
        else outOffset = stream_.bufferSize;

        channelsLeft = outChannels;
        for ( unsigned int i=0; i<handle->nStreams[1]; i++ ) {
          out = outBuffer;
          in = (Float32 *) inBufferList->mBuffers[handle->iStream[1]+i].mData;
          streamChannels = inBufferList->mBuffers[handle->iStream[1]+i].mNumberChannels;

          inJump = 0;
          // Account for possible channel offset in first stream
          if ( i == 0 && stream_.channelOffset[1] > 0 ) {
            streamChannels -= stream_.channelOffset[1];
            inJump = stream_.channelOffset[1];
            in += inJump;
          }

          // Account for possible unread channels at end of the last stream
          if ( streamChannels > channelsLeft ) {
            inJump = streamChannels - channelsLeft;
            streamChannels = channelsLeft;
          }

          // Determine output buffer offsets and skips
          if ( outInterleaved ) {
            outJump = outChannels;
            out += outChannels - channelsLeft;
          }
          else {
            outJump = 1;
            out += (outChannels - channelsLeft) * outOffset;
          }

          for ( unsigned int i=0; i<stream_.bufferSize; i++ ) {
            for ( unsigned int j=0; j<streamChannels; j++ ) {
              out[j*outOffset] = *in++;
            }
            out += outJump;
            in += inJump;
          }
          channelsLeft -= streamChannels;
        }
      }

      if ( stream_.doConvertBuffer[1] ) { // convert from our internal "device" buffer
        convertBuffer( inputBuffer,
                       handle->deviceBuffer,
                       stream_.convertInfo[1] );
      }
    }

    if ( queueInput ) queued.pushed( validHostTime( inputTime ) );
  }

  // Invoke user callback to get fresh output data UNLESS we are
  // draining stream or duplex mode AND the input/output devices are
  // different AND this function is called for the input device.
  if ( handle->drainCounter == 0 && ( stream_.mode != DUPLEX || deviceId == outputDevice ) ) {
    RtAudioCallback callback = info->callback;
    double streamTime = getStreamTime();
    RtAudioStreamStatus status = 0;
    // The first device can already run while the other one starts. What it
    // leaves out before the first callback is not a gap.
    if ( handle->begun && ( handle->broken || handle->blocks.padded ) ) status |= RTAUDIO_OUTPUT_UNDERFLOW;
    if ( handle->brokenInput == GAP_INSIDE || ( handle->begun && handle->brokenInput == GAP_BEFORE ) ) status |= RTAUDIO_INPUT_OVERFLOW;
    handle->broken = handle->blocks.padded = false;
    handle->brokenInput = WHOLE;
    handle->begun = true;

    // The input device can be late, for example when it has just got a
    // larger buffer. The last block is not given again.
    char *input = stream_.userBuffer[1];
    if ( twoDevices ) {
      UInt64 time = 0;
      input = queued.next( time, stream_.bufferSize );
      handle->hostTime[1] = time;
      if ( queued.missing ) status |= RTAUDIO_OUTPUT_UNDERFLOW;
      if ( queued.lost ) status |= RTAUDIO_INPUT_OVERFLOW;
    }

    const unsigned long stream = guard_->stream;
    int cbReturnValue = callback( stream_.userBuffer[0], input,
                                  stream_.bufferSize, streamTime, status, info->userData );
    if ( guard_->stream != stream || stream_.apiHandle != handle ) return SUCCESS; // the callback has closed the stream
    if ( twoDevices ) queued.taken();
    if ( cbReturnValue == 2 ) {
      // If an external stopStream() started a drain meanwhile, it is
      // waiting; we are aborting, so wake it now.
      if ( handle->drainCounter.exchange( 2 ) != 0 )
        handle->shared->signal( handle->shared->drained );
      stopFromCallback();
      return SUCCESS;
    }
    else if ( cbReturnValue == 1 ) {
      // An external stopStream() may already have started a drain; keep it.
      int expected = 0;
      if ( handle->drainCounter.compare_exchange_strong( expected, 1 ) )
        handle->internalDrain = true;
    }
  }

  if ( stream_.mode == OUTPUT || ( stream_.mode == DUPLEX && deviceId == outputDevice ) ) {

    if ( handle->drainCounter > 1 ) { // write zeros to the output stream

      if ( handle->nStreams[0] == 1 ) {
        memset( outBufferList->mBuffers[handle->iStream[0]].mData,
                0,
                outBufferList->mBuffers[handle->iStream[0]].mDataByteSize );
      }
      else { // fill multiple streams with zeros
        for ( unsigned int i=0; i<handle->nStreams[0]; i++ ) {
          memset( outBufferList->mBuffers[handle->iStream[0]+i].mData,
                  0,
                  outBufferList->mBuffers[handle->iStream[0]+i].mDataByteSize );
        }
      }
    }
    else if ( handle->nStreams[0] == 1 ) {
      if ( stream_.doConvertBuffer[0] ) { // convert directly to CoreAudio stream buffer
        convertBuffer( (char *) outBufferList->mBuffers[handle->iStream[0]].mData,
                       stream_.userBuffer[0], stream_.convertInfo[0] );
      }
      else { // copy from user buffer
        memcpy( outBufferList->mBuffers[handle->iStream[0]].mData,
                stream_.userBuffer[0],
                outBufferList->mBuffers[handle->iStream[0]].mDataByteSize );
      }
    }
    else { // fill multiple streams
      Float32 *inBuffer = (Float32 *) stream_.userBuffer[0];
      if ( stream_.doConvertBuffer[0] ) {
        convertBuffer( stream_.deviceBuffer, stream_.userBuffer[0], stream_.convertInfo[0] );
        inBuffer = (Float32 *) stream_.deviceBuffer;
      }

      if ( stream_.deviceInterleaved[0] == false ) { // mono mode
        UInt32 bufferBytes = outBufferList->mBuffers[handle->iStream[0]].mDataByteSize;
        for ( unsigned int i=0; i<stream_.nUserChannels[0]; i++ ) {
          memcpy( outBufferList->mBuffers[handle->iStream[0]+i].mData,
                  (void *)&inBuffer[i*stream_.bufferSize], bufferBytes );
        }
      }
      else { // fill multiple multi-channel streams with interleaved data
        UInt32 streamChannels, channelsLeft, inJump, outJump, inOffset;
        Float32 *out, *in;

        bool inInterleaved = ( stream_.userInterleaved ) ? true : false;
        UInt32 inChannels = stream_.nUserChannels[0];
        if ( stream_.doConvertBuffer[0] ) {
          inInterleaved = true; // device buffer will always be interleaved for nStreams > 1 and not mono mode
          inChannels = stream_.nDeviceChannels[0];
        }

        if ( inInterleaved ) inOffset = 1;
        else inOffset = stream_.bufferSize;

        channelsLeft = inChannels;
        for ( unsigned int i=0; i<handle->nStreams[0]; i++ ) {
          in = inBuffer;
          out = (Float32 *) outBufferList->mBuffers[handle->iStream[0]+i].mData;
          streamChannels = outBufferList->mBuffers[handle->iStream[0]+i].mNumberChannels;

          outJump = 0;
          // Account for possible channel offset in first stream
          if ( i == 0 && stream_.channelOffset[0] > 0 ) {
            streamChannels -= stream_.channelOffset[0];
            outJump = stream_.channelOffset[0];
            out += outJump;
          }

          // Account for possible unfilled channels at end of the last stream
          if ( streamChannels > channelsLeft ) {
            outJump = streamChannels - channelsLeft;
            streamChannels = channelsLeft;
          }

          // Determine input buffer offsets and skips
          if ( inInterleaved ) {
            inJump = inChannels;
            in += inChannels - channelsLeft;
          }
          else {
            inJump = 1;
            in += (inChannels - channelsLeft) * inOffset;
          }

          for ( unsigned int i=0; i<stream_.bufferSize; i++ ) {
            for ( unsigned int j=0; j<streamChannels; j++ ) {
              *out++ = in[j*inOffset];
            }
            out += outJump;
            in += inJump;
          }
          channelsLeft -= streamChannels;
        }
      }
    }
  }

  if ( handle->drainCounter && !inputOfTwo )
    handle->drainCounter++;

  // Make sure to only tick duplex stream time once if using two devices
  if ( stream_.mode == DUPLEX ) {
    if ( handle->id[0] == handle->id[1] ) // same device, only one callback
      RtApi::tickStreamTime();
    else if ( deviceId == handle->id[0] )
      RtApi::tickStreamTime(); // two devices, only tick on the output callback
  } else
    RtApi::tickStreamTime(); // input or output stream only
  
  return SUCCESS;
}

const char* RtApiCore :: getErrorCode( OSStatus code )
{
  switch( code ) {

  case kAudioHardwareNotRunningError:
    return "kAudioHardwareNotRunningError";

  case kAudioHardwareUnspecifiedError:
    return "kAudioHardwareUnspecifiedError";

  case kAudioHardwareUnknownPropertyError:
    return "kAudioHardwareUnknownPropertyError";

  case kAudioHardwareBadPropertySizeError:
    return "kAudioHardwareBadPropertySizeError";

  case kAudioHardwareIllegalOperationError:
    return "kAudioHardwareIllegalOperationError";

  case kAudioHardwareBadObjectError:
    return "kAudioHardwareBadObjectError";

  case kAudioHardwareBadDeviceError:
    return "kAudioHardwareBadDeviceError";

  case kAudioHardwareBadStreamError:
    return "kAudioHardwareBadStreamError";

  case kAudioHardwareUnsupportedOperationError:
    return "kAudioHardwareUnsupportedOperationError";

  case kAudioDeviceUnsupportedFormatError:
    return "kAudioDeviceUnsupportedFormatError";

  case kAudioDevicePermissionsError:
    return "kAudioDevicePermissionsError";

  default:
    return "CoreAudio unknown error";
  }
}

  //******************** End of __MACOSX_CORE__ *********************//
#endif

#if defined(__UNIX_JACK__)

// JACK is a low-latency audio server, originally written for the
// GNU/Linux operating system and now also ported to OS-X and
// Windows. It can connect a number of different applications to an
// audio device, as well as allowing them to share audio between
// themselves.
//
// When using JACK with RtAudio, "devices" refer to JACK clients that
// have ports connected to the server, while ports correspond to device
// channels.  The JACK server is typically started  in a terminal as
// follows:
//
// .jackd -d alsa -d hw:0
//
// or through an interface program such as qjackctl.  Many of the
// parameters normally set for a stream are fixed by the JACK server
// and can be specified when the JACK server is started.  In
// particular,
//
// .jackd -d alsa -d hw:0 -r 44100 -p 512 -n 4
//
// specifies a sample rate of 44100 Hz, a buffer size of 512 sample
// frames, and number of buffers = 4.  Once the server is running, it
// is not possible to override these values.  If the values are not
// specified in the command-line, the JACK server uses default values.
//
// The JACK server does not have to be running when an instance of
// RtApiJack is created, though the function getDeviceCount() will
// report 0 devices found until JACK has been started.  When no
// devices are available (i.e., the JACK server is not running), a
// stream cannot be opened.

#include <unistd.h>
#include <cstdio>
#include <atomic>
#include <ctime>

// A structure to hold various information related to the Jack API
// implementation.
struct JackHandle {
  jack_client_t *client;
  jack_port_t **ports[2];
  std::string deviceName[2];
  // Only for the process thread. The server can get another buffer size while
  // the stream is open, and the stream keeps its own. So the samples pass
  // through one block for each direction, which are the buffers of the stream.
  // Nothing is lost or repeated.
  unsigned int cycle;        // frames of the last cycle of the server
  bool resized;              // that was not always the size of the stream
  unsigned int fill[2];      // output: frames still to be played, input: frames that wait
  double playTime;           // frames from the start of the cycle to the first one that the callback gives
  struct {                   // for a block of the input that began in an earlier cycle:
    jack_time_t cycle;       // when that cycle began
    double place, latency;   // frames from there to the block, and the latency of the port then
  } from;
  bool aborted;              // the callback has called abortStream()
  char *blocks[2];           // non-interleaved, as the ports: in the user buffer, or in the device buffer
  std::atomic<bool> xrun[2]; // set by the JACK xrun callback, read and cleared by callbackEvent()
  pthread_cond_t condition;
  std::atomic<int> drainCounter; // Tracks callback counts when draining; shared with the JACK process thread
  std::atomic<bool> internalDrain; // Indicates if stop is initiated from callback or not.
  bool drained;           // Set by the process thread once an external stop has drained; guarded by stream_.mutex
  std::atomic<bool> leaving; // We deactivate or close the client: a shutdown notice is perhaps not a loss.
  std::atomic<bool> noticed; // There was such a notice.
  std::atomic<bool> lost;    // The server is gone, or has thrown the client out.
  std::atomic<bool> closing; // From now on the process thread does not touch the stream, it only plays silence.
  std::atomic<int> active;   // Process callbacks that are running
  std::atomic<int> notices;  // Shutdown notices that are running
  std::function<void()> report; // Reports the loss, without the RtApiJack object.
  pthread_mutex_t *mutex; // stream_.mutex

  JackHandle()
    :client(0), cycle(0), resized(false), drainCounter(0), internalDrain(false), drained(false), leaving(false), noticed(false), lost(false), closing(false), active(0), notices(0), mutex(0) { ports[0] = 0; ports[1] = 0; xrun[0] = false; xrun[1] = false; fill[0] = fill[1] = 0; playTime = 0; from.cycle = 0; from.place = from.latency = 0; aborted = false; blocks[0] = blocks[1] = 0; }
};

std::string escapeJackPortRegex(std::string &str)
{
  const std::string need_escaping = "()[]{}*+?$^.|\\";
  std::string escaped_string;
  for (auto c : str)
  {
    if (need_escaping.find(c) !=  std::string::npos)
      escaped_string.push_back('\\');

    escaped_string.push_back(c);
  }
  return escaped_string;
}

#if !defined(__RTAUDIO_DEBUG__)
static void jackSilentError( const char * ) {};
#endif

RtApiJack :: RtApiJack( RtAudioInstanceFlags flags )
    :shouldAutoconnect_(true) {
  usesWorker_ = true;
#if !defined(__RTAUDIO_DEBUG__)
  // Turn off Jack's internal error reporting.
  if ( !( flags & RTAUDIO_NO_GLOBAL_CHANGES ) ) jack_set_error_function( &jackSilentError );
#else
  (void) flags;
#endif
}

RtApiJack :: ~RtApiJack()
{
  detachGuard();
  if ( stream_.state != STREAM_CLOSED ) closeStream();
}

void RtApiJack :: probeDevices( void )
{
  // See list of required functionality in RtApi::probeDevices().

  // See if we can become a jack client.
  jack_options_t options = (jack_options_t) ( JackNoStartServer ); //JackNullOption;
  jack_status_t *status = NULL;
  jack_client_t *client = jack_client_open( "RtApiJackProbe", options, status );
  if ( client == 0 ) {
    deviceList_.clear(); // in case the server is shutdown after a previous successful probe
    errorText_ = "RtApiJack::probeDevices: Jack server not found or connection error!";
    //error( RTAUDIO_SYSTEM_ERROR );
    error( RTAUDIO_WARNING );
    return;
  }

  const char **ports;
  std::string port, previousPort;
  unsigned int nChannels = 0, nDevices = 0;
  std::vector<std::string> portNames;
  ports = jack_get_ports( client, NULL, JACK_DEFAULT_AUDIO_TYPE, 0 );
  if ( ports ) {
    // Parse the port names up to the first colon (:).
    size_t iColon = 0;
    do {
      port = (char *) ports[ nChannels ];
      iColon = port.find(":");
      if ( iColon != std::string::npos ) {
        port = port.substr( 0, iColon );
        if ( port != previousPort ) {
          portNames.push_back( port );
          nDevices++;
          previousPort = port;
        }
      }
    } while ( ports[++nChannels] );
    free( ports );
  }

  // Fill or update the deviceList_.
  unsigned int m, n;
  for ( n=0; n<nDevices; n++ ) {
    for ( m=0; m<deviceList_.size(); m++ ) {
      if ( deviceList_[m].name == portNames[n] )
        break; // We already have this device.
    }
    if ( m == deviceList_.size() ) { // new device
      RtAudio::DeviceInfo info;
      info.name = portNames[n];
      info.uid = portNames[n];
      if ( probeDeviceInfo( info, client ) == false ) continue; // ignore if probe fails
      info.ID = currentDeviceId_++;  // arbitrary internal device ID
      deviceList_.push_back( info );
      // A callback can be registered in Jack to be notified about client
      // (dis)connections. However, this can only be done with an open client,
      // so unless we want to keep a special client open all the time, this
      // would only report (dis)connections when a stream is open. I'm not
      // going to bother for the moment.
    }
  }

  // Remove any devices left in the list that are no longer available.
  for ( std::vector<RtAudio::DeviceInfo>::iterator it=deviceList_.begin(); it!=deviceList_.end(); ) {
    for ( m=0; m<portNames.size(); m++ ) {
      if ( (*it).name == portNames[m] ) {
        ++it;
        break;
      }
    }
    if ( m == portNames.size() ) // not found so remove it from our list
      it = deviceList_.erase( it );
  }

  jack_client_close( client );

  if ( nDevices == 0 ) {
    deviceList_.clear();
    return;
  }
  
  // Jack doesn't provide default devices so call the getDefault
  // functions, which will set the first available input and output
  // devices as the defaults.
  getDefaultInputDevice();
  getDefaultOutputDevice();
}

bool RtApiJack :: probeDeviceInfo( RtAudio::DeviceInfo& info, jack_client_t *client )
{
  // Get the current jack server sample rate.
  info.sampleRates.clear();

  info.preferredSampleRate = jack_get_sample_rate( client );
  info.sampleRates.push_back( info.preferredSampleRate );

  // Count the available ports containing the client name as device
  // channels.  Jack "input ports" equal RtAudio output channels.
  unsigned int nChannels = 0;
  const char **ports = jack_get_ports( client, escapeJackPortRegex(info.name).c_str(), JACK_DEFAULT_AUDIO_TYPE, JackPortIsInput );
  if ( ports ) {
    while ( ports[ nChannels ] ) nChannels++;
    free( ports );
    info.outputChannels = nChannels;
  }

  // Jack "output ports" equal RtAudio input channels.
  nChannels = 0;
  ports = jack_get_ports( client, escapeJackPortRegex(info.name).c_str(), JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput );
  if ( ports ) {
    while ( ports[ nChannels ] ) nChannels++;
    free( ports );
    info.inputChannels = nChannels;
  }

  // The program can have left since its name was read. The caller still needs
  // the client.
  if ( info.outputChannels == 0 && info.inputChannels == 0 ) {
    errorText_ = "RtApiJack::getDeviceInfo: error determining Jack input/output channels!";
    error( RTAUDIO_WARNING );
    return false;
  }

  // If device opens for both playback and capture, we determine the channels.
  if ( info.outputChannels > 0 && info.inputChannels > 0 )
    info.duplexChannels = (info.outputChannels > info.inputChannels) ? info.inputChannels : info.outputChannels;

  // Jack always uses 32-bit floats.
  info.nativeFormats = RTAUDIO_FLOAT32;

  return true;
}

static int jackCallbackHandler( jack_nframes_t nframes, void *infoPointer )
{
  CallbackInfo *info = (CallbackInfo *) infoPointer;

  RtApiJack *object = (RtApiJack *) info->object;
  if ( object->callbackEvent( (unsigned long) nframes ) == false ) return 1;

  return 0;
}

/*
// Could be used to catch client connections but requires open client.
static void jackClientChange( const char *name, int registered, void *infoPointer )
{
  std::cout << "in jackClientChange, name = " << name << ", registered = " << registered << std::endl;
}
*/

static void jackLost( JackHandle *handle )
{
  handle->lost = true;
  // A stopStream() that waits for the end of the sound goes on at once.
  MUTEX_LOCK( handle->mutex );
  pthread_cond_signal( &handle->condition );
  MUTEX_UNLOCK( handle->mutex );
  handle->report();
}

// Called on a thread of JACK when the server ends or throws the client out,
// also while the stream is stopped.  closeStream() waits until it has
// returned, because JACK does not always do that.
static void jackShutdown( void *handlePointer )
{
  // JACK can cancel this thread at any place. Not in here, where it would
  // leave a mutex locked and closeStream() waiting.
  int before;
  pthread_setcancelstate( PTHREAD_CANCEL_DISABLE, &before );
  JackHandle *handle = (JackHandle *) handlePointer;
  handle->notices++;
  handle->noticed = true;
  if ( !handle->leaving ) jackLost( handle ); // otherwise jackDeactivate() looks at it
  handle->notices--; // the last use of the handle
  pthread_setcancelstate( before, NULL );
}

// From now on JACK does not use the handle. The process thread must have
// ended. JACK reads the function before its argument, so the argument stays.
static void jackForget( JackHandle *handle )
{
  handle->leaving = true;
  jack_on_shutdown( handle->client, NULL, (void *) handle );
  while ( handle->notices > 0 ) usleep( 500 );
}

static int jackXrun( void *infoPointer )
{
  JackHandle *handle = *((JackHandle **) infoPointer);

  if ( handle->ports[0] ) handle->xrun[0] = true;
  if ( handle->ports[1] ) handle->xrun[1] = true;

  return 0;
}

bool RtApiJack :: probeDeviceOpen( unsigned int deviceId, StreamMode mode, unsigned int channels,
                                   unsigned int firstChannel, unsigned int sampleRate,
                                   RtAudioFormat format, unsigned int *bufferSize,
                                   RtAudio::StreamOptions *options )
{
  JackHandle *handle = (JackHandle *) stream_.apiHandle;

  // Look for jack server and try to become a client (only do once per stream).
  jack_client_t *client = 0;
  if ( mode == OUTPUT || ( mode == INPUT && stream_.mode != OUTPUT ) ) {
    jack_options_t jackoptions = (jack_options_t) ( JackNoStartServer ); //JackNullOption;
    jack_status_t *status = NULL;
    if ( options && !options->streamName.empty() )
      client = jack_client_open( options->streamName.c_str(), jackoptions, status );
    else
      client = jack_client_open( "RtApiJack", jackoptions, status );
    if ( client == 0 ) {
      const char *text = "RtApiJack::probeDeviceOpen: Jack server not found or connection error!";
      errorText_ = text;
      error( RTAUDIO_WARNING );
      errorText_ = text; // openStream() reports it once more
      return FAILURE;
    }
  }
  else {
    // The handle must have been created on an earlier pass.
    client = handle->client;
  }
  // After an error, closeStream() closes the client of an earlier pass.
  auto closeNewClient = [handle, client] { if ( handle == 0 ) jack_client_close( client ); };

  std::string deviceName;
  for ( unsigned int m=0; m<deviceList_.size(); m++ ) {
    if ( deviceList_[m].ID == deviceId ) {
      deviceName = deviceList_[m].name;
      break;
    }
  }

  if ( deviceName.empty() ) {
    closeNewClient();
    errorText_ = "RtApiJack::probeDeviceOpen: device ID is invalid!";
    return FAILURE;
  }

  unsigned long flag = JackPortIsInput;
  if ( mode == INPUT ) flag = JackPortIsOutput;

  const char **ports;
  if ( ! (options && (options->flags & RTAUDIO_JACK_DONT_CONNECT)) ) {
    // Count the available ports containing the client name as device
    // channels.  Jack "input ports" equal RtAudio output channels.
    unsigned int nChannels = 0;
    ports = jack_get_ports( client, escapeJackPortRegex(deviceName).c_str(), JACK_DEFAULT_AUDIO_TYPE, flag );
    if ( ports ) {
      while ( ports[ nChannels ] ) nChannels++;
      free( ports );
    }
    // Compare the jack ports for specified client to the requested number of channels.
    if ( nChannels < (channels + firstChannel) ) {
      closeNewClient();
      errorStream_ << "RtApiJack::probeDeviceOpen: requested number of channels (" << channels << ") + offset (" << firstChannel << ") not found for specified device (" << deviceName << ").";
      errorText_ = errorStream_.str();
      return FAILURE;
    }
  }

  // Check the jack server sample rate.
  unsigned int jackRate = jack_get_sample_rate( client );
  if ( sampleRate != jackRate ) {
    closeNewClient();
    errorStream_ << "RtApiJack::probeDeviceOpen: the requested sample rate (" << sampleRate << ") is different than the JACK server rate (" << jackRate << ").";
    errorText_ = errorStream_.str();
    return FAILURE;
  }
  stream_.sampleRate = jackRate;

  // Get the latency of the JACK port.
  ports = jack_get_ports( client, escapeJackPortRegex(deviceName).c_str(), JACK_DEFAULT_AUDIO_TYPE, flag );
  if ( ports && ports[ firstChannel ] ) {
    // Added by Ge Wang
    jack_latency_callback_mode_t cbmode = (mode == INPUT ? JackCaptureLatency : JackPlaybackLatency);
    // the range (usually the min and max are equal)
    jack_latency_range_t latrange; latrange.min = latrange.max = 0;
    // get the latency range
    jack_port_get_latency_range( jack_port_by_name( client, ports[firstChannel] ), cbmode, &latrange );
    // be optimistic, use the min!
    stream_.latency[mode] = latrange.min;
    //stream_.latency[mode] = jack_port_get_latency( jack_port_by_name( client, ports[ firstChannel ] ) );
  }
  free( ports );

  // The jack server always uses 32-bit floating-point data.
  stream_.deviceFormat[mode] = RTAUDIO_FLOAT32;
  stream_.userFormat = format;

  if ( options && options->flags & RTAUDIO_NONINTERLEAVED ) stream_.userInterleaved = false;
  else stream_.userInterleaved = true;

  // Jack always uses non-interleaved buffers.
  stream_.deviceInterleaved[mode] = false;

  // Jack always provides host byte-ordered data.
  stream_.doByteSwap[mode] = false;

  // Get the buffer size.  The buffer size and number of buffers
  // (periods) is set when the jack server is started.
  // It can change before the second direction is opened, which keeps the first one.
  if ( stream_.mode == UNINITIALIZED ) stream_.bufferSize = (int) jack_get_buffer_size( client );
  *bufferSize = stream_.bufferSize;

  stream_.nDeviceChannels[mode] = channels;
  stream_.nUserChannels[mode] = channels;

  // Set flags for buffer conversion.
  stream_.doConvertBuffer[mode] = false;
  if ( stream_.userFormat != stream_.deviceFormat[mode] )
    stream_.doConvertBuffer[mode] = true;
  if ( stream_.userInterleaved != stream_.deviceInterleaved[mode] &&
       stream_.nUserChannels[mode] > 1 )
    stream_.doConvertBuffer[mode] = true;

  // Allocate our JackHandle structure for the stream.
  if ( handle == 0 ) {
    try {
      handle = new JackHandle;
    }
    catch ( std::bad_alloc& ) {
      closeNewClient();
      errorText_ = "RtApiJack::probeDeviceOpen: error allocating JackHandle memory.";
      goto error;
    }

    handle->client = client;
    const std::shared_ptr<StreamGuard> guard = guard_;
    const unsigned long stream = guard_->stream;
    handle->report = [guard, stream] { reportLostDevice( guard, stream ); };
    handle->mutex = &stream_.mutex;

    pthread_condattr_t conditionAttr;
    pthread_condattr_init( &conditionAttr );
#if !defined( __APPLE__ ) // which waits for a time from now instead
    pthread_condattr_setclock( &conditionAttr, CLOCK_MONOTONIC ); // stopStream() waits with a timeout
#endif
    int conditionError = pthread_cond_init( &handle->condition, &conditionAttr );
    pthread_condattr_destroy( &conditionAttr );
    if ( conditionError ) {
      errorText_ = "RtApiJack::probeDeviceOpen: error initializing pthread condition variable.";
      goto error;
    }
    stream_.apiHandle = (void *) handle;
  }
  handle->deviceName[mode] = deviceName;

  // Allocate necessary internal buffers.
  unsigned long bufferBytes;
  bufferBytes = stream_.nUserChannels[mode] * *bufferSize * formatBytes( stream_.userFormat );
  stream_.userBuffer[mode] = (char *) calloc( bufferBytes, 1 );
  if ( stream_.userBuffer[mode] == NULL ) {
    errorText_ = "RtApiJack::probeDeviceOpen: error allocating user buffer memory.";
    goto error;
  }

  handle->blocks[mode] = stream_.userBuffer[mode];
  if ( stream_.doConvertBuffer[mode] ) {
    // A duplex stream has a part for each direction, the output first.
    const bool second = mode == INPUT && stream_.mode == OUTPUT && stream_.doConvertBuffer[0];
    const size_t blockBytes = (size_t) *bufferSize * sizeof( jack_default_audio_sample_t );
    const size_t outputBytes = second ? stream_.nDeviceChannels[0] * blockBytes : 0;
    if ( stream_.deviceBuffer ) free( stream_.deviceBuffer );
    stream_.deviceBuffer = (char *) calloc( outputBytes + stream_.nDeviceChannels[mode] * blockBytes, 1 );
    if ( stream_.deviceBuffer == NULL ) {
      errorText_ = "RtApiJack::probeDeviceOpen: error allocating device buffer memory.";
      goto error;
    }
    if ( second ) handle->blocks[0] = stream_.deviceBuffer;
    handle->blocks[mode] = stream_.deviceBuffer + outputBytes;
  }

  // Allocate memory for the Jack ports (channels) identifiers.
  handle->ports[mode] = (jack_port_t **) malloc ( sizeof (jack_port_t *) * channels );
  if ( handle->ports[mode] == NULL )  {
    errorText_ = "RtApiJack::probeDeviceOpen: error allocating port memory.";
    goto error;
  }

  stream_.channelOffset[mode] = firstChannel;
  stream_.state = STREAM_STOPPED;
  stream_.callbackInfo.object = (void *) this;

  if ( stream_.mode == OUTPUT && mode == INPUT )
    // We had already set up the stream for output.
    stream_.mode = DUPLEX;
  else {
    stream_.mode = mode;
    jack_set_process_callback( handle->client, jackCallbackHandler, (void *) &stream_.callbackInfo );
    jack_set_xrun_callback( handle->client, jackXrun, (void *) &stream_.apiHandle );
    jack_on_shutdown( handle->client, jackShutdown, (void *) handle );
    //jack_set_client_registration_callback( handle->client, jackClientChange, (void *) &stream_.callbackInfo );
  }

  // Register our ports.
  char label[64];
  if ( mode == OUTPUT ) {
    for ( unsigned int i=0; i<stream_.nUserChannels[0]; i++ ) {
      snprintf( label, 64, "outport %d", i );
      handle->ports[0][i] = jack_port_register( handle->client, (const char *)label,
                                                JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput, 0 );
    }
  }
  else {
    for ( unsigned int i=0; i<stream_.nUserChannels[1]; i++ ) {
      snprintf( label, 64, "inport %d", i );
      handle->ports[1][i] = jack_port_register( handle->client, (const char *)label,
                                                JACK_DEFAULT_AUDIO_TYPE, JackPortIsInput, 0 );
    }
  }

  // Setup the buffer conversion information structure.  We don't use
  // buffers to do channel offsets, so we override that parameter
  // here.
  if ( stream_.doConvertBuffer[mode] ) setConvertInfo( mode, 0 );

  if ( options && options->flags & RTAUDIO_JACK_DONT_CONNECT ) shouldAutoconnect_ = false;

  return SUCCESS;

 error:
  if ( handle ) {
    jackForget( handle );
    jack_client_close( handle->client );
    pthread_cond_destroy( &handle->condition );

    if ( handle->ports[0] ) free( handle->ports[0] );
    if ( handle->ports[1] ) free( handle->ports[1] );

    delete handle;
    stream_.apiHandle = 0;
  }

  for ( int i=0; i<2; i++ ) {
    if ( stream_.userBuffer[i] ) {
      free( stream_.userBuffer[i] );
      stream_.userBuffer[i] = 0;
    }
  }

  if ( stream_.deviceBuffer ) {
    free( stream_.deviceBuffer );
    stream_.deviceBuffer = 0;
  }

  return FAILURE;
}

// JACK cancels the process thread, even in the middle of the callback of
// the user. So let that return before, and start no other.
static void jackQuiet( JackHandle *handle )
{
  handle->closing = true;
  while ( handle->active > 0 ) usleep( 500 );
}

// Not for the process thread, which JACK would cancel and wait for.
static void jackDeactivate( JackHandle *handle )
{
  jackQuiet( handle );
  handle->leaving = true;
  const int result = jack_deactivate( handle->client );
  handle->leaving = false;
  // The thread is gone, perhaps from a cycle that it did not finish.
  handle->active = 0;

  // JACK 2 can call jackShutdown() for the end of its thread although the
  // server is there, and it never calls it again. So ask the server.
  if ( ( result != 0 || handle->noticed ) && !handle->lost ) {
    if ( jack_recompute_total_latencies( handle->client ) != 0 ) jackLost( handle );
    else {
      handle->noticed = false;
      jack_on_shutdown( handle->client, jackShutdown, (void *) handle );
    }
  }
}

void RtApiJack :: closeStream( void )
{
  if ( guard_->inCallback() ) { // this thread would wait for its own end
    errorText_ = "RtApiJack::closeStream(): the stream cannot be closed by its own callback.";
    error( RTAUDIO_WARNING );
    return;
  }

  StreamLock lock( guard_ );
  if ( stream_.state == STREAM_CLOSED ) {
    errorText_ = "RtApiJack::closeStream(): no open stream to close!";
    error( RTAUDIO_WARNING );
    return;
  }

  JackHandle *handle = (JackHandle *) stream_.apiHandle;
  if ( handle ) {
    handle->leaving = true;
    jackQuiet( handle );
    if ( stream_.state == STREAM_RUNNING || stream_.state == STREAM_STOPPING )
      jack_deactivate( handle->client );
    jackForget( handle );

    if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX ) {
      for ( unsigned int i=0; i<stream_.nUserChannels[0]; i++ )
        jack_port_unregister( handle->client, handle->ports[0][i] );
    }
    if ( stream_.mode == INPUT || stream_.mode == DUPLEX ) {
      for ( unsigned int i=0; i<stream_.nUserChannels[1]; i++ )
        jack_port_unregister( handle->client, handle->ports[1][i] );
    }
    jack_client_close( handle->client );
    
    if ( handle->ports[0] ) free( handle->ports[0] );
    if ( handle->ports[1] ) free( handle->ports[1] );
    pthread_cond_destroy( &handle->condition );
    delete handle;
    stream_.apiHandle = 0;
  }

  for ( int i=0; i<2; i++ ) {
    if ( stream_.userBuffer[i] ) {
      free( stream_.userBuffer[i] );
      stream_.userBuffer[i] = 0;
    }
  }

  if ( stream_.deviceBuffer ) {
    free( stream_.deviceBuffer );
    stream_.deviceBuffer = 0;
  }

  clearStreamInfo();
}

// Some versions of JACK call jackShutdown() for this.
RtAudioErrorType RtApiJack :: startStream( void )
{
  StreamLock lock( guard_ );
  // The callback asked for a stop, and the thread for it did not run yet.
  if ( stream_.state == STREAM_STOPPING ) stopStream();

  if ( stream_.state != STREAM_STOPPED ) {
    if ( stream_.state == STREAM_RUNNING )
      errorText_ = "RtApiJack::startStream(): the stream is already running!";
    else if ( stream_.state == STREAM_STOPPING || stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiJack::startStream(): the stream is stopping or closed!";
    return error( RTAUDIO_WARNING );
  }

  /*
  #if defined( HAVE_GETTIMEOFDAY )
  gettimeofday( &stream_.lastTickTimestamp, NULL );
  #endif
  */

  JackHandle *handle = (JackHandle *) stream_.apiHandle;
  if ( handle->lost ) return deviceIsLost(); // reported on its own

  // Reset the drain state before jack_activate(), so the process thread
  // never sees these being written concurrently.
  handle->drainCounter = 0;
  handle->internalDrain = false;
  handle->cycle = handle->fill[0] = handle->fill[1] = 0;
  handle->aborted = false;
  handle->closing = false;
  MUTEX_LOCK( &stream_.mutex );
  handle->drained = false;
  MUTEX_UNLOCK( &stream_.mutex );

  const char **ports = NULL;
  int result = jack_activate( handle->client );
  if ( result ) {
    errorText_ = "RtApiJack::startStream(): unable to activate JACK client!";
    goto unlock;
  }

  // Get the list of available ports.
  if ( shouldAutoconnect_ && (stream_.mode == OUTPUT || stream_.mode == DUPLEX) ) {
    ports = jack_get_ports( handle->client, escapeJackPortRegex(handle->deviceName[0]).c_str(), JACK_DEFAULT_AUDIO_TYPE, JackPortIsInput);
    if ( ports == NULL) {
      errorText_ = "RtApiJack::startStream(): error determining available JACK input ports!";
      result = 1;
      goto unlock;
    }

    // Now make the port connections.  Since RtAudio wasn't designed to
    // allow the user to select particular channels of a device, we'll
    // just open the first "nChannels" ports with offset.
    for ( unsigned int i=0; i<stream_.nUserChannels[0]; i++ ) {
      result = 1;
      if ( ports[ stream_.channelOffset[0] + i ] )
        result = jack_connect( handle->client, jack_port_name( handle->ports[0][i] ), ports[ stream_.channelOffset[0] + i ] );
      if ( result ) {
        free( ports );
        errorText_ = "RtApiJack::startStream(): error connecting output ports!";
        goto unlock;
      }
    }
    free(ports);
  }

  if ( shouldAutoconnect_ && (stream_.mode == INPUT || stream_.mode == DUPLEX) ) {
    ports = jack_get_ports( handle->client, escapeJackPortRegex(handle->deviceName[1]).c_str(), JACK_DEFAULT_AUDIO_TYPE, JackPortIsOutput );
    if ( ports == NULL) {
      errorText_ = "RtApiJack::startStream(): error determining available JACK output ports!";
      result = 1;
      goto unlock;
    }

    // Now make the port connections.  See note above.
    for ( unsigned int i=0; i<stream_.nUserChannels[1]; i++ ) {
      result = 1;
      if ( ports[ stream_.channelOffset[1] + i ] )
        result = jack_connect( handle->client, ports[ stream_.channelOffset[1] + i ], jack_port_name( handle->ports[1][i] ) );
      if ( result ) {
        free( ports );
        errorText_ = "RtApiJack::startStream(): error connecting input ports!";
        goto unlock;
      }
    }
    free(ports);
  }

  guard_->run++;
  stream_.state = STREAM_RUNNING;

 unlock:
  if ( result == 0 ) return RTAUDIO_NO_ERROR;
  jackDeactivate( handle );
  if ( handle->lost ) return deviceIsLost();
  return error( RTAUDIO_SYSTEM_ERROR );
}

// Called from the JACK process thread to wake a stopStream() that is
// waiting for the output to drain.
static void jackSignalDrained( JackHandle *handle, pthread_mutex_t *mutex )
{
  MUTEX_LOCK( mutex );
  handle->drained = true;
  pthread_cond_signal( &handle->condition );
  MUTEX_UNLOCK( mutex );
}

RtAudioErrorType RtApiJack :: deviceIsLost( void )
{
  errorText_ = "RtApiJack: the JACK server is gone.";
  errorText_.clear();
  return RTAUDIO_DEVICE_DISCONNECT;
}

RtAudioErrorType  RtApiJack :: stopStream( void )
{
  StreamLock lock( guard_ );
  if ( stream_.state != STREAM_RUNNING && stream_.state != STREAM_STOPPING ) {
    if ( stream_.state == STREAM_STOPPED )
      errorText_ = "RtApiJack::stopStream(): the stream is already stopped!";
    else if ( stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiJack::stopStream(): the stream is closed!";
    return error( RTAUDIO_WARNING );
  }

  JackHandle *handle = (JackHandle *) stream_.apiHandle;
  if ( guard_->inCallback() ) { // the same as if the callback returned 1
    int expected = 0;
    if ( handle->drainCounter.compare_exchange_strong( expected, 1 ) ) handle->internalDrain = true;
    return RTAUDIO_NO_ERROR;
  }

  if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX ) {

    // The process thread signals under stream_.mutex once the output
    // has drained.  Wait on a predicate so that a spurious wakeup, or a
    // signal sent before we start waiting, cannot be missed.  The wait
    // is bounded in case the process callback stops being called (for
    // example a stalled server); jack_deactivate() follows either way.
    // The mutex must be released before jack_deactivate(), which waits
    // for the process callback to return.
    int expected = 0;
    MUTEX_LOCK( &stream_.mutex );
    if ( handle->drainCounter.compare_exchange_strong( expected, 2 ) ) {
      double seconds = 1.0 + 20.0 * stream_.bufferSize / ( stream_.sampleRate ? stream_.sampleRate : 1 );
      struct timespec deadline;
      clock_gettime( CLOCK_MONOTONIC, &deadline );
      deadline.tv_sec += (time_t) seconds;
      deadline.tv_nsec += (long) ( ( seconds - (time_t) seconds ) * 1e9 );
      if ( deadline.tv_nsec >= 1000000000L ) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000L; }
      while ( !handle->drained && !handle->lost ) {
#if defined( __APPLE__ )
        struct timespec now;
        clock_gettime( CLOCK_MONOTONIC, &now );
        now.tv_sec = deadline.tv_sec - now.tv_sec;
        now.tv_nsec = deadline.tv_nsec - now.tv_nsec;
        if ( now.tv_nsec < 0 ) { now.tv_sec--; now.tv_nsec += 1000000000L; }
        if ( now.tv_sec < 0 || pthread_cond_timedwait_relative_np( &handle->condition, &stream_.mutex, &now ) != 0 )
#else
        if ( pthread_cond_timedwait( &handle->condition, &stream_.mutex, &deadline ) != 0 )
#endif
          break; // timed out (or failed): deactivate anyway
      }
    }
    MUTEX_UNLOCK( &stream_.mutex );
  }

  jackDeactivate( handle );
  stream_.state = STREAM_STOPPED;
  if ( handle->lost ) return deviceIsLost();
  return RTAUDIO_NO_ERROR;
}

RtAudioErrorType RtApiJack :: abortStream( void )
{
  StreamLock lock( guard_ );
  if ( stream_.state != STREAM_RUNNING ) {
    if ( stream_.state == STREAM_STOPPED )
      errorText_ = "RtApiJack::abortStream(): the stream is already stopped!";
    else if ( stream_.state == STREAM_STOPPING || stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiJack::abortStream(): the stream is stopping or closed!";
    return error( RTAUDIO_WARNING );
  }

  JackHandle *handle = (JackHandle *) stream_.apiHandle;
  if ( guard_->inCallback() ) { // the same as if the callback returned 2
    handle->aborted = true;
    if ( handle->drainCounter.exchange( 2 ) != 0 ) jackSignalDrained( handle, &stream_.mutex );
    stopFromCallback();
    return RTAUDIO_NO_ERROR;
  }

  // Skip the drain, unless a drain or stop is already in progress.
  int expected = 0;
  handle->drainCounter.compare_exchange_strong( expected, 2 );

  return stopStream();
}

// JACK leaves the buffer of an output port as it was, so a cycle in which
// the stream gives nothing would repeat an old one.
static void jackSilence( JackHandle *handle, unsigned int channels, unsigned long nframes )
{
  for ( unsigned int i=0; i<channels; i++ ) {
    void *buffer = jack_port_get_buffer( handle->ports[0][i], (jack_nframes_t) nframes );
    if ( buffer ) memset( buffer, 0, nframes * sizeof( jack_default_audio_sample_t ) );
  }
}

bool RtApiJack :: callbackEvent( unsigned long nframes )
{
  JackHandle *handle = (JackHandle *) stream_.apiHandle;
  const unsigned int outputs = stream_.mode == INPUT ? 0 : stream_.nUserChannels[0];
  bool result = SUCCESS;
  handle->active++;
  if ( handle->closing ) jackSilence( handle, outputs, nframes );
  else {
    CallbackScope scope( *guard_ );
    bool written = false;
    result = processBuffer( nframes, written );
    if ( !written ) jackSilence( handle, outputs, nframes );
  }
  handle->active--;
  return result;
}

// The time at which this cycle began, in microseconds, or zero.
static jack_time_t jackCycle( jack_client_t *client )
{
  jack_nframes_t frame;
  jack_time_t begin, end;
  float period;
  return jack_get_cycle_times( client, &frame, &begin, &end, &period ) == 0 ? begin : 0;
}

RtAudio::StreamTimestamps RtApiJack :: getStreamTimestamps( void ) const
{
  return guard_->readTimes( [this]( RtAudio::StreamTimestamps &times ) {
    const JackHandle *handle = (const JackHandle *) stream_.apiHandle;
    // On most systems the clock of JACK is the steady clock, in microseconds.
    // JACK can be built with another one, so compare the two now.
    const unsigned long long before = steadyNanoseconds(), jack = jack_get_time() * 1000ull, after = steadyNanoseconds();
    const bool same = jack + 1000 > before && jack <= after;
    const double offset = same ? 0 : (double) (long long) ( before - jack ) + 0.5 * (double) ( after - before );

    const jack_time_t begin = jackCycle( handle->client );
    const double frame = 1e9 / stream_.sampleRate;
    jack_latency_range_t latency;
    if ( stream_.mode != INPUT ) {
      jack_port_get_latency_range( handle->ports[0][0], JackPlaybackLatency, &latency );
      setTime( times.hasOutputTime, times.outputTime, begin * 1000ull,
               offset + ( latency.max + handle->playTime ) * frame );
    }
    if ( stream_.mode != OUTPUT && handle->resized )
      setTime( times.hasInputTime, times.inputTime, handle->from.cycle * 1000ull,
               offset - ( handle->from.latency - handle->from.place ) * frame );
    else if ( stream_.mode != OUTPUT ) {
      jack_port_get_latency_range( handle->ports[1][0], JackCaptureLatency, &latency );
      setTime( times.hasInputTime, times.inputTime, begin * 1000ull, offset - latency.max * frame );
    }
  } );
}

static jack_default_audio_sample_t *jackPort( JackHandle *handle, int side, unsigned int channel, unsigned int nframes )
{
  return (jack_default_audio_sample_t *) jack_port_get_buffer( handle->ports[side][channel], nframes );
}

// Copies frames from the block of the output to its ports, or from the ports of the input to its block.
static void jackCopy( JackHandle *handle, int side, unsigned int channels, unsigned int size, unsigned int blockOffset,
                      unsigned int nframes, unsigned int offset, unsigned int frames )
{
  for ( unsigned int i=0; frames && i<channels; i++ ) {
    jack_default_audio_sample_t *block = (jack_default_audio_sample_t *) handle->blocks[side] + (size_t) i * size + blockOffset;
    jack_default_audio_sample_t *port = jackPort( handle, side, i, nframes ) + offset;
    if ( side == 0 ) memcpy( port, block, frames * sizeof( *block ) );
    else memcpy( block, port, frames * sizeof( *block ) );
  }
}

// "written" becomes true when the output ports have got their samples.
bool RtApiJack :: processBuffer( unsigned long nframes, bool &written )
{
  const unsigned long run = guard_->run;
  if ( stream_.state == STREAM_STOPPED || stream_.state == STREAM_STOPPING ) return SUCCESS;
  if ( stream_.state == STREAM_CLOSED ) {
    errorText_ = "RtApiJack::callbackEvent(): the stream is closed ... this shouldn't happen!";
    error( RTAUDIO_WARNING );
    return FAILURE;
  }

  RunScope scopeOfRun( *guard_, stream_.state, run );
  if ( !scopeOfRun.runs() ) return SUCCESS;
  CallbackInfo *info = (CallbackInfo *) &stream_.callbackInfo;
  JackHandle *handle = (JackHandle *) stream_.apiHandle;

  // Check if we were draining the stream and signal is finished.
  if ( handle->drainCounter > 3 ) {
    int expected = 4;
    if ( !handle->drainCounter.compare_exchange_strong( expected, 5 ) )
      return SUCCESS; // already handled for this stop

    if ( handle->internalDrain == true )
      stopFromCallback();
    else // external call to stopStream(), which is waiting for this
      jackSignalDrained( handle, &stream_.mutex );
    return SUCCESS;
  }

  const bool hasOutput = stream_.mode != INPUT, hasInput = stream_.mode != OUTPUT;
  const unsigned int size = stream_.bufferSize, count = (unsigned int) nframes;
  unsigned int *fill = handle->fill;
  jack_latency_range_t latency;
  if ( count != size ) handle->resized = true;
  // The frames can wait for a later cycle then, which can have another time and
  // another latency.
  jack_time_t begin = 0;
  if ( hasInput && handle->resized ) {
    begin = jackCycle( handle->client );
    jack_port_get_latency_range( handle->ports[1][0], JackCaptureLatency, &latency );
    stream_.latency[1] = latency.max;
  }
  const auto blockBegins = [&]( double place ) {
    handle->from.cycle = begin;
    handle->from.place = place;
    handle->from.latency = latency.max;
  };
  if ( count != handle->cycle ) {
    handle->cycle = count;
    if ( hasInput && hasOutput ) {
      // With this reserve, a whole block of input is there each time when the
      // output needs one. It is always less than one block, and none if the
      // server has the buffer size of the stream.
      unsigned int step = size, other = count;
      while ( other ) { const unsigned int rest = step % other; step = other; other = rest; }
      const unsigned int reserve = size - step + fill[0] % step;
      if ( fill[0] + fill[1] < reserve ) {
        // Silence, in front, so that the time of the block fits every frame that waits.
        const unsigned int missing = reserve - fill[0] - fill[1];
        for ( unsigned int i=0; i<stream_.nDeviceChannels[1]; i++ ) {
          jack_default_audio_sample_t *block = (jack_default_audio_sample_t *) handle->blocks[1] + (size_t) i * size;
          memmove( block + missing, block, fill[1] * sizeof( *block ) );
          memset( block, 0, missing * sizeof( *block ) );
        }
        if ( fill[1] == 0 ) blockBegins( 0 );
        handle->from.place -= missing;
        fill[1] += missing;
      }
    }
  }
  if ( hasOutput && handle->resized ) { // so it is not the one of openStream() any more
    jack_latency_range_t playback;
    jack_port_get_latency_range( handle->ports[0][0], JackPlaybackLatency, &playback );
    stream_.latency[0] = playback.max + ( hasInput ? fill[0] + fill[1] : 0 );
  }

  unsigned int in = 0, out = 0; // frames of this cycle that are done
  bool called = false;
  for ( ;; ) {
    if ( hasInput && handle->drainCounter == 0 ) { // don't bother draining input
      const unsigned int frames = std::min( count - in, size - fill[1] );
      if ( fill[1] == 0 && handle->resized ) blockBegins( in );
      jackCopy( handle, 1, stream_.nDeviceChannels[1], size, fill[1], count, in, frames );
      in += frames;
      fill[1] += frames;
    }
    if ( hasOutput ) {
      const unsigned int frames = std::min( count - out, fill[0] );
      jackCopy( handle, 0, stream_.nDeviceChannels[0], size, size - fill[0], count, out, frames );
      out += frames;
      fill[0] -= frames;
    }
    if ( handle->drainCounter != 0 || ( hasInput ? fill[1] < size : out == count ) ) break;

    // A block of the input is full, and the one of the output is played.
    if ( hasInput && stream_.doConvertBuffer[1] )
      convertBuffer( stream_.userBuffer[1], handle->blocks[1], stream_.convertInfo[1] );
    handle->playTime = out;

    RtAudioCallback callback = info->callback;
    double streamTime = getStreamTime();
    RtAudioStreamStatus status = 0;
    if ( stream_.mode != INPUT && handle->xrun[0] == true ) {
      status |= RTAUDIO_OUTPUT_UNDERFLOW;
      handle->xrun[0] = false;
    }
    if ( stream_.mode != OUTPUT && handle->xrun[1] == true ) {
      status |= RTAUDIO_INPUT_OVERFLOW;
      handle->xrun[1] = false;
    }
    int cbReturnValue;
    {
      TimesScope times( *guard_ );
      cbReturnValue = callback( stream_.userBuffer[0], stream_.userBuffer[1],
                                stream_.bufferSize, streamTime, status, info->userData );
    }
    called = true;
    fill[1] = 0;
    if ( handle->aborted ) return SUCCESS; // it has perhaps given no output
    if ( cbReturnValue == 2 ) {
      // If an external stopStream() started a drain meanwhile, it is
      // waiting; we are aborting, so wake it now.
      if ( handle->drainCounter.exchange( 2 ) != 0 )
        jackSignalDrained( handle, &stream_.mutex );
      stopFromCallback();
      return SUCCESS;
    }
    else if ( cbReturnValue == 1 ) {
      // An external stopStream() may already have started a drain; keep it.
      int expected = 0;
      if ( handle->drainCounter.compare_exchange_strong( expected, 1 ) )
        handle->internalDrain = true;
    }
    if ( hasOutput ) {
      if ( stream_.doConvertBuffer[0] )
        convertBuffer( handle->blocks[0], stream_.userBuffer[0], stream_.convertInfo[0] );
      fill[0] = size;
    }
    RtApi::tickStreamTime();
  }

  if ( hasOutput ) { // and silence for the rest
    for ( unsigned int i=0; out<count && i<stream_.nDeviceChannels[0]; i++ )
      memset( jackPort( handle, 0, i, count ) + out, 0, ( count - out ) * sizeof( jack_default_audio_sample_t ) );
    written = true;
  }

  // The drain goes on when all output of the callback is played.
  if ( handle->drainCounter && fill[0] == 0 ) {
    handle->drainCounter++;
    if ( !called ) RtApi::tickStreamTime();
  }
  return SUCCESS;
}
  //******************** End of __UNIX_JACK__ *********************//
#endif

#if defined(__WINDOWS_ASIO__) // ASIO API on Windows

// The ASIO API is designed around a callback scheme, so this
// implementation is similar to that used for OS-X CoreAudio and unix
// Jack.  The primary constraint with ASIO is that it only allows
// access to a single driver at a time.  Thus, it is not possible to
// have more than one simultaneous RtAudio stream.
//
// This implementation also requires a number of external ASIO files
// and a few global variables.  The ASIO callback scheme does not
// allow for the passing of user data, so we must create a global
// pointer to our callbackInfo structure.
//
// On unix systems, we make use of a pthread condition variable.
// Since there is no equivalent in Windows, I hacked something based
// on information found in
// http://www.cs.wustl.edu/~schmidt/win32-cv-1.html.

#include "asiosys.h"
#include "asio.h"
#include "iasiothiscallresolver.h"
#include "asiodrivers.h"
#include <cmath>

static AsioDrivers drivers;
static ASIOCallbacks asioCallbacks;
static ASIODriverInfo driverInfo;
static CallbackInfo *asioCallbackInfo;
static bool asioXRun;
static bool streamOpen = false; // Tracks whether any instance of RtAudio has a stream open

struct AsioHandle {
  std::atomic<int> drainCounter;   // Tracks callback counts when draining. Who raises it from 0 does the stop.
  std::atomic<bool> internalDrain; // Indicates if stop is initiated from callback or not.
  ASIOBufferInfo *bufferInfos;
  HANDLE condition;

  AsioHandle()
    :drainCounter(0), internalDrain(false), bufferInfos(0) {}
};

// Function declarations (definitions at end of section)
static const char* getAsioErrorString( ASIOError result );
static void sampleRateChanged( ASIOSampleRate sRate );
static long asioMessages( long selector, long value, void* message, double* opt );
static void bufferSwitch( long index, ASIOBool processNow );
static ASIOTime *bufferSwitchTimeInfo( ASIOTime *timeInfo, long index, ASIOBool processNow );

RtApiAsio :: RtApiAsio()
  : stopThread_( NULL )
{
  // ASIO cannot run on a multi-threaded apartment. You can call
  // CoInitialize beforehand, but it must be for apartment threading
  // (in which case, CoInitilialize will return S_FALSE here).
  coInitialized_ = false;
  HRESULT hr = CoInitialize( NULL ); 
  if ( FAILED(hr) ) {
    errorText_ = "RtApiAsio::ASIO requires a single-threaded apartment. Call CoInitializeEx(0,COINIT_APARTMENTTHREADED)";
    error( RTAUDIO_WARNING );
  }
  coInitialized_ = true;

  // Check whether another RtAudio instance has an ASIO stream open.
  if ( streamOpen ) {
    errorText_ = "RtApiAsio(): Another RtAudio ASIO stream is open, functionality may be limited.";
    error( RTAUDIO_WARNING );
  }
  else
    drivers.removeCurrentDriver();

  driverInfo.asioVersion = 2;

  // See note in DirectSound implementation about GetDesktopWindow().
  driverInfo.sysRef = GetForegroundWindow();
}

RtApiAsio :: ~RtApiAsio()
{
  if ( stream_.state != STREAM_CLOSED ) closeStream();
  // An error callback can have closed the stream before the handle was here.
  if ( const HANDLE thread = stopThread_.exchange( NULL ) ) CloseHandle( thread );
  if ( coInitialized_ ) CoUninitialize();
}

void RtApiAsio :: probeDevices( void )
{
  // See list of required functionality in RtApi::probeDevices().

  if ( streamOpen ) {
    errorText_ = "RtApiAsio::probeDevices: Another RtAudio ASIO stream is open, cannot probe devices.";
    error( RTAUDIO_WARNING );
    return;
  }
    
  unsigned int nDevices = drivers.asioGetNumDev();
  if ( nDevices == 0 ) {
    deviceList_.clear();
    return;
  }

  char tmp[32];
  std::vector< std::string > driverNames;
  unsigned int n, m;
  for ( n=0; n<nDevices; n++ ) {
    ASIOError result = drivers.asioGetDriverName( (int) n, tmp, 32 );
    if ( result != ASE_OK ) {
      errorStream_ << "RtApiAsio::probeDevices: unable to get driver name (" << getAsioErrorString( result ) << ").";
      errorText_ = errorStream_.str();
      error( RTAUDIO_WARNING );
      continue;
    }
    driverNames.push_back( tmp );
    for ( m=0; m<deviceList_.size(); m++ ) {
      if ( deviceList_[m].name == driverNames.back() )
        break; // We already have this device.
    }
    if ( m == deviceList_.size() ) { // new device
      RtAudio::DeviceInfo info;
      info.name = driverNames.back();
      if ( probeDeviceInfo( info ) == false ) continue; // ignore if probe fails
      info.ID = currentDeviceId_++;  // arbitrary internal device ID
      CLSID clsid; // the class of the driver, which stays when its name changes
      OLECHAR text[40];
      if ( drivers.asioGetDriverCLSID( (int) n, &clsid ) == 0 && StringFromGUID2( clsid, text, 40 ) > 0 )
        for ( const OLECHAR *c=text; *c; c++ ) info.uid += (char) *c;
      deviceList_.push_back( info );
    }
  }

  // Remove any devices left in the list that are no longer available.
  for ( std::vector<RtAudio::DeviceInfo>::iterator it=deviceList_.begin(); it!=deviceList_.end(); ) {
    for ( m=0; m<driverNames.size(); m++ ) {
      if ( (*it).name == driverNames[m] ) {
        ++it;
        break;
      }
    }
    if ( m == driverNames.size() ) // not found so remove it from our list
      it = deviceList_.erase( it );
  }

  // Asio doesn't provide default devices so call the getDefault
  // functions, which will set the first available input and output
  // devices as the defaults. Don't call getDefaultXXXDevice if
  // deviceList is empty.
  if(deviceList_.size() > 0)
  {
    getDefaultInputDevice();
    getDefaultOutputDevice();
  }
}

bool RtApiAsio :: probeDeviceInfo( RtAudio::DeviceInfo &info )
{
  if ( !drivers.loadDriver( const_cast<char *>(info.name.c_str()) ) ) {
    errorStream_ << "RtApiAsio::probeDeviceInfo: unable to load driver (" << info.name << ").";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  ASIOError result = ASIOInit( &driverInfo );
  if ( result != ASE_OK ) {
    drivers.removeCurrentDriver();
    errorStream_ << "RtApiAsio::probeDeviceInfo: error (" << getAsioErrorString( result ) << ") initializing driver (" << info.name << ").";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  // Determine the device channel information.
  long inputChannels, outputChannels;
  result = ASIOGetChannels( &inputChannels, &outputChannels );
  if ( result != ASE_OK ) {
    ASIOExit();
    drivers.removeCurrentDriver();
    errorStream_ << "RtApiAsio::probeDeviceInfo: error (" << getAsioErrorString( result ) << ") getting channel count (" << info.name << ").";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  info.outputChannels = outputChannels;
  info.inputChannels = inputChannels;
  if ( info.outputChannels > 0 && info.inputChannels > 0 )
    info.duplexChannels = (info.outputChannels > info.inputChannels) ? info.inputChannels : info.outputChannels;

  // Determine the supported sample rates.
  info.sampleRates.clear();
  for ( unsigned int i=0; i<MAX_SAMPLE_RATES; i++ ) {
    result = ASIOCanSampleRate( (ASIOSampleRate) SAMPLE_RATES[i] );
    if ( result == ASE_OK ) {
      info.sampleRates.push_back( SAMPLE_RATES[i] );

      if ( !info.preferredSampleRate || ( SAMPLE_RATES[i] <= 48000 && SAMPLE_RATES[i] > info.preferredSampleRate ) )
        info.preferredSampleRate = SAMPLE_RATES[i];
    }
  }

  // Determine supported data types ... just check first channel and assume rest are the same.
  ASIOChannelInfo channelInfo;
  channelInfo.channel = 0;
  channelInfo.isInput = true;
  if ( info.inputChannels <= 0 ) channelInfo.isInput = false;
  result = ASIOGetChannelInfo( &channelInfo );
  if ( result != ASE_OK ) {
    ASIOExit();
    drivers.removeCurrentDriver();
    errorStream_ << "RtApiAsio::probeDeviceInfo: error (" << getAsioErrorString( result ) << ") getting driver channel info (" << info.name << ").";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  info.nativeFormats = 0;
  if ( channelInfo.type == ASIOSTInt16MSB || channelInfo.type == ASIOSTInt16LSB )
    info.nativeFormats |= RTAUDIO_SINT16;
  else if ( channelInfo.type == ASIOSTInt32MSB || channelInfo.type == ASIOSTInt32LSB )
    info.nativeFormats |= RTAUDIO_SINT32;
  else if ( channelInfo.type == ASIOSTFloat32MSB || channelInfo.type == ASIOSTFloat32LSB )
    info.nativeFormats |= RTAUDIO_FLOAT32;
  else if ( channelInfo.type == ASIOSTFloat64MSB || channelInfo.type == ASIOSTFloat64LSB )
    info.nativeFormats |= RTAUDIO_FLOAT64;
  else if ( channelInfo.type == ASIOSTInt24MSB || channelInfo.type == ASIOSTInt24LSB )
    info.nativeFormats |= RTAUDIO_SINT24;

  ASIOExit();
  drivers.removeCurrentDriver();
  return true;
}

static void bufferSwitch( long index, ASIOBool /*processNow*/ )
{
  RtApiAsio *object = (RtApiAsio *) asioCallbackInfo->object;
  object->callbackEvent( index );
}

// Some drivers call bufferSwitchTimeInfo() regardless of what the host answers to
// kAsioSupportsTimeInfo, so this callback must not be left NULL: those drivers would
// call through a null pointer and take the process down. We make no use of the time
// info, so hand the work to bufferSwitch().
static ASIOTime *bufferSwitchTimeInfo( ASIOTime * /*timeInfo*/, long index, ASIOBool processNow )
{
  bufferSwitch( index, processNow );
  return 0L;
}

bool RtApiAsio :: probeDeviceOpen( unsigned int deviceId, StreamMode mode, unsigned int channels,
                                   unsigned int firstChannel, unsigned int sampleRate,
                                   RtAudioFormat format, unsigned int *bufferSize,
                                   RtAudio::StreamOptions *options )
{
  bool isDuplexInput = mode == INPUT && stream_.mode == OUTPUT;

  // For ASIO, a duplex stream MUST use the same driver.
  if ( isDuplexInput && stream_.deviceId[0] != deviceId ) {
    errorText_ = "RtApiAsio::probeDeviceOpen: an ASIO duplex stream must use the same device for input and output!";
    return FAILURE;
  }

  std::string driverName;
  for ( unsigned int m=0; m<deviceList_.size(); m++ ) {
    if ( deviceList_[m].ID == deviceId ) {
      driverName = deviceList_[m].name;
      break;
    }
  }

  if ( driverName.empty() ) {
    errorText_ = "RtApiAsio::probeDeviceOpen: device ID is invalid!";
    return FAILURE;
  }

  // Only load the driver once for duplex stream.
  ASIOError result;
  if ( !isDuplexInput ) {
    if ( streamOpen ) {
      errorText_ = "RtApiAsio::probeDeviceOpen: Another RtAudio ASIO stream is open, cannot open more than one at a time.";
      return FAILURE;
    }
    if ( !drivers.loadDriver( const_cast<char *>(driverName.c_str()) ) ) {
      errorStream_ << "RtApiAsio::probeDeviceOpen: unable to load driver (" << driverName << ").";
      errorText_ = errorStream_.str();
      return FAILURE;
    }

    result = ASIOInit( &driverInfo );
    if ( result != ASE_OK ) {
      drivers.removeCurrentDriver();
      errorStream_ << "RtApiAsio::probeDeviceOpen: error (" << getAsioErrorString( result ) << ") initializing driver (" << driverName << ").";
      errorText_ = errorStream_.str();
      return FAILURE;
    }
  }

  bool buffersAllocated = false;
  AsioHandle *handle = (AsioHandle *) stream_.apiHandle;
  unsigned int nChannels;

  // Check the device channel count.
  long inputChannels, outputChannels;
  result = ASIOGetChannels( &inputChannels, &outputChannels );
  if ( result != ASE_OK ) {
    errorStream_ << "RtApiAsio::probeDeviceOpen: error (" << getAsioErrorString( result ) << ") getting channel count (" << driverName << ").";
    errorText_ = errorStream_.str();
    goto error;
  }

  if ( ( mode == OUTPUT && (channels+firstChannel) > (unsigned int) outputChannels) ||
       ( mode == INPUT && (channels+firstChannel) > (unsigned int) inputChannels) ) {
    errorStream_ << "RtApiAsio::probeDeviceOpen: driver (" << driverName << ") does not support requested channel count (" << channels << ") + offset (" << firstChannel << ").";
    errorText_ = errorStream_.str();
    goto error;
  }
  stream_.nDeviceChannels[mode] = channels;
  stream_.nUserChannels[mode] = channels;
  stream_.channelOffset[mode] = firstChannel;

  // Verify the sample rate is supported.
  result = ASIOCanSampleRate( (ASIOSampleRate) sampleRate );
  if ( result != ASE_OK ) {
    errorStream_ << "RtApiAsio::probeDeviceOpen: driver (" << driverName << ") does not support requested sample rate (" << sampleRate << ").";
    errorText_ = errorStream_.str();
    goto error;
  }

  // Get the current sample rate
  ASIOSampleRate currentRate;
  result = ASIOGetSampleRate( &currentRate );
  if ( result != ASE_OK ) {
    errorStream_ << "RtApiAsio::probeDeviceOpen: driver (" << driverName << ") error getting sample rate.";
    errorText_ = errorStream_.str();
    goto error;
  }

  // Set the sample rate only if necessary
  if ( currentRate != sampleRate ) {
    result = ASIOSetSampleRate( (ASIOSampleRate) sampleRate );
    if ( result != ASE_OK ) {
      errorStream_ << "RtApiAsio::probeDeviceOpen: driver (" << driverName << ") error setting sample rate (" << sampleRate << ").";
      errorText_ = errorStream_.str();
      goto error;
    }
  }

  // Determine the driver data type.
  ASIOChannelInfo channelInfo;
  channelInfo.channel = 0;
  if ( mode == OUTPUT ) channelInfo.isInput = false;
  else channelInfo.isInput = true;
  result = ASIOGetChannelInfo( &channelInfo );
  if ( result != ASE_OK ) {
    errorStream_ << "RtApiAsio::probeDeviceOpen: driver (" << driverName << ") error (" << getAsioErrorString( result ) << ") getting data format.";
    errorText_ = errorStream_.str();
    goto error;
  }

  // Assuming WINDOWS host is always little-endian.
  stream_.doByteSwap[mode] = false;
  stream_.userFormat = format;
  stream_.deviceFormat[mode] = 0;
  if ( channelInfo.type == ASIOSTInt16MSB || channelInfo.type == ASIOSTInt16LSB ) {
    stream_.deviceFormat[mode] = RTAUDIO_SINT16;
    if ( channelInfo.type == ASIOSTInt16MSB ) stream_.doByteSwap[mode] = true;
  }
  else if ( channelInfo.type == ASIOSTInt32MSB || channelInfo.type == ASIOSTInt32LSB ) {
    stream_.deviceFormat[mode] = RTAUDIO_SINT32;
    if ( channelInfo.type == ASIOSTInt32MSB ) stream_.doByteSwap[mode] = true;
  }
  else if ( channelInfo.type == ASIOSTFloat32MSB || channelInfo.type == ASIOSTFloat32LSB ) {
    stream_.deviceFormat[mode] = RTAUDIO_FLOAT32;
    if ( channelInfo.type == ASIOSTFloat32MSB ) stream_.doByteSwap[mode] = true;
  }
  else if ( channelInfo.type == ASIOSTFloat64MSB || channelInfo.type == ASIOSTFloat64LSB ) {
    stream_.deviceFormat[mode] = RTAUDIO_FLOAT64;
    if ( channelInfo.type == ASIOSTFloat64MSB ) stream_.doByteSwap[mode] = true;
  }
  else if ( channelInfo.type == ASIOSTInt24MSB || channelInfo.type == ASIOSTInt24LSB ) {
    stream_.deviceFormat[mode] = RTAUDIO_SINT24;
    if ( channelInfo.type == ASIOSTInt24MSB ) stream_.doByteSwap[mode] = true;
  }

  if ( stream_.deviceFormat[mode] == 0 ) {
    errorStream_ << "RtApiAsio::probeDeviceOpen: driver (" << driverName << ") data format not supported by RtAudio.";
    errorText_ = errorStream_.str();
    goto error;
  }

  // Set the buffer size.  For a duplex stream, this will end up
  // setting the buffer size based on the input constraints, which
  // should be ok.
  long minSize, maxSize, preferSize, granularity;
  result = ASIOGetBufferSize( &minSize, &maxSize, &preferSize, &granularity );
  if ( result != ASE_OK ) {
    errorStream_ << "RtApiAsio::probeDeviceOpen: driver (" << driverName << ") error (" << getAsioErrorString( result ) << ") getting buffer size.";
    errorText_ = errorStream_.str();
    goto error;
  }

  if ( isDuplexInput ) {
    // When this is the duplex input (output was opened before), then we have to use the same
    // buffersize as the output, because it might use the preferred buffer size, which most
    // likely wasn't passed as input to this. The buffer sizes have to be identically anyway,
    // So instead of throwing an error, make them equal. The caller uses the reference
    // to the "bufferSize" param as usual to set up processing buffers.

    *bufferSize = stream_.bufferSize;

  } else {
    if ( *bufferSize == 0 ) *bufferSize = preferSize;
    else if ( *bufferSize < (unsigned int) minSize ) *bufferSize = (unsigned int) minSize;
    else if ( *bufferSize > (unsigned int) maxSize ) *bufferSize = (unsigned int) maxSize;
    else if ( granularity == -1 ) {
      // Make sure bufferSize is a power of two.
      int log2_of_min_size = 0;
      int log2_of_max_size = 0;

      for ( unsigned int i = 0; i < sizeof(long) * 8; i++ ) {
        if ( minSize & ((long)1 << i) ) log2_of_min_size = i;
        if ( maxSize & ((long)1 << i) ) log2_of_max_size = i;
      }

      long min_delta = std::abs( (long)*bufferSize - ((long)1 << log2_of_min_size) );
      int min_delta_num = log2_of_min_size;

      for (int i = log2_of_min_size + 1; i <= log2_of_max_size; i++) {
        long current_delta = std::abs( (long)*bufferSize - ((long)1 << i) );
        if (current_delta < min_delta) {
          min_delta = current_delta;
          min_delta_num = i;
        }
      }

      *bufferSize = ( (unsigned int)1 << min_delta_num );
      if ( *bufferSize < (unsigned int) minSize ) *bufferSize = (unsigned int) minSize;
      else if ( *bufferSize > (unsigned int) maxSize ) *bufferSize = (unsigned int) maxSize;
    }
    else if ( granularity != 0 ) {
      // Set to an even multiple of granularity, rounding up.
      *bufferSize = (*bufferSize + granularity-1) / granularity * granularity;
    }
  }

  /*
  // we don't use it anymore, see above!
  // Just left it here for the case...
  if ( isDuplexInput && stream_.bufferSize != *bufferSize ) {
    errorText_ = "RtApiAsio::probeDeviceOpen: input/output buffersize discrepancy!";
    goto error;
  }
  */

  stream_.bufferSize = *bufferSize;
  stream_.nBuffers = 2;

  if ( options && options->flags & RTAUDIO_NONINTERLEAVED ) stream_.userInterleaved = false;
  else stream_.userInterleaved = true;

  // ASIO always uses non-interleaved buffers.
  stream_.deviceInterleaved[mode] = false;

  // Allocate, if necessary, our AsioHandle structure for the stream.
  if ( handle == 0 ) {
    try {
      handle = new AsioHandle;
    }
    catch ( std::bad_alloc& ) {
      errorText_ = "RtApiAsio::probeDeviceOpen: error allocating AsioHandle memory.";
      goto error;
    }
    handle->bufferInfos = 0;

    // Create a manual-reset event.
    handle->condition = CreateEvent( NULL,   // no security
                                     TRUE,   // manual-reset
                                     FALSE,  // non-signaled initially
                                     NULL ); // unnamed
    stream_.apiHandle = (void *) handle;
  }

  // Create the ASIO internal buffers.  Since RtAudio sets up input
  // and output separately, we'll have to dispose of previously
  // created output buffers for a duplex stream.
  if ( mode == INPUT && stream_.mode == OUTPUT ) {
    ASIODisposeBuffers();
    if ( handle->bufferInfos ) free( handle->bufferInfos );
  }

  // Allocate, initialize, and save the bufferInfos in our stream callbackInfo structure.
  unsigned int i;
  nChannels = stream_.nDeviceChannels[0] + stream_.nDeviceChannels[1];
  handle->bufferInfos = (ASIOBufferInfo *) malloc( nChannels * sizeof(ASIOBufferInfo) );
  if ( handle->bufferInfos == NULL ) {
    errorStream_ << "RtApiAsio::probeDeviceOpen: error allocating bufferInfo memory for driver (" << driverName << ").";
    errorText_ = errorStream_.str();
    goto error;
  }

  ASIOBufferInfo *infos;
  infos = handle->bufferInfos;
  for ( i=0; i<stream_.nDeviceChannels[0]; i++, infos++ ) {
    infos->isInput = ASIOFalse;
    infos->channelNum = i + stream_.channelOffset[0];
    infos->buffers[0] = infos->buffers[1] = 0;
  }
  for ( i=0; i<stream_.nDeviceChannels[1]; i++, infos++ ) {
    infos->isInput = ASIOTrue;
    infos->channelNum = i + stream_.channelOffset[1];
    infos->buffers[0] = infos->buffers[1] = 0;
  }

  // prepare for callbacks
  stream_.sampleRate = sampleRate;
  stream_.deviceId[mode] = deviceId;
  stream_.mode = isDuplexInput ? DUPLEX : mode;

  // store this class instance before registering callbacks, that are going to use it
  asioCallbackInfo = &stream_.callbackInfo;
  stream_.callbackInfo.object = (void *) this;

  // Set up the ASIO callback structure and create the ASIO data buffers.
  asioCallbacks.bufferSwitch = &bufferSwitch;
  asioCallbacks.sampleRateDidChange = &sampleRateChanged;
  asioCallbacks.asioMessage = &asioMessages;
  asioCallbacks.bufferSwitchTimeInfo = &bufferSwitchTimeInfo;
  result = ASIOCreateBuffers( handle->bufferInfos, nChannels, stream_.bufferSize, &asioCallbacks );
  if ( result != ASE_OK ) {
    // Standard method failed. This can happen with strict/misbehaving drivers that return valid buffer size ranges
    // but only accept the preferred buffer size as parameter for ASIOCreateBuffers (e.g. Creative's ASIO driver).
    // In that case, let's be naïve and try that instead.
    *bufferSize = preferSize;
    stream_.bufferSize = *bufferSize;
    result = ASIOCreateBuffers( handle->bufferInfos, nChannels, stream_.bufferSize, &asioCallbacks );
  }

  if ( result != ASE_OK ) {
    errorStream_ << "RtApiAsio::probeDeviceOpen: driver (" << driverName << ") error (" << getAsioErrorString( result ) << ") creating buffers.";
    errorText_ = errorStream_.str();
    goto error;
  }
  buffersAllocated = true;  
  stream_.state = STREAM_STOPPED;

  // Set flags for buffer conversion.
  stream_.doConvertBuffer[mode] = false;
  if ( stream_.userFormat != stream_.deviceFormat[mode] )
    stream_.doConvertBuffer[mode] = true;
  if ( stream_.userInterleaved != stream_.deviceInterleaved[mode] &&
       stream_.nUserChannels[mode] > 1 )
    stream_.doConvertBuffer[mode] = true;

  // Allocate necessary internal buffers
  unsigned long bufferBytes;
  bufferBytes = stream_.nUserChannels[mode] * *bufferSize * formatBytes( stream_.userFormat );
  stream_.userBuffer[mode] = (char *) calloc( bufferBytes, 1 );
  if ( stream_.userBuffer[mode] == NULL ) {
    errorText_ = "RtApiAsio::probeDeviceOpen: error allocating user buffer memory.";
    goto error;
  }

  if ( stream_.doConvertBuffer[mode] ) {

    bool makeBuffer = true;
    bufferBytes = stream_.nDeviceChannels[mode] * formatBytes( stream_.deviceFormat[mode] );
    if ( isDuplexInput && stream_.deviceBuffer ) {
      unsigned long bytesOut = stream_.nDeviceChannels[0] * formatBytes( stream_.deviceFormat[0] );
      if ( bufferBytes <= bytesOut ) makeBuffer = false;
    }

    if ( makeBuffer ) {
      bufferBytes *= *bufferSize;
      if ( stream_.deviceBuffer ) free( stream_.deviceBuffer );
      stream_.deviceBuffer = (char *) calloc( bufferBytes, 1 );
      if ( stream_.deviceBuffer == NULL ) {
        errorText_ = "RtApiAsio::probeDeviceOpen: error allocating device buffer memory.";
        goto error;
      }
    }
  }

  // Determine device latencies
  long inputLatency, outputLatency;
  result = ASIOGetLatencies( &inputLatency, &outputLatency );
  if ( result != ASE_OK ) {
    errorStream_ << "RtApiAsio::probeDeviceOpen: driver (" << driverName << ") error (" << getAsioErrorString( result ) << ") getting latency.";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING); // warn but don't fail
  }
  else {
    stream_.latency[0] = outputLatency;
    stream_.latency[1] = inputLatency;
  }

  // Setup the buffer conversion information structure.  We don't use
  // buffers to do channel offsets, so we override that parameter
  // here.
  if ( stream_.doConvertBuffer[mode] ) setConvertInfo( mode, 0 );

  streamOpen = true;
  return SUCCESS;

 error:
  if ( !isDuplexInput ) {
    // the cleanup for error in the duplex input, is done by RtApi::openStream
    // So we clean up for single channel only

    if ( buffersAllocated )
      ASIODisposeBuffers();

    ASIOExit();
    drivers.removeCurrentDriver();

    if ( handle ) {
      CloseHandle( handle->condition );
      if ( handle->bufferInfos )
        free( handle->bufferInfos );

      delete handle;
      stream_.apiHandle = 0;
    }


    if ( stream_.userBuffer[mode] ) {
      free( stream_.userBuffer[mode] );
      stream_.userBuffer[mode] = 0;
    }

    if ( stream_.deviceBuffer ) {
      free( stream_.deviceBuffer );
      stream_.deviceBuffer = 0;
    }
  }

  return FAILURE;
}

void RtApiAsio :: closeStream()
{
  if ( stream_.state == STREAM_CLOSED ) {
    errorText_ = "RtApiAsio::closeStream(): no open stream to close!";
    error( RTAUDIO_WARNING );
    return;
  }

  StreamState running = STREAM_RUNNING;
  if ( stream_.state.compare_exchange_strong( running, STREAM_STOPPED ) ) ASIOStop();

  // The thread that stops the driver after a callback still uses the driver and
  // this object. An error callback of that thread cannot wait for it.
  // At the end of a process, Windows can have ended it before it was ready, or
  // the thread that was just creating it: then there is no handle.
  std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now() + std::chrono::seconds( 1 );
  std::atomic<std::thread::id> &stopper = guard_->running->thread[CallbackThreads::STOPPER];
  while ( guard_->calling[1] > 0 && stopper != std::this_thread::get_id() ) {
    const HANDLE thread = stopThread_;
    if ( thread ? WaitForSingleObject( thread, 0 ) == WAIT_OBJECT_0 : std::chrono::steady_clock::now() >= end ) {
      stopper = std::thread::id();
      guard_->calling[1] = 0;
    }
    else Sleep( 1 );
  }
  // The driver should have ended the callback with the stop. The limit is for
  // the end of the process, where the callback can be on a thread that was killed.
  end = std::chrono::steady_clock::now() + std::chrono::seconds( 1 );
  while ( guard_->calling[0] > 0 && !CallbackThreads::anyIsCurrent() && std::chrono::steady_clock::now() < end ) Sleep( 1 );
  if ( stream_.state == STREAM_STOPPING ) ASIOStop(); // there was no such thread

  stream_.state = STREAM_CLOSED;
  CallbackInfo *info = (CallbackInfo *) &stream_.callbackInfo;
  if ( info->deviceDisconnected ) {
    // This could be either a disconnect or a sample rate change.
    errorText_ = "RtApiAsio: the streaming device was disconnected or the sample rate changed, closing stream!";
    error( RTAUDIO_DEVICE_DISCONNECT );
  }

  ASIODisposeBuffers();
  ASIOExit();
  drivers.removeCurrentDriver();
  if ( const HANDLE thread = stopThread_.exchange( NULL ) ) CloseHandle( thread );

  AsioHandle *handle = (AsioHandle *) stream_.apiHandle;
  if ( handle ) {
    CloseHandle( handle->condition );
    if ( handle->bufferInfos )
      free( handle->bufferInfos );
    delete handle;
    stream_.apiHandle = 0;
  }

  for ( int i=0; i<2; i++ ) {
    if ( stream_.userBuffer[i] ) {
      free( stream_.userBuffer[i] );
      stream_.userBuffer[i] = 0;
    }
  }

  if ( stream_.deviceBuffer ) {
    free( stream_.deviceBuffer );
    stream_.deviceBuffer = 0;
  }
  
  clearStreamInfo();
  streamOpen = false;
  //stream_.mode = UNINITIALIZED;
  //stream_.state = STREAM_CLOSED;
}

RtAudioErrorType RtApiAsio :: startStream()
{
    if ( stream_.state != STREAM_STOPPED ) {
    if ( stream_.state == STREAM_RUNNING )
      errorText_ = "RtApiAsio::startStream(): the stream is already running!";
    else if ( stream_.state == STREAM_STOPPING || stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiAsio::startStream(): the stream is stopping or closed!";
    return error( RTAUDIO_WARNING );
  }

  /*
  #if defined( HAVE_GETTIMEOFDAY )
  gettimeofday( &stream_.lastTickTimestamp, NULL );
  #endif
  */

  AsioHandle *handle = (AsioHandle *) stream_.apiHandle;
  ASIOError result = ASIOStart();
  if ( result != ASE_OK ) {
    errorStream_ << "RtApiAsio::startStream: error (" << getAsioErrorString( result ) << ") starting device.";
    errorText_ = errorStream_.str();
    goto unlock;
  }

  handle->drainCounter = 0;
  handle->internalDrain = false;
  ResetEvent( handle->condition );
  asioXRun = false;
  guard_->run++;
  stream_.state = STREAM_RUNNING;

 unlock:
  if ( result == ASE_OK ) return RTAUDIO_NO_ERROR;
  return error( RTAUDIO_SYSTEM_ERROR );
}

RtAudioErrorType RtApiAsio :: stopStream()
{
  if ( stream_.state != STREAM_RUNNING && stream_.state != STREAM_STOPPING ) {
    if ( stream_.state == STREAM_STOPPED )
      errorText_ = "RtApiAsio::stopStream(): the stream is already stopped!";
    else if ( stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiAsio::stopStream(): the stream is closed!";
    return error( RTAUDIO_WARNING );
  }

  AsioHandle *handle = (AsioHandle *) stream_.apiHandle;
  if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX ) {
    int expected = 0;
    if ( handle->drainCounter.compare_exchange_strong( expected, 2 ) ) {
      // The drain is signaled from the driver's buffer switch callback, so a
      // driver that never calls back (one that did not start, or lost its
      // device) would block here for good. Wait a few buffers' worth, then
      // stop the driver anyway.
      DWORD timeout = 1000;
      if ( stream_.sampleRate > 0 )
        timeout += (DWORD) ( 4000.0 * stream_.bufferSize / stream_.sampleRate );
      if ( WaitForSingleObject( handle->condition, timeout ) == WAIT_TIMEOUT ) {
        errorText_ = "RtApiAsio::stopStream: the driver did not drain the stream, stopping it anyway.";
        error( RTAUDIO_WARNING );
      }
    }
  }

  stream_.state = STREAM_STOPPED;

  ASIOError result = ASIOStop();
  if ( result != ASE_OK ) {
    errorStream_ << "RtApiAsio::stopStream: error (" << getAsioErrorString( result ) << ") stopping device.";
    errorText_ = errorStream_.str();
  }

  if ( result == ASE_OK ) return RTAUDIO_NO_ERROR;
  return error( RTAUDIO_SYSTEM_ERROR );
}

RtAudioErrorType RtApiAsio :: abortStream()
{
  if ( stream_.state != STREAM_RUNNING ) {
    if ( stream_.state == STREAM_STOPPED )
      errorText_ = "RtApiAsio::abortStream(): the stream is already stopped!";
    else if ( stream_.state == STREAM_STOPPING || stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiAsio::abortStream(): the stream is stopping or closed!";
    return error( RTAUDIO_WARNING );
  }

  // The following lines were commented-out because some behavior was
  // noted where the device buffers need to be zeroed to avoid
  // continuing sound, even when the device buffers are completely
  // disposed.  So now, calling abort is the same as calling stop.
  // AsioHandle *handle = (AsioHandle *) stream_.apiHandle;
  // handle->drainCounter = 2;
  stopStream();
  return RTAUDIO_NO_ERROR;
}

// These functions will be called by a spawned thread when: 1. The user
// callback function signals that the stream should be stopped or
// aborted; or 2. When a signal is received indicating that the device
// sample rate has changed or it has been disconnected.  It is
// necessary to handle it this way because the callbackEvent() or
// signaling function must return before the ASIOStop() function will
// return (or the driver can be removed).
static unsigned __stdcall asioStopStream( void *ptr )
{
  CallbackInfo *info = (CallbackInfo *) ptr;
  RtApiAsio *object = (RtApiAsio *) info->object;

  object->stopAfterCallback(); // drain the stream

  _endthreadex( 0 );
  return 0;
}

static unsigned __stdcall asioCloseStream( void *ptr )
{
  CallbackInfo *info = (CallbackInfo *) ptr;
  RtApiAsio *object = (RtApiAsio *) info->object;

  object->closeStream(); // disconnect or sample rate change ... close the stream

  _endthreadex( 0 );
  return 0;
}

// For the audio callback. The thread that stops the driver is a part of this
// run, also after the callback: waitForCallbackEnd() waits for it, so that it
// never stops the next run, and so does closeStream().
void RtApiAsio :: stopFromDriver( unsigned long run )
{
  // The handle of an earlier run says nothing about this one.
  if ( const HANDLE before = stopThread_.exchange( NULL ) ) CloseHandle( before );
  guard_->calling[1] = run; // before the state, because closeStream() looks at that first

  // The application can have stopped the stream already, and its state stays.
  StreamState running = STREAM_RUNNING;
  if ( !stream_.state.compare_exchange_strong( running, STREAM_STOPPING ) ) {
    guard_->calling[1] = 0;
    return;
  }

  unsigned threadId;
  const uintptr_t thread = _beginthreadex( NULL, 0, &asioStopStream, &stream_.callbackInfo, 0, &threadId );
  stopThread_ = (HANDLE) thread;
  if ( thread == 0 ) guard_->calling[1] = 0; // stopStream() of the application still works
}

void RtApiAsio :: stopAfterCallback( void )
{
  const std::shared_ptr<StreamGuard> guard = guard_;
  std::atomic<std::thread::id> &stopper = guard->running->thread[CallbackThreads::STOPPER];
  stopper = std::this_thread::get_id();
  stopStream();
  stopper = std::thread::id();
  guard->calling[1] = 0; // the last use of this object
}

bool RtApiAsio :: callbackEvent( long bufferIndex )
{
  const unsigned long run = guard_->run;
  if ( stream_.state == STREAM_STOPPED || stream_.state == STREAM_STOPPING ) return SUCCESS;
  if ( stream_.state == STREAM_CLOSED ) {
    errorText_ = "RtApiAsio::callbackEvent(): the stream is closed ... this shouldn't happen!";
    error( RTAUDIO_WARNING );
    return FAILURE;
  }

  RunScope scopeOfRun( *guard_, stream_.state, run );
  if ( !scopeOfRun.runs() ) return SUCCESS;

  CallbackInfo *info = (CallbackInfo *) &stream_.callbackInfo;
  AsioHandle *handle = (AsioHandle *) stream_.apiHandle;

  // Check if we were draining the stream and signal if finished.
  if ( handle->drainCounter > 3 ) {

    if ( handle->internalDrain )
      stopFromDriver( run );
    else { // stopStream() waits for this
      StreamState running = STREAM_RUNNING;
      stream_.state.compare_exchange_strong( running, STREAM_STOPPING );
      SetEvent( handle->condition );
    }
    return SUCCESS;
  }

  unsigned int nChannels, bufferBytes, i, j;
  nChannels = stream_.nDeviceChannels[0] + stream_.nDeviceChannels[1];

  // Read the input before invoking the user callback, so that the
  // callback receives the input of this bufferSwitch (just filled by
  // the driver), not the input of the previous one. Don't bother
  // draining input.
  if ( handle->drainCounter == 0 && ( stream_.mode == INPUT || stream_.mode == DUPLEX ) ) {

    bufferBytes = stream_.bufferSize * formatBytes(stream_.deviceFormat[1]);

    if (stream_.doConvertBuffer[1]) {

      // Always interleave ASIO input data.
      for ( i=0, j=0; i<nChannels; i++ ) {
        if ( handle->bufferInfos[i].isInput == ASIOTrue )
          memcpy( &stream_.deviceBuffer[j++*bufferBytes],
                  handle->bufferInfos[i].buffers[bufferIndex],
                  bufferBytes );
      }

      if ( stream_.doByteSwap[1] )
        byteSwapBuffer( stream_.deviceBuffer,
                        stream_.bufferSize * stream_.nDeviceChannels[1],
                        stream_.deviceFormat[1] );
      convertBuffer( stream_.userBuffer[1], stream_.deviceBuffer, stream_.convertInfo[1] );

    }
    else {
      for ( i=0, j=0; i<nChannels; i++ ) {
        if ( handle->bufferInfos[i].isInput == ASIOTrue ) {
          memcpy( &stream_.userBuffer[1][bufferBytes*j++],
                  handle->bufferInfos[i].buffers[bufferIndex],
                  bufferBytes );
        }
      }

      if ( stream_.doByteSwap[1] )
        byteSwapBuffer( stream_.userBuffer[1],
                        stream_.bufferSize * stream_.nUserChannels[1],
                        stream_.userFormat );
    }
  }

  // Invoke user callback to get fresh output data UNLESS we are
  // draining stream.
  if ( handle->drainCounter == 0 ) {
    RtAudioCallback callback = info->callback;
    double streamTime = getStreamTime();
    RtAudioStreamStatus status = 0;
    if ( stream_.mode != INPUT && asioXRun == true ) {
      status |= RTAUDIO_OUTPUT_UNDERFLOW;
      asioXRun = false;
    }
    if ( stream_.mode != OUTPUT && asioXRun == true ) {
      status |= RTAUDIO_INPUT_OVERFLOW;
      asioXRun = false;
    }
    int cbReturnValue = callback( stream_.userBuffer[0], stream_.userBuffer[1],
                                     stream_.bufferSize, streamTime, status, info->userData );
    // If a stop of the application already drains the stream, it goes on.
    int expected = 0;
    if ( cbReturnValue == 2 ) {
      if ( handle->drainCounter.compare_exchange_strong( expected, 2 ) ) {
        stopFromDriver( run );
        return SUCCESS;
      }
    }
    else if ( cbReturnValue == 1 ) {
      if ( handle->drainCounter.compare_exchange_strong( expected, 1 ) )
        handle->internalDrain = true;
    }
  }

  if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX ) {

    bufferBytes = stream_.bufferSize * formatBytes( stream_.deviceFormat[0] );

    if ( handle->drainCounter > 1 ) { // write zeros to the output stream

      for ( i=0, j=0; i<nChannels; i++ ) {
        if ( handle->bufferInfos[i].isInput != ASIOTrue )
          memset( handle->bufferInfos[i].buffers[bufferIndex], 0, bufferBytes );
      }

    }
    else if ( stream_.doConvertBuffer[0] ) {

      convertBuffer( stream_.deviceBuffer, stream_.userBuffer[0], stream_.convertInfo[0] );
      if ( stream_.doByteSwap[0] )
        byteSwapBuffer( stream_.deviceBuffer,
                        stream_.bufferSize * stream_.nDeviceChannels[0],
                        stream_.deviceFormat[0] );

      for ( i=0, j=0; i<nChannels; i++ ) {
        if ( handle->bufferInfos[i].isInput != ASIOTrue )
          memcpy( handle->bufferInfos[i].buffers[bufferIndex],
                  &stream_.deviceBuffer[j++*bufferBytes], bufferBytes );
      }

    }
    else {

      if ( stream_.doByteSwap[0] )
        byteSwapBuffer( stream_.userBuffer[0],
                        stream_.bufferSize * stream_.nUserChannels[0],
                        stream_.userFormat );

      for ( i=0, j=0; i<nChannels; i++ ) {
        if ( handle->bufferInfos[i].isInput != ASIOTrue )
          memcpy( handle->bufferInfos[i].buffers[bufferIndex],
                  &stream_.userBuffer[0][bufferBytes*j++], bufferBytes );
      }

    }
  }

  if ( handle->drainCounter )
    handle->drainCounter++;

  // The following call was suggested by Malte Clasen.  While the API
  // documentation indicates it should not be required, some device
  // drivers apparently do not function correctly without it.
  ASIOOutputReady();

  RtApi::tickStreamTime();
  return SUCCESS;
}

static void sampleRateChanged( ASIOSampleRate sRate )
{
  // The ASIO documentation says that this usually only happens during
  // external sync.  Audio processing is not stopped by the driver,
  // actual sample rate might not have even changed, maybe only the
  // sample rate status of an AES/EBU or S/PDIF digital input at the
  // audio device.

  RtApi *object = (RtApi *) asioCallbackInfo->object;
  if ( object->getStreamSampleRate() != sRate ) {
    asioCallbackInfo->deviceDisconnected = true; // flag for either rate change or disconnect
    unsigned threadId;
    asioCallbackInfo->thread = _beginthreadex( NULL, 0, &asioCloseStream,
                                               asioCallbackInfo, 0, &threadId );
  }
}

static long asioMessages( long selector, long value, void* /*message*/, double* /*opt*/ )
{
  long ret = 0;
  
  switch( selector ) {
  case kAsioSelectorSupported:
    if ( value == kAsioResetRequest
         || value == kAsioEngineVersion
         || value == kAsioResyncRequest
         || value == kAsioLatenciesChanged
         // The following three were added for ASIO 2.0, you don't
         // necessarily have to support them.
         || value == kAsioSupportsTimeInfo
         || value == kAsioSupportsTimeCode
         || value == kAsioSupportsInputMonitor)
      ret = 1L;
    break;
  case kAsioResetRequest:
    // This message is received when a device is disconnected (and
    // perhaps when the sample rate changes). It indicates that the
    // driver should be reset, which is accomplished by calling
    // ASIOStop(), ASIODisposeBuffers() and removing the driver. But
    // since this message comes from the driver, we need to let this
    // function return before attempting to close the stream and
    // remove the driver. Thus, we invoke a thread to initiate the
    // stream closing.
    asioCallbackInfo->deviceDisconnected = true; // flag for either rate change or disconnect
    unsigned threadId;
    asioCallbackInfo->thread = _beginthreadex( NULL, 0, &asioCloseStream,
                                               asioCallbackInfo, 0, &threadId );
    //std::cerr << "\nRtApiAsio: driver reset requested!!!" << std::endl;
    ret = 1L;
    break;
  case kAsioResyncRequest:
    // This informs the application that the driver encountered some
    // non-fatal data loss.  It is used for synchronization purposes
    // of different media.  Added mainly to work around the Win16Mutex
    // problems in Windows 95/98 with the Windows Multimedia system,
    // which could lose data because the Mutex was held too long by
    // another thread.  However a driver can issue it in other
    // situations, too.
    // std::cerr << "\nRtApiAsio: driver resync requested!!!" << std::endl;
    asioXRun = true;
    ret = 1L;
    break;
  case kAsioLatenciesChanged:
    // This will inform the host application that the drivers were
    // latencies changed.  Beware, it this does not mean that the
    // buffer sizes have changed!  You might need to update internal
    // delay data.
    std::cerr << "\nRtApiAsio: driver latency may have changed!!!" << std::endl;
    ret = 1L;
    break;
  case kAsioEngineVersion:
    // Return the supported ASIO version of the host application.  If
    // a host application does not implement this selector, ASIO 1.0
    // is assumed by the driver.
    ret = 2L;
    break;
  case kAsioSupportsTimeInfo:
    // Informs the driver whether the
    // asioCallbacks.bufferSwitchTimeInfo() callback is supported.
    // For compatibility with ASIO 1.0 drivers the host application
    // should always support the "old" bufferSwitch method, too.
    ret = 0;
    break;
  case kAsioSupportsTimeCode:
    // Informs the driver whether application is interested in time
    // code info.  If an application does not need to know about time
    // code, the driver has less work to do.
    ret = 0;
    break;
  }
  return ret;
}

static const char* getAsioErrorString( ASIOError result )
{
  struct Messages 
  {
    ASIOError value;
    const char*message;
  };

  static const Messages m[] = 
    {
      {   ASE_NotPresent,    "Hardware input or output is not present or available." },
      {   ASE_HWMalfunction,  "Hardware is malfunctioning." },
      {   ASE_InvalidParameter, "Invalid input parameter." },
      {   ASE_InvalidMode,      "Invalid mode." },
      {   ASE_SPNotAdvancing,     "Sample position not advancing." },
      {   ASE_NoClock,            "Sample clock or rate cannot be determined or is not present." },
      {   ASE_NoMemory,           "Not enough memory to complete the request." }
    };

  for ( unsigned int i = 0; i < sizeof(m)/sizeof(m[0]); ++i )
    if ( m[i].value == result ) return m[i].message;

  return "Unknown error.";
}

//******************** End of __WINDOWS_ASIO__ *********************//
#endif


#if defined(__WINDOWS_WASAPI__) // Windows WASAPI API

// Authored by Marcus Tomlinson <themarcustomlinson@gmail.com>, April 2014
// Updates for new device selection scheme by Gary Scavone, January 2022
// - Introduces support for the Windows WASAPI API
// - Aims to deliver bit streams to and from hardware at the lowest possible latency, via the absolute minimum buffer sizes required
// - Provides flexible stream configuration to an otherwise strict and inflexible WASAPI interface
// - Includes automatic internal conversion of sample rate and buffer size between hardware and the user

#include <mfapi.h>
#include <mferror.h>
#include <mfplay.h>
#include <mftransform.h>
#include <wmcodecdsp.h>

#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>

#ifndef MF_E_TRANSFORM_NEED_MORE_INPUT
  #define MF_E_TRANSFORM_NEED_MORE_INPUT _HRESULT_TYPEDEF_(0xc00d6d72)
#endif

#ifndef MFSTARTUP_NOSOCKET
  #define MFSTARTUP_NOSOCKET 0x1
#endif

#ifdef _MSC_VER
  #pragma comment( lib, "ksuser" )
  #pragma comment( lib, "mfplat.lib" )
  #pragma comment( lib, "mfuuid.lib" )
  #pragma comment( lib, "wmcodecdspuuid" )
#endif

//=============================================================================

#define SAFE_RELEASE( objectPtr )\
if ( objectPtr )\
{\
  objectPtr->Release();\
  objectPtr = NULL;\
}

typedef HANDLE ( __stdcall *TAvSetMmThreadCharacteristicsPtr )( LPCWSTR TaskName, LPDWORD TaskIndex );

#ifndef __IAudioClient3_INTERFACE_DEFINED__
MIDL_INTERFACE( "00000000-0000-0000-0000-000000000000" ) IAudioClient3
{
  virtual HRESULT GetSharedModeEnginePeriod( WAVEFORMATEX*, UINT32*, UINT32*, UINT32*, UINT32* ) = 0;
  virtual HRESULT InitializeSharedAudioStream( DWORD, UINT32, WAVEFORMATEX*, LPCGUID ) = 0;
  virtual HRESULT Release() = 0;
};
#ifdef __CRT_UUID_DECL
__CRT_UUID_DECL( IAudioClient3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 )
#endif
#endif

//-----------------------------------------------------------------------------

// True if all of these samples are silence. With floating point numbers, that
// can be a negative zero, too.
static bool onlySilence( const char *samples, size_t count, RtAudioFormat format )
{
  if ( format == RTAUDIO_FLOAT32 ) {
    const float *begin = ( const float * ) samples;
    return std::all_of( begin, begin + count, []( float sample ) { return sample == 0; } );
  }
  if ( format == RTAUDIO_FLOAT64 ) {
    const double *begin = ( const double * ) samples;
    return std::all_of( begin, begin + count, []( double sample ) { return sample == 0; } );
  }
  const size_t bytes = count * ( format == RTAUDIO_SINT8 ? 1 : format == RTAUDIO_SINT16 ? 2 : 4 );
  return std::all_of( samples, samples + bytes, []( char byte ) { return byte == 0; } );
}

// WASAPI dictates stream sample rate, format, channel count, and in some cases, buffer size.
// Therefore we must perform all necessary conversions to user buffers in order to satisfy these
// requirements. WasapiBuffer ring buffers are used between HwIn->UserIn and UserOut->HwOut to
// provide intermediate storage for read / write synchronization.
class WasapiBuffer
{
public:
  WasapiBuffer()
    : buffer_( NULL ),
      bufferSize_( 0 ),
      formatBytes_( 0 ),
      inIndex_( 0 ),
      outIndex_( 0 ) {}

  ~WasapiBuffer() {
    free( buffer_ );
  }

  // sets the length of the internal ring buffer
  void setBufferSize( unsigned int bufferSize, unsigned int formatBytes ) {
    free( buffer_ );

    buffer_ = ( char* ) calloc( bufferSize, formatBytes );

    bufferSize_ = bufferSize;
    formatBytes_ = formatBytes;
    inIndex_ = 0;
    outIndex_ = 0;
  }

  // the samples that can be pulled
  unsigned int level() const
  {
    return inIndex_ >= outIndex_ ? inIndex_ - outIndex_ : inIndex_ + bufferSize_ - outIndex_;
  }

  // true if all samples that can be pulled are silence
  bool silent( RtAudioFormat format ) const
  {
    const unsigned int count = level(), first = std::min( count, bufferSize_ - outIndex_ );
    return onlySilence( buffer_ + ( size_t ) outIndex_ * formatBytes_, first, format ) && onlySilence( buffer_, count - first, format );
  }

  // forgets the oldest samples that can be pulled
  void drop( unsigned int samples )
  {
    outIndex_ = ( outIndex_ + std::min( samples, level() ) ) % bufferSize_;
  }

  // puts silence before the samples that can be pulled, if there is room for all of it
  bool pushSilenceInFront( unsigned int samples )
  {
    if ( level() + samples >= bufferSize_ ) return false;
    for ( ; samples > 0; samples-- ) {
      outIndex_ = ( outIndex_ == 0 ? bufferSize_ : outIndex_ ) - 1;
      memset( buffer_ + outIndex_ * formatBytes_, 0, formatBytes_ );
    }
    return true;
  }

  // attempt to push a buffer into the ring buffer at the current "in" index
  bool pushBuffer( char* buffer, unsigned int bufferSize, RtAudioFormat format )
  {
    if ( !buffer ||                 // incoming buffer is NULL
         bufferSize == 0 ||         // incoming buffer has no data
         bufferSize > bufferSize_ ) // incoming buffer too large
    {
      return false;
    }

    unsigned int relOutIndex = outIndex_;
    unsigned int inIndexEnd = inIndex_ + bufferSize;
    if ( relOutIndex < inIndex_ && inIndexEnd >= bufferSize_ ) {
      relOutIndex += bufferSize_;
    }

    // the "IN" index CAN BEGIN at the "OUT" index
    // the "IN" index CANNOT END at the "OUT" index
    if ( inIndex_ < relOutIndex && inIndexEnd >= relOutIndex ) {
      return false; // not enough space between "in" index and "out" index
    }

    // copy buffer from external to internal
    int fromZeroSize = inIndex_ + bufferSize - bufferSize_;
    fromZeroSize = fromZeroSize < 0 ? 0 : fromZeroSize;
    int fromInSize = bufferSize - fromZeroSize;

    switch( format )
      {
      case RTAUDIO_SINT8:
        memcpy( &( ( char* ) buffer_ )[inIndex_], buffer, fromInSize * sizeof( char ) );
        memcpy( buffer_, &( ( char* ) buffer )[fromInSize], fromZeroSize * sizeof( char ) );
        break;
      case RTAUDIO_SINT16:
        memcpy( &( ( short* ) buffer_ )[inIndex_], buffer, fromInSize * sizeof( short ) );
        memcpy( buffer_, &( ( short* ) buffer )[fromInSize], fromZeroSize * sizeof( short ) );
        break;
      case RTAUDIO_SINT24:
        memcpy( &( ( S24* ) buffer_ )[inIndex_], buffer, fromInSize * sizeof( S24 ) );
        memcpy( buffer_, &( ( S24* ) buffer )[fromInSize], fromZeroSize * sizeof( S24 ) );
        break;
      case RTAUDIO_SINT32:
        memcpy( &( ( int* ) buffer_ )[inIndex_], buffer, fromInSize * sizeof( int ) );
        memcpy( buffer_, &( ( int* ) buffer )[fromInSize], fromZeroSize * sizeof( int ) );
        break;
      case RTAUDIO_FLOAT32:
        memcpy( &( ( float* ) buffer_ )[inIndex_], buffer, fromInSize * sizeof( float ) );
        memcpy( buffer_, &( ( float* ) buffer )[fromInSize], fromZeroSize * sizeof( float ) );
        break;
      case RTAUDIO_FLOAT64:
        memcpy( &( ( double* ) buffer_ )[inIndex_], buffer, fromInSize * sizeof( double ) );
        memcpy( buffer_, &( ( double* ) buffer )[fromInSize], fromZeroSize * sizeof( double ) );
        break;
    }

    // update "in" index
    inIndex_ += bufferSize;
    inIndex_ %= bufferSize_;

    return true;
  }

  // attempt to pull a buffer from the ring buffer from the current "out" index
  bool pullBuffer( char* buffer, unsigned int bufferSize, RtAudioFormat format )
  {
    if ( !buffer ||                 // incoming buffer is NULL
         bufferSize == 0 ||         // incoming buffer has no data
         bufferSize > bufferSize_ ) // incoming buffer too large
    {
      return false;
    }

    unsigned int relInIndex = inIndex_;
    unsigned int outIndexEnd = outIndex_ + bufferSize;
    if ( relInIndex < outIndex_ && outIndexEnd >= bufferSize_ ) {
      relInIndex += bufferSize_;
    }

    // the "OUT" index CANNOT BEGIN at the "IN" index
    // the "OUT" index CAN END at the "IN" index
    if ( outIndex_ <= relInIndex && outIndexEnd > relInIndex ) {
      return false; // not enough space between "out" index and "in" index
    }

    // copy buffer from internal to external
    int fromZeroSize = outIndex_ + bufferSize - bufferSize_;
    fromZeroSize = fromZeroSize < 0 ? 0 : fromZeroSize;
    int fromOutSize = bufferSize - fromZeroSize;

    switch( format )
    {
      case RTAUDIO_SINT8:
        memcpy( buffer, &( ( char* ) buffer_ )[outIndex_], fromOutSize * sizeof( char ) );
        memcpy( &( ( char* ) buffer )[fromOutSize], buffer_, fromZeroSize * sizeof( char ) );
        break;
      case RTAUDIO_SINT16:
        memcpy( buffer, &( ( short* ) buffer_ )[outIndex_], fromOutSize * sizeof( short ) );
        memcpy( &( ( short* ) buffer )[fromOutSize], buffer_, fromZeroSize * sizeof( short ) );
        break;
      case RTAUDIO_SINT24:
        memcpy( buffer, &( ( S24* ) buffer_ )[outIndex_], fromOutSize * sizeof( S24 ) );
        memcpy( &( ( S24* ) buffer )[fromOutSize], buffer_, fromZeroSize * sizeof( S24 ) );
        break;
      case RTAUDIO_SINT32:
        memcpy( buffer, &( ( int* ) buffer_ )[outIndex_], fromOutSize * sizeof( int ) );
        memcpy( &( ( int* ) buffer )[fromOutSize], buffer_, fromZeroSize * sizeof( int ) );
        break;
      case RTAUDIO_FLOAT32:
        memcpy( buffer, &( ( float* ) buffer_ )[outIndex_], fromOutSize * sizeof( float ) );
        memcpy( &( ( float* ) buffer )[fromOutSize], buffer_, fromZeroSize * sizeof( float ) );
        break;
      case RTAUDIO_FLOAT64:
        memcpy( buffer, &( ( double* ) buffer_ )[outIndex_], fromOutSize * sizeof( double ) );
        memcpy( &( ( double* ) buffer )[fromOutSize], buffer_, fromZeroSize * sizeof( double ) );
        break;
    }

    // update "out" index
    outIndex_ += bufferSize;
    outIndex_ %= bufferSize_;

    return true;
  }

private:
  char* buffer_;
  unsigned int bufferSize_;
  unsigned int formatBytes_;
  unsigned int inIndex_;
  unsigned int outIndex_;
};

//-----------------------------------------------------------------------------

// In order to satisfy WASAPI's buffer requirements, we need a means of converting sample rate
// between HW and the user. The WasapiResampler class is used to perform this conversion between
// HwIn->UserIn and UserOut->HwOut during the stream callback loop.
class WasapiResampler
{
public:
  WasapiResampler( bool isFloat, unsigned int bitsPerSample, unsigned int channelCount,
                   unsigned int inSampleRate, unsigned int outSampleRate )
    : _bytesPerSample( bitsPerSample / 8 )
    , _channelCount( channelCount )
    , _sampleRatio( ( float ) outSampleRate / inSampleRate )
    , _transformUnk( NULL )
    , _transform( NULL )
    , _mediaType( NULL )
    , _inputMediaType( NULL )
    , _outputMediaType( NULL )

    #ifdef __IWMResamplerProps_FWD_DEFINED__
      , _resamplerProps( NULL )
    #endif
  {
    // 1. Initialization

    MFStartup( MF_VERSION, MFSTARTUP_NOSOCKET );

    // 2. Create Resampler Transform Object

    CoCreateInstance( CLSID_CResamplerMediaObject, NULL, CLSCTX_INPROC_SERVER,
                      IID_IUnknown, ( void** ) &_transformUnk );

    _transformUnk->QueryInterface( IID_PPV_ARGS( &_transform ) );

    #ifdef __IWMResamplerProps_FWD_DEFINED__
      _transformUnk->QueryInterface( IID_PPV_ARGS( &_resamplerProps ) );
      _resamplerProps->SetHalfFilterLength( 60 ); // best conversion quality
    #endif

    // 3. Specify input / output format

    MFCreateMediaType( &_mediaType );
    _mediaType->SetGUID( MF_MT_MAJOR_TYPE, MFMediaType_Audio );
    _mediaType->SetGUID( MF_MT_SUBTYPE, isFloat ? MFAudioFormat_Float : MFAudioFormat_PCM );
    _mediaType->SetUINT32( MF_MT_AUDIO_NUM_CHANNELS, channelCount );
    _mediaType->SetUINT32( MF_MT_AUDIO_SAMPLES_PER_SECOND, inSampleRate );
    _mediaType->SetUINT32( MF_MT_AUDIO_BLOCK_ALIGNMENT, _bytesPerSample * channelCount );
    _mediaType->SetUINT32( MF_MT_AUDIO_AVG_BYTES_PER_SECOND, _bytesPerSample * channelCount * inSampleRate );
    _mediaType->SetUINT32( MF_MT_AUDIO_BITS_PER_SAMPLE, bitsPerSample );
    _mediaType->SetUINT32( MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE );

    MFCreateMediaType( &_inputMediaType );
    _mediaType->CopyAllItems( _inputMediaType.Get() );

    _transform->SetInputType( 0, _inputMediaType.Get(), 0 );

    MFCreateMediaType( &_outputMediaType );
    _mediaType->CopyAllItems( _outputMediaType.Get() );

    _outputMediaType->SetUINT32( MF_MT_AUDIO_SAMPLES_PER_SECOND, outSampleRate );
    _outputMediaType->SetUINT32( MF_MT_AUDIO_AVG_BYTES_PER_SECOND, _bytesPerSample * channelCount * outSampleRate );

    _transform->SetOutputType( 0, _outputMediaType.Get(), 0 );

    // 4. Send stream start messages to Resampler

    _transform->ProcessMessage( MFT_MESSAGE_COMMAND_FLUSH, 0 );
    _transform->ProcessMessage( MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0 );
    _transform->ProcessMessage( MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0 );
  }

  ~WasapiResampler()
  {
    // 8. Send stream stop messages to Resampler

    _transform->ProcessMessage( MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0 );
    _transform->ProcessMessage( MFT_MESSAGE_NOTIFY_END_STREAMING, 0 );

    // 9. Cleanup

    MFShutdown();
  }

  // The resampler takes no new input before it has given all of its output,
  // so call Pull() before, if maxOutSampleCount can be less than that.
  void Convert( char* outBuffer, const char* inBuffer, unsigned int inSampleCount, unsigned int& outSampleCount, int maxOutSampleCount = -1 )
  {
    unsigned int inputBufferSize = _bytesPerSample * _channelCount * inSampleCount;
    if ( _sampleRatio == 1 )
    {
      // no sample rate conversion required
      memcpy( outBuffer, inBuffer, inputBufferSize );
      outSampleCount = inSampleCount;
      return;
    }

    unsigned int outputBufferSize = 0;
    if ( maxOutSampleCount != -1 )
    {
      outputBufferSize = _bytesPerSample * _channelCount * maxOutSampleCount;
    }
    else
    {
      outputBufferSize = ( unsigned int ) ceilf( inputBufferSize * _sampleRatio ) + ( _bytesPerSample * _channelCount );
    }

    ComPtr<IMFMediaBuffer> rInBuffer = NULL;
    ComPtr<IMFSample> rInSample = NULL;
    BYTE* rInByteBuffer = NULL;

    // 5. Create Sample object from input data

    MFCreateMemoryBuffer( inputBufferSize, &rInBuffer );

    rInBuffer->Lock( &rInByteBuffer, NULL, NULL );
    memcpy( rInByteBuffer, inBuffer, inputBufferSize );
    rInBuffer->Unlock();
    rInByteBuffer = NULL;

    rInBuffer->SetCurrentLength( inputBufferSize );

    MFCreateSample( &rInSample );
    rInSample->AddBuffer( rInBuffer.Get() );

    // 6. Pass input data to Resampler

    _transform->ProcessInput( 0, rInSample.Get(), 0 );

    outSampleCount = Pull( outBuffer, outputBufferSize );
  }

  // Gets what is converted already, at most this number of bytes, and returns the frames.
  unsigned int Pull( char* outBuffer, unsigned int outputBufferSize )
  {
    if ( _sampleRatio == 1 ) return 0;

    // 7. Perform sample rate conversion

    ComPtr<IMFMediaBuffer> rOutBuffer = NULL;
    BYTE* rOutByteBuffer = NULL;

    MFT_OUTPUT_DATA_BUFFER rOutDataBuffer;
    DWORD rStatus;
    DWORD rBytes = outputBufferSize; // maximum bytes accepted per ProcessOutput

    // 7.1 Create Sample object for output data

    memset( &rOutDataBuffer, 0, sizeof rOutDataBuffer );
    MFCreateSample( &( rOutDataBuffer.pSample ) );
    MFCreateMemoryBuffer( rBytes, &rOutBuffer );
    rOutDataBuffer.pSample->AddBuffer( rOutBuffer.Get() );
    rOutDataBuffer.dwStreamID = 0;
    rOutDataBuffer.dwStatus = 0;
    rOutDataBuffer.pEvents = NULL;

    // 7.2 Get output data from Resampler

    if ( _transform->ProcessOutput( 0, 1, &rOutDataBuffer, &rStatus ) == MF_E_TRANSFORM_NEED_MORE_INPUT )
    {
      SAFE_RELEASE( rOutDataBuffer.pSample );
      return 0;
    }

    // 7.3 Write output data to outBuffer

    rOutDataBuffer.pSample->ConvertToContiguousBuffer( &rOutBuffer );
    rOutBuffer->GetCurrentLength( &rBytes );

    rOutBuffer->Lock( &rOutByteBuffer, NULL, NULL );
    memcpy( outBuffer, rOutByteBuffer, rBytes );
    rOutBuffer->Unlock();

    SAFE_RELEASE( rOutDataBuffer.pSample );
    return rBytes / _bytesPerSample / _channelCount;
  }

private:
  unsigned int _bytesPerSample;
  unsigned int _channelCount;
  float _sampleRatio;

  ComPtr<IUnknown> _transformUnk;
  ComPtr<IMFTransform> _transform;
  ComPtr<IMFMediaType> _mediaType;
  ComPtr<IMFMediaType> _inputMediaType;
  ComPtr<IMFMediaType> _outputMediaType;

  #ifdef __IWMResamplerProps_FWD_DEFINED__
    ComPtr<IWMResamplerProps> _resamplerProps;
  #endif
};

//-----------------------------------------------------------------------------

// The frames that WASAPI takes or gives at once in the default mode, or 0.
static unsigned int wasapiPeriod( IAudioClient *client, unsigned int rate )
{
  REFERENCE_TIME length = 0;
  return client->GetDevicePeriod( &length, NULL ) == S_OK ? ( unsigned int ) ( ( length * rate + 5000000 ) / 10000000 ) : 0;
}

// The buffer that WASAPI gives without a wish: two periods and a little more for
// the error of its timers.
static unsigned int wasapiUsualBuffer( unsigned int period ) { return 2 * period + ( period + 4 ) / 5; }

// The frames of the output that a duplex stream needs just after an input. The
// output comes with the input. Until the next one WASAPI takes as much as there
// was input, and a period more if it is sooner and the input later. Its usual
// buffer has room for that. Some devices, as virtual cables, now and then leave
// out a period of the input and give two together then. The ratio is the one of
// the rates of the output and the input.
static unsigned int wasapiReserve( unsigned int buffer, unsigned int period, unsigned int inputPeriod, double ratio )
{
  return buffer - period + 2 * ( inputPeriod ? ( unsigned int ) ceil( inputPeriod * ratio ) : period );
}

// Finds the places where WASAPI has lost input. As measured with Windows Server
// 2025, one loss marks two packets: the rest of the input before it, which has
// the right position, and then the first one after it. If the whole system was
// late, each packet that has waited is marked, but not always the first one
// after the loss. So marks that follow each other are one event, and only the
// positions tell if input was lost in it, and how often. Without them, the mark
// counts, once. The first packet after a start is always marked.
class WasapiInputGaps
{
public:
  // Call this for each packet that is taken. The place is the number of frames
  // that were taken before it.
  void packet( DWORD flags, UINT64 position, unsigned int frames, unsigned long long place, unsigned int period )
  {
    const bool marked = ( flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY ) != 0;
    const bool known = !( flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR );
    if ( marked && !marks_ ) {
      marks_ = true;
      told_ = first_;
    }
    if ( marks_ && ( known && known_ ? position > next_ : ( marked || !known ) && !told_ ) ) {
      add( place );
      told_ = true;
    }
    else if ( !marked && since_ >= period ) marks_ = false;
    since_ = marked ? frames : since_ + frames;
    first_ = false;
    known_ = known;
    next_ = position + frames;
  }

  // True once for each gap, if the frames before this place are used now.
  bool before( unsigned long long place )
  {
    unsigned int n = 0;
    while ( n < count_ && places_[n] < place ) n++;
    for ( unsigned int i=n; i<count_; i++ ) places_[i-n] = places_[i];
    count_ -= n;
    return n > 0;
  }

private:
  void add( unsigned long long place ) { if ( count_ < MOST ) places_[count_++] = place; }

  enum { MOST = 8 };                // more than the buffers have room for
  unsigned long long places_[MOST]; // gaps that the callback has not yet reached
  unsigned int count_ = 0;
  bool marks_ = false;              // there were packets with the mark, just before
  bool told_ = false;               // and a gap was found there
  unsigned int since_ = 0;          // frames since the start of the last one
  bool first_ = true;
  bool known_ = false;              // the last position
  UINT64 next_ = 0;                 // position of the next packet
};

//-----------------------------------------------------------------------------

// Says when an output plays its next frame, and if there was silence between
// two of them. The clock of the output knows the time as long as its buffer
// never ran empty. When WASAPI had not enough frames, it has
// played silence, and nobody knows how much of that its clock counts. Then
// there is no time until the client starts again.
class WasapiOutputClock
{
public:
  // WASAPI takes so many frames at once. With 0 it is the default of the device.
  void open( IAudioClient *client, unsigned int rate, unsigned int period )
  {
    client_ = client;
    clock_.Reset();
    // Without it, there are no time stamps, and silence of whole periods is
    // only found if it is long, see reserve().
    client->GetService( __uuidof( IAudioClock ), ( void** ) &clock_ );
    if ( clock_ && ( clock_->GetFrequency( &frequency_ ) != S_OK || frequency_ == 0 ) ) clock_.Reset();
    LARGE_INTEGER counts;
    QueryPerformanceFrequency( &counts );
    countsPerSecond_ = ( double ) counts.QuadPart;
    rate_ = rate;
    period_ = period;
    if ( period_ == 0 ) period_ = wasapiPeriod( client, rate );
    // The buffer is a little longer than two periods. If it is not, it runs
    // empty in normal use, and that does not show if there was silence.
    UINT32 size = 0;
    if ( client->GetBufferSize( &size ) != S_OK || period_ == 0 || size <= 2 * period_ ) clock_.Reset();
    if ( period_ == 0 ) period_ = rate / 100; // the usual one, for the rest
  }

  // Starts the client from the beginning. Its buffer must be empty.
  HRESULT restart( HANDLE event, bool wait )
  {
    HRESULT hr = client_->Stop();
    if ( SUCCEEDED( hr ) ) hr = client_->Reset();
    ResetEvent( event );
    if ( SUCCEEDED( hr ) ) hr = client_->Start();
    if ( SUCCEEDED( hr ) ) begin( event, wait );
    return hr;
  }

  // If the first buffer comes before the first period, WASAPI can take all of
  // it at once, and silence follows its last part. So wait for the period. A
  // duplex stream has to wait for its input anyway.
  void begin( HANDLE event, bool wait )
  {
    if ( wait ) WaitForSingleObject( event, 100 );
    // To start again makes a gap, unless only silence was played.
    for ( unsigned int i=0; i<places_; i++ )
      if ( place_[i].least > 0 ) tell( place_[i] );
    released_ = releasedBefore_ = taken_ = first_ = 0;
    padding_ = phase_ = 0;
    places_ = 0;
    hasOffset_ = filled_ = lateTold_ = false;
    moved_ = 0;
    late_ = lateTime_ = 0;
    zeros_ = 0;
    checkTime_ = now();
    emptyTime_ = silenceTime_ = 0;
    gap_ = silent_ = ranEmpty_ = false;
  }

  // Gives the frames that WASAPI has not yet taken. Call this in each cycle.
  HRESULT check( UINT32 &padding )
  {
    // Windows can stop this thread at any place, so take the time that is on
    // the safe side: this one for what comes later, the other one for a gap.
    const double before = now();
    HRESULT hr = client_->GetCurrentPadding( &padding );
    if ( FAILED( hr ) ) return hr;
    const double time = now();
    const unsigned long long takenBefore = taken_;
    taken_ = released_ - padding;
    checkTime_ = before;
    padding_ = padding;
    if ( padding > 0 ) silent_ = false;
    if ( released_ == 0 ) return hr;
    // WASAPI takes whole periods. If it got less, it has filled the period with
    // silence, and we see it here also if the buffer is full again.
    const unsigned int phase = period_ ? ( unsigned int ) ( ( released_ - padding ) % period_ ) : 0;
    const unsigned int phaseBefore = phase_;
    const bool filled = clock_ && phase != phaseBefore;
    phase_ = phase;
    // Without that, there can be silence since the one time, and there surely
    // is some time after the other one.
    const bool surely = padding == 0 && before > silenceTime_ + reserve();
    if ( filled || ( padding == 0 && time > emptyTime_ ) ) gap_ = true;
    if ( padding == 0 && ( ( filled && !ranEmpty_ ) || surely ) ) silent_ = true;
    if ( filled ) {
      filled_ = true;
      // Silence before the last frames that were released, or after them. It
      // is after them if the frames before were whole periods. If both can be,
      // the later one is sure.
      const bool earlier = ranEmpty_ && releasedBefore_ % period_ != phaseBefore;
      Place &found = place( padding == 0 && !( earlier && phase == releasedBefore_ % period_ ) ? released_ : ranEmpty_ ? releasedBefore_ : takenBefore );
      if ( !found.filled ) found.most++; // the clock can show it as one more
      found.filled = true;
      tell( found );
    }
    ranEmpty_ = false;
    if ( padding == 0 && time > emptyTime_ ) {
      Place &last = place( released_ );
      if ( before > silenceTime_ ) last.least = 1;
      if ( surely ) tell( last );
    }
    checkOffset();
    return hr;
  }

  // Call this after check(), when more frames are released. It must be known if
  // they are only silence while silenceHelps() is true.
  void release( unsigned int frames, bool silence )
  {
    zeros_ = silence ? zeros_ + frames : 0;
    const double time = now();
    // The buffer may have run empty since check(). Then the next one sees a
    // silence that is over.
    ranEmpty_ = released_ > 0 && time > std::max( emptyTime_, checkTime_ + playTime( padding_ ) - margin() );
    if ( ranEmpty_ ) {
      gap_ = true;
      place( released_ );
    }
    if ( places_ > 0 && place_[places_ - 1].frame == released_ ) {
      Place &last = place_[places_ - 1];
      const double periods = rate_ / ( double ) period_;
      if ( last.least > 0 ) last.least += ( int ) ( ( checkTime_ - silenceTime_ ) * periods );
      last.most = 1 + ( int ) std::max( 0., ( time - emptyTime_ ) * periods ) + last.filled;
    }
    releasedBefore_ = released_;
    released_ += frames;
    emptyTime_ = checkTime_ + playTime( padding_ + frames ) - margin();
    silenceTime_ = time + playTime( padding_ + frames + period_ ) + margin();
    silent_ = false;
  }

  // True if there is no time until the client starts again, somebody wants one,
  // and silence is surely being played now, so that a start makes no new gap.
  // It does not matter whether this is because there are no frames, or because
  // all that wait and the last two periods are silence. Then the frames that
  // wait outside of WASAPI must stay, or be silence as well.
  bool lost( bool wanted, bool restIsSafe ) const
  {
    return clock_ && ( used_ || wanted ) && gap_ && ( silent_ || ( restIsSafe && zeros_ >= padding_ + 2 * period_ ) );
  }

  // True if the client can start again when only silence is played.
  bool silenceHelps() const { return clock_ && used_ && gap_; }

  // True if silence is surely being played now. If that is only possible, it
  // must go on: to begin again would make a gap where maybe none was.
  bool ranEmpty() const { return silent_; }

  // False until all frames are played. What is written before that can come too
  // late for the next period, and nobody would know it.
  bool settled() const { return released_ == 0 || silent_; }

  // The frames that WASAPI takes at once.
  unsigned int period() const { return period_; }

  // The stream starts. The client can still have frames from the time before.
  void start()
  {
    underflows_ = 0;
    first_ = released_;
    hasOffset_ = false;
    moved_ = 0;
    late_ = lateTime_ = 0;
    lateTold_ = false;
  }

  // True once for each time that there was silence after a frame of this start.
  bool underflow()
  {
    if ( underflows_ == 0 ) return false;
    underflows_--;
    return true;
  }

  // A time in nanoseconds, or zero, and the seconds from then until the next
  // frame that is released is played.
  unsigned long long time( double &seconds )
  {
    used_ = true;
    if ( !clock_ ) return 0;
    UINT64 value = 0, counter = 0;
    // S_FALSE says that the position is not exact.
    if ( clock_->GetPosition( &value, &counter ) != S_OK || value == 0 ) return 0;
    // Afterwards, so that no gap before the position is missed.
    UINT32 padding;
    if ( check( padding ) != S_OK || gap_ ) return 0;
    // The clock stands still before the first frame, and after the last one
    // that it got. Nobody knows then when the next one is played.
    const double position = ( double ) value / frequency_ * rate_;
    if ( position >= released_ ) return 0;
    seconds = ( released_ - position ) / rate_;
    return counter * 100;
  }

private:
  // A place where there is silence, or where there can be: after so many frames.
  struct Place {
    unsigned long long frame;
    bool told;       // there is, and the callback gets a status
    bool filled;     // it has filled a part of a period
    int least, most; // periods that the clock stands still there, by the time
  };

  // There may be silence after this frame. If it fills a part of a period, the
  // next check() sees it. If not, the clock tells it later, because it stands
  // still in whole periods of silence. The time alone tells it much later, see
  // reserve(). If several callbacks in a row are too slow, the places are so
  // near to each other that the clock cannot always tell them apart.
  Place &place( unsigned long long frame )
  {
    for ( unsigned int i=0; i<places_; i++ )
      if ( place_[i].frame == frame ) return place_[i];
    if ( places_ == MOST ) removePlaces( 1 );
    const Place added = { frame, false, false, 0, 1 };
    return place_[places_++] = added;
  }

  void removePlaces( unsigned int number )
  {
    places_ -= number;
    for ( unsigned int i=0; i<places_; i++ ) place_[i] = place_[i + number];
  }

  void tell( Place &place )
  {
    if ( !place.told && place.frame > first_ ) underflows_++;
    place.told = true;
  }

  // Compares the clock with the time.
  void checkOffset()
  {
    UINT64 value = 0, counter = 0;
    if ( !clock_ || clock_->GetPosition( &value, &counter ) != S_OK || value == 0 ) return;
    const double position = ( double ) value / frequency_ * rate_;
    if ( position >= released_ ) return;
    const double offset = counter * 1e-7 * rate_ - position;
    // After a period that silence has filled, the position is not exact: it can
    // be wrong by nearly a period, in both directions.
    const double error = filled_ ? period_ : 1;
    unsigned int reached = 0, passed = 0, done = 0;
    while ( reached < places_ && place_[reached].frame <= position + error ) reached++;
    while ( passed < reached && place_[passed].frame + error < position ) passed++;

    // The silence that is known explains a part of the shift. The rest belongs
    // to the places where there was silence by the time, and what these cannot
    // explain to the other ones, first to that with the longest time.
    const double shift = hasOffset_ ? offset - offset_ : 0;
    int periods = shift > 0 ? ( int ) ( shift / period_ + 0.25 ) : 0;
    if ( reached > 0 ) {
      offset_ += periods * ( double ) period_;
      moved_ += periods;
      int least = 0, most = 0;
      for ( unsigned int i=0; i<reached; i++ ) {
        if ( !place_[i].told ) continue;
        least += place_[i].least;
        most += place_[i].most;
      }
      for ( unsigned int i=0; i<reached && moved_ > least; i++ ) {
        if ( place_[i].told || place_[i].least == 0 ) continue;
        tell( place_[i] );
        least += place_[i].least;
        most += place_[i].most;
      }
      while ( moved_ > most ) {
        Place *longest = NULL;
        for ( unsigned int i=0; i<reached; i++ )
          if ( !place_[i].told && ( !longest || place_[i].most > longest->most ) ) longest = &place_[i];
        if ( !longest ) break;
        tell( *longest );
        most += longest->most;
      }
      // While the clock is at a later place, it is not known how much of the
      // shift belongs to the last ones before it.
      done = passed;
      while ( passed < reached && done > 0 && !place_[done - 1].told ) done--;
      for ( unsigned int i=0; i<done; i++ )
        if ( place_[i].told ) moved_ -= std::min( moved_, place_[i].most );
      removePlaces( done );
    }
    // If the whole system was late, there was silence while frames were in the
    // buffer of WASAPI. Then only the clock shows it, at once or in steps.
    else {
      const double period = ( double ) period_ / rate_;
      if ( std::fabs( shift ) > 0.25 * period_ && position > first_ ) {
        late_ += shift;
        stepTime_ = checkTime_;
      }
      else if ( checkTime_ > stepTime_ + 5 * period ) {
        late_ = 0;
        lateTold_ = false;
      }
      // After a period that silence has filled, one period is no sure sign,
      // because the position can be wrong by that. And the first position after
      // the system was late is often an old one, so look once more.
      if ( late_ <= ( filled_ ? 1.5 : 0.5 ) * period_ ) lateTime_ = 0;
      else if ( lateTime_ == 0 ) lateTime_ = checkTime_;
      else if ( !lateTold_ && checkTime_ > lateTime_ + 0.25 * period ) {
        if ( places_ > 0 ) tell( place_[0] );
        else underflows_++;
        lateTold_ = true;
      }
    }
    if ( reached == done ) {
      // The clocks differ a little, and the values are not exact.
      const bool jump = !hasOffset_ || done > 0 || std::fabs( shift ) > 0.25 * period_;
      offset_ = jump ? offset : offset_ + 0.25 * shift;
      moved_ = 0;
    }
    hasOffset_ = true;
  }

  double now() const
  {
    LARGE_INTEGER counter;
    QueryPerformanceCounter( &counter );
    return counter.QuadPart / countsPerSecond_;
  }

  // WASAPI takes so many frames in the next periods and fills the last one.
  // A whole period of silence follows no sooner than after this time, and at
  // most a period later.
  double playTime( unsigned int frames ) const
  {
    return period_ ? ( ( frames + period_ - 1 ) / period_ ) * ( double ) period_ / rate_ : 0;
  }

  // Some systems have one more period in reserve. With Windows Server 2025 and
  // periods of 10 ms, they played on without a gap when the next frames came up
  // to 18 ms after the last ones were taken. It is not known if this time is
  // shorter with shorter periods.
  double reserve() const
  {
    const double period = ( double ) period_ / rate_;
    return std::max( period, 0.02 - period );
  }

  // For the error of its timer.
  double margin() const { return std::min( 0.002, period_ / 4. / rate_ ); }

  IAudioClient *client_ = NULL;
  ComPtr<IAudioClock> clock_;
  UINT64 frequency_ = 0;
  double countsPerSecond_ = 1;
  unsigned int rate_ = 1, period_ = 0;
  unsigned long long released_ = 0; // frames given to WASAPI
  unsigned int padding_ = 0;        // those that it had not yet taken
  unsigned int phase_ = 0;          // of the frames that are taken, in a period
  unsigned long long zeros_ = 0;    // the last frames that were released and are only silence
  double checkTime_ = 0;            // when these were read, in seconds
  double emptyTime_ = 0;            // the soonest time of a whole period of silence
  double silenceTime_ = 0;          // the latest one, without a reserve
  bool gap_ = false;                // there was silence after the first frame, or can have been
  bool silent_ = false;             // silence is surely being played
  bool ranEmpty_ = false;           // and maybe was before the last frames were released
  bool used_ = false;               // somebody has asked for the time
  unsigned long long taken_ = 0;    // frames that WASAPI had taken at the last check
  unsigned long long first_ = 0;    // frames released before the stream has started
  unsigned long long releasedBefore_ = 0; // frames given before the last ones
  unsigned int underflows_ = 0;     // so many callbacks must get a status
  enum { MOST = 8 };                // more than the clock is behind
  Place place_[MOST];               // that the clock has not yet passed
  unsigned int places_ = 0;
  bool filled_ = false;             // silence has filled a period since the client started
  bool hasOffset_ = false;
  double offset_ = 0;               // frames that the clock is behind the time
  int moved_ = 0;                   // periods more, at the places that it has reached
  double late_ = 0;                 // frames more, without a place, in the last steps
  double stepTime_ = 0;             // when the last step was seen
  double lateTime_ = 0;             // when they were first enough for a gap, or 0
  bool lateTold_ = false;           // the callback gets a status for these steps
};

//-----------------------------------------------------------------------------

// A structure to hold various information related to the WASAPI implementation.
struct WasapiHandle
{
  ComPtr<IAudioClient> captureAudioClient;
  ComPtr<IAudioClient> renderAudioClient;
  ComPtr<IMMDevice> renderDevice;
  ComPtr<IAudioCaptureClient> captureClient;
  ComPtr<IAudioRenderClient> renderClient;
  HANDLE captureEvent;
  HANDLE renderEvent;

  // For getStreamTimestamps(). Only the stream thread uses these.
  // The clocks count the frames of the device since its stream was opened.
  struct Anchor {
    double frame;                // number of a frame of the input
    unsigned long long time;     // when it was recorded, in nanoseconds, or 0
  };
  WasapiOutputClock outputClock;
  double waiting;                // frames of the output that wait in our buffer, before those of the callback
  bool outputBegun;              // false while the output of a duplex stream still waits
  unsigned int deviceRate[2];
  Anchor anchor, beforeGap;      // of the last packet, and of the last one before the input had a gap
  double gap;                    // number of the first frame after this gap
  double inputFrame;             // number of the first frame that the callback gets
  unsigned int inputPeriod;      // frames that WASAPI gives at once, or 0 if that is not known yet

  WasapiHandle()
  : captureAudioClient( NULL ),
    renderAudioClient( NULL ),
    captureClient( NULL ),
    renderClient( NULL ),
    captureEvent( NULL ),
    renderEvent( NULL ),
    waiting( 0 ),
    outputBegun( true ),
    inputPeriod( 0 )
  {
    deviceRate[0] = deviceRate[1] = 0;
    resetInput();
  }

  void resetInput( void )
  {
    anchor.frame = beforeGap.frame = gap = inputFrame = 0;
    anchor.time = beforeGap.time = 0;
  }
};

//-----------------------------------------------------------------------------

// True if the device was unplugged, disabled or reconfigured, or if the
// audio service is gone.  The stream cannot go on after any of these.
static bool wasapiDeviceIsLost( HRESULT hr )
{
  const HRESULT resourcesInvalidated = (HRESULT) 0x88890026L; // AUDCLNT_E_RESOURCES_INVALIDATED, not in all headers
  return hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING || hr == resourcesInvalidated;
}

//-----------------------------------------------------------------------------

RtApiWasapi::RtApiWasapi()
  : coInitialized_( false ), deviceEnumerator_( NULL )
{
  usesWorker_ = true;
  // WASAPI can run either apartment or multi-threaded
  HRESULT hr = CoInitialize( NULL );
  if ( !FAILED( hr ) )
    coInitialized_ = true;

  // Instantiate device enumerator
  hr = CoCreateInstance( __uuidof( MMDeviceEnumerator ), NULL,
                         CLSCTX_ALL, __uuidof( IMMDeviceEnumerator ),
                         ( void** ) &deviceEnumerator_ );
}

//-----------------------------------------------------------------------------

RtApiWasapi::~RtApiWasapi()
{
  detachGuard();
  MUTEX_LOCK( &stream_.mutex );
  if ( stream_.state != STREAM_CLOSED )
  {
    MUTEX_UNLOCK( &stream_.mutex );
    closeStream();
    MUTEX_LOCK( &stream_.mutex );
  }

  // No object of COM may be left when COM ends.
  deviceEnumerator_.Reset();

  // If this object previously called CoInitialize()
  if ( coInitialized_ )
    CoUninitialize();
  MUTEX_UNLOCK( &stream_.mutex );
}

//-----------------------------------------------------------------------------

unsigned int RtApiWasapi::getDefaultInputDevice( void )
{
  ComPtr<IMMDevice> devicePtr = NULL;
  LPWSTR defaultId = NULL;
  std::string id;
  
  if ( !deviceEnumerator_ ) return 0; // invalid ID
  errorText_.clear();

  // Get the default capture device Id.
  HRESULT hr = deviceEnumerator_->GetDefaultAudioEndpoint( eCapture, eConsole, &devicePtr );
  if ( FAILED( hr ) ) {
    errorText_ = "RtApiWasapi::getDefaultInputDevice: Unable to retrieve default capture device handle.";
    goto Release;
  }

  hr = devicePtr->GetId( &defaultId );
  if ( FAILED( hr ) ) {
    errorText_ = "RtApiWasapi::getDefaultInputDevice: Unable to get default capture device Id.";
    goto Release;
  }
  id = convertCharPointerToStdString( defaultId );

 Release:
  CoTaskMemFree( defaultId );

  if ( !errorText_.empty() ) {
    error( RTAUDIO_DRIVER_ERROR );
    return 0;
  }

  for ( unsigned int m=0; m<deviceIds_.size(); m++ ) {
    if ( deviceIds_[m].first == id ) {
      if ( deviceList_[m].isDefaultInput == false ) {
        deviceList_[m].isDefaultInput = true;
        for ( unsigned int j=m+1; j<deviceIds_.size(); j++ ) {
          // make sure any remaining devices are not listed as the default
          deviceList_[j].isDefaultInput = false;
        }
      }
      return deviceList_[m].ID;
    }
    deviceList_[m].isDefaultInput = false;
  }

  // If not found above, then do system probe of devices and try again.
  probeDevices();
  for ( unsigned int m=0; m<deviceIds_.size(); m++ ) {
    if ( deviceIds_[m].first == id ) return deviceList_[m].ID;
  }

  return 0;
}

//-----------------------------------------------------------------------------

unsigned int RtApiWasapi::getDefaultOutputDevice( void )
{
  ComPtr<IMMDevice> devicePtr = NULL;
  LPWSTR defaultId = NULL;
  std::string id;
  
  if ( !deviceEnumerator_ ) return 0; // invalid ID
  errorText_.clear();

  // Get the default render device Id.
  HRESULT hr = deviceEnumerator_->GetDefaultAudioEndpoint( eRender, eConsole, &devicePtr );
  if ( FAILED( hr ) ) {
    errorText_ = "RtApiWasapi::getDefaultOutputDevice: Unable to retrieve default render device handle.";
    goto Release;
  }

  hr = devicePtr->GetId( &defaultId );
  if ( FAILED( hr ) ) {
    errorText_ = "RtApiWasapi::getDefaultOutputDevice: Unable to get default render device Id.";
    goto Release;
  }
  id = convertCharPointerToStdString( defaultId );

 Release:
  CoTaskMemFree( defaultId );

  if ( !errorText_.empty() ) {
    error( RTAUDIO_DRIVER_ERROR );
    return 0;
  }

  for ( unsigned int m=0; m<deviceIds_.size(); m++ ) {
    if ( deviceIds_[m].first == id ) {
      if ( deviceList_[m].isDefaultOutput == false ) {
        deviceList_[m].isDefaultOutput = true;
        for ( unsigned int j=m+1; j<deviceIds_.size(); j++ ) {
          // make sure any remaining devices are not listed as the default
          deviceList_[j].isDefaultOutput = false;
        }
      }
      return deviceList_[m].ID;
    }
    deviceList_[m].isDefaultOutput = false;
  }

  // If not found above, then do system probe of devices and try again.
  probeDevices();
  for ( unsigned int m=0; m<deviceIds_.size(); m++ ) {
    if ( deviceIds_[m].first == id ) return deviceList_[m].ID;
  }

  return 0;
}

//-----------------------------------------------------------------------------

void RtApiWasapi::probeDevices( void )
{
  unsigned int captureDeviceCount = 0;
  unsigned int renderDeviceCount = 0;
  
  ComPtr<IMMDeviceCollection> captureDevices = NULL;
  ComPtr<IMMDeviceCollection> renderDevices = NULL;
  ComPtr<IMMDevice> devicePtr = NULL;

  LPWSTR defaultCaptureId = NULL;
  LPWSTR defaultRenderId = NULL;
  std::string defaultCaptureString;
  std::string defaultRenderString;

  unsigned int nDevices;
  bool isCaptureDevice = false;
  std::vector< std::pair< std::string, bool> > ids;
  LPWSTR deviceId = NULL;
  bool failed = true; // until the list is complete

  if ( !deviceEnumerator_ ) return;
  errorText_.clear();
  
  // Count capture devices
  HRESULT hr = deviceEnumerator_->EnumAudioEndpoints( eCapture, DEVICE_STATE_ACTIVE, &captureDevices );
  if ( FAILED( hr ) ) {
    errorText_ = "RtApiWasapi::probeDevices: Unable to retrieve capture device collection.";
    goto Exit;
  }

  hr = captureDevices->GetCount( &captureDeviceCount );
  if ( FAILED( hr ) ) {
    errorText_ = "RtApiWasapi::probeDevices: Unable to retrieve capture device count.";
    goto Exit;
  }

  // Count render devices
  hr = deviceEnumerator_->EnumAudioEndpoints( eRender, DEVICE_STATE_ACTIVE, &renderDevices );
  if ( FAILED( hr ) ) {
    errorText_ = "RtApiWasapi::probeDevices: Unable to retrieve render device collection.";
    goto Exit;
  }

  hr = renderDevices->GetCount( &renderDeviceCount );
  if ( FAILED( hr ) ) {
    errorText_ = "RtApiWasapi::probeDevices: Unable to retrieve render device count.";
    goto Exit;
  }

  nDevices = captureDeviceCount + renderDeviceCount;
  if ( nDevices == 0 ) {
    errorText_ = "RtApiWasapi::probeDevices: No devices found.";
    goto Exit;
  }

  // Get the default capture device Id.
  hr = deviceEnumerator_->GetDefaultAudioEndpoint( eCapture, eConsole, &devicePtr );
  if ( SUCCEEDED( hr) ) {
    hr = devicePtr->GetId( &defaultCaptureId );
    if ( FAILED( hr ) ) {
      errorText_ = "RtApiWasapi::probeDevices: Unable to get default capture device Id.";
      goto Exit;
    }
    defaultCaptureString = convertCharPointerToStdString( defaultCaptureId );
  }

  // Get the default render device Id.
  hr = deviceEnumerator_->GetDefaultAudioEndpoint( eRender, eConsole, &devicePtr );
  if ( SUCCEEDED( hr) ) {
    hr = devicePtr->GetId( &defaultRenderId );
    if ( FAILED( hr ) ) {
      errorText_ = "RtApiWasapi::probeDevices: Unable to get default render device Id.";
      goto Exit;
    }
    defaultRenderString = convertCharPointerToStdString( defaultRenderId );
  }
  
  // Collect device IDs with mode.
  for ( unsigned int n=0; n<nDevices; n++ ) {
    if ( n < renderDeviceCount ) {
      hr = renderDevices->Item( n, &devicePtr );
      if ( FAILED( hr ) ) {
        errorText_ = "RtApiWasapi::probeDevices: Unable to retrieve render device handle.";
        error( RTAUDIO_WARNING );
        continue;
      }
    }
    else {
      hr = captureDevices->Item( n - renderDeviceCount, &devicePtr );
      if ( FAILED( hr ) ) {
        errorText_ = "RtApiWasapi::probeDevices: Unable to retrieve capture device handle.";
        error( RTAUDIO_WARNING );
        continue;
      }
      isCaptureDevice = true;
    }

    hr = devicePtr->GetId( &deviceId );
    if ( FAILED( hr ) ) {
      errorText_ = "RtApiWasapi::probeDevices: Unable to get device Id.";
      error( RTAUDIO_WARNING );
      continue;
    }

    ids.push_back( std::pair< std::string, bool>(convertCharPointerToStdString(deviceId), isCaptureDevice) );
    CoTaskMemFree( deviceId );
  }

  // Fill or update the deviceList_ and also save a corresponding list of Ids.
  for ( unsigned int n=0; n<ids.size(); n++ ) {
    if ( std::find( deviceIds_.begin(), deviceIds_.end(), ids[n] ) != deviceIds_.end() ) {
      continue; // We already have this device.
    }
    else { // There is a new device to probe.
      RtAudio::DeviceInfo info;
      std::wstring temp = std::wstring(ids[n].first.begin(), ids[n].first.end());
      if ( probeDeviceInfo( info, (LPWSTR) temp.c_str(), ids[n].second ) == false ) continue; // ignore if probe fails
      deviceIds_.push_back( ids[n] );
      info.ID = currentDeviceId_++;  // arbitrary internal device ID
      info.uid = ids[n].first;
      deviceList_.push_back( info );
    }
  }

  // Remove any devices left in the list that are no longer available.
  unsigned int m;
  for ( std::vector< std::pair< std::string, bool> >::iterator it=deviceIds_.begin(); it!=deviceIds_.end(); ) {
    for ( m=0; m<ids.size(); m++ ) {
      if ( ids[m] == *it ) {
        ++it;
        break;
      }
    }
    if ( m == ids.size() ) { // not found so remove it from our two lists
      it = deviceIds_.erase(it);
      deviceList_.erase( deviceList_.begin() + distance(deviceIds_.begin(), it ) );
    }
  }

  // Set the default device flags in deviceList_.
  for ( m=0; m<deviceList_.size(); m++ ) {
    if ( deviceIds_[m].first == defaultRenderString )
      deviceList_[m].isDefaultOutput = true;
    else
      deviceList_[m].isDefaultOutput = false;
    if ( deviceIds_[m].first == defaultCaptureString )
      deviceList_[m].isDefaultInput = true;
    else
      deviceList_[m].isDefaultInput = false;
  }

  // The system has devices, but not one of them has answered.
  failed = deviceList_.empty();
  if ( failed ) errorText_ = "RtApiWasapi::probeDevices: No device could be probed.";

 Exit:
  // Release all references

  CoTaskMemFree( defaultCaptureId );
  CoTaskMemFree( defaultRenderId );

  // A device that left while the list was made gave a warning, and is not in
  // the list.  The others are.
  if ( failed ) {
    deviceList_.clear();
    deviceIds_.clear();
    error( RTAUDIO_DRIVER_ERROR );
  }
  return;
}

//-----------------------------------------------------------------------------

bool RtApiWasapi::probeDeviceInfo( RtAudio::DeviceInfo &info, LPWSTR deviceId, bool isCaptureDevice )
{
  PROPVARIANT deviceNameProp;
  PropVariantInit( &deviceNameProp ); // it is cleared below, also after an error
  ComPtr<IMMDevice> devicePtr = NULL;
  ComPtr<IAudioClient> audioClient = NULL;
  ComPtr<IPropertyStore> devicePropStore = NULL;

  WAVEFORMATEX* deviceFormat = NULL;
  WAVEFORMATEX* closestMatchFormat = NULL;

  errorText_.clear();

  // Get the device pointer from the device Id
  HRESULT hr = deviceEnumerator_->GetDevice( deviceId, &devicePtr );
  if ( FAILED( hr ) ) {
    errorText_ = "RtApiWasapi::probeDeviceInfo: Unable to retrieve device handle.";
    goto Exit;
  }

  // Get device name
  hr = devicePtr->OpenPropertyStore( STGM_READ, &devicePropStore );
  if ( FAILED( hr ) ) {
    errorText_ = "RtApiWasapi::probeDeviceInfo: Unable to open device property store.";
    goto Exit;
  }

  hr = devicePropStore->GetValue( PKEY_Device_FriendlyName, &deviceNameProp );
  if ( FAILED( hr ) || deviceNameProp.pwszVal == nullptr ) {
    errorText_ = "RtApiWasapi::probeDeviceInfo: Unable to retrieve device property: PKEY_Device_FriendlyName.";
    goto Exit;
  }

  info.name = convertCharPointerToStdString( deviceNameProp.pwszVal );

  // Get audio client
  hr = devicePtr->Activate( __uuidof( IAudioClient ), CLSCTX_ALL, NULL, ( void** ) &audioClient );
  if ( FAILED( hr ) ) {
    errorText_ = "RtApiWasapi::probeDeviceInfo: Unable to retrieve device audio client.";
    goto Exit;
  }

  hr = audioClient->GetMixFormat( &deviceFormat );
  if ( FAILED( hr ) ) {
    errorText_ = "RtApiWasapi::probeDeviceInfo: Unable to retrieve device mix format.";
    goto Exit;
  }

  // Set channel count
  if ( isCaptureDevice ) {
    info.inputChannels = deviceFormat->nChannels;
    info.outputChannels = 0;
    info.duplexChannels = 0;
  }
  else {
    info.inputChannels = 0;
    info.outputChannels = deviceFormat->nChannels;
    info.duplexChannels = 0;
  }

  // Set sample rates
  info.sampleRates.clear();

  // Allow support for all sample rates as we have a built-in sample rate converter.
  for ( unsigned int i = 0; i < MAX_SAMPLE_RATES; i++ ) {
    info.sampleRates.push_back( SAMPLE_RATES[i] );
  }
  info.preferredSampleRate = deviceFormat->nSamplesPerSec;

  // Set native formats
  info.nativeFormats = 0;

  if ( deviceFormat->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
       ( deviceFormat->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
         ( ( WAVEFORMATEXTENSIBLE* ) deviceFormat )->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT ) )
  {
    if ( deviceFormat->wBitsPerSample == 32 ) {
      info.nativeFormats |= RTAUDIO_FLOAT32;
    }
    else if ( deviceFormat->wBitsPerSample == 64 ) {
      info.nativeFormats |= RTAUDIO_FLOAT64;
    }
  }
  else if ( deviceFormat->wFormatTag == WAVE_FORMAT_PCM ||
            ( deviceFormat->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
              ( ( WAVEFORMATEXTENSIBLE* ) deviceFormat )->SubFormat == KSDATAFORMAT_SUBTYPE_PCM ) )
  {
    if ( deviceFormat->wBitsPerSample == 8 ) {
      info.nativeFormats |= RTAUDIO_SINT8;
    }
    else if ( deviceFormat->wBitsPerSample == 16 ) {
      info.nativeFormats |= RTAUDIO_SINT16;
    }
    else if ( deviceFormat->wBitsPerSample == 24 ) {
      info.nativeFormats |= RTAUDIO_SINT24;
    }
    else if ( deviceFormat->wBitsPerSample == 32 ) {
      info.nativeFormats |= RTAUDIO_SINT32;
    }
  }

 Exit:
  // Release all references
  PropVariantClear( &deviceNameProp );

  CoTaskMemFree( deviceFormat );
  CoTaskMemFree( closestMatchFormat );

  if ( !errorText_.empty() ) {
    error( RTAUDIO_WARNING );
    return false;
  }
  return true;
}

// The stream thread ends by itself after an error, for example when the
// device is gone.  Nothing of the stream may be freed or replaced before.
void RtApiWasapi::joinStreamThread( void )
{
  if ( !stream_.callbackInfo.thread ) return;
  WaitForSingleObject( ( void* ) stream_.callbackInfo.thread, INFINITE );
  CloseHandle( ( void* ) stream_.callbackInfo.thread );
  stream_.callbackInfo.thread = (ThreadHandle) NULL;
}

//-----------------------------------------------------------------------------

void RtApiWasapi::closeStream( void )
{
  if ( guard_->inCallback() ) { // this thread would wait for its own end
    errorText_ = "RtApiWasapi::closeStream: the stream cannot be closed by its own callback.";
    error( RTAUDIO_WARNING );
    return;
  }

  StreamLock lock( guard_ );
  MUTEX_LOCK( &stream_.mutex );
  if ( stream_.state == STREAM_CLOSED ) {
    errorText_ = "RtApiWasapi::closeStream: No open stream to close.";
    error( RTAUDIO_WARNING );
    MUTEX_UNLOCK( &stream_.mutex );
    return;
  }

  if ( stream_.state != STREAM_STOPPED )
  {
    MUTEX_UNLOCK( &stream_.mutex );
    stopStream();
    MUTEX_LOCK( &stream_.mutex );
  }
  joinStreamThread();

  // clean up stream memory

  if ( ( ( WasapiHandle* ) stream_.apiHandle )->captureEvent )
    CloseHandle( ( ( WasapiHandle* ) stream_.apiHandle )->captureEvent );

  if ( ( ( WasapiHandle* ) stream_.apiHandle )->renderEvent )
    CloseHandle( ( ( WasapiHandle* ) stream_.apiHandle )->renderEvent );

  delete ( WasapiHandle* ) stream_.apiHandle;
  stream_.apiHandle = NULL;

  for ( int i = 0; i < 2; i++ ) {
    if ( stream_.userBuffer[i] ) {
      free( stream_.userBuffer[i] );
      stream_.userBuffer[i] = 0;
    }
  }

  if ( stream_.deviceBuffer ) {
    free( stream_.deviceBuffer );
    stream_.deviceBuffer = 0;
  }

  clearStreamInfo();
  MUTEX_UNLOCK( &stream_.mutex );
}

//-----------------------------------------------------------------------------

RtAudioErrorType RtApiWasapi::startStream( void )
{
  StreamLock lock( guard_ );
  MUTEX_LOCK( &stream_.mutex );
  // The callback asked for a stop, and its thread is about to end.
  if ( stream_.state == STREAM_STOPPING && !guard_->inCallback() ) {
    joinStreamThread();
    stream_.state = STREAM_STOPPED;
  }

  if ( stream_.state != STREAM_STOPPED ) {
    if ( stream_.state == STREAM_RUNNING )
      errorText_ = "RtApiWasapi::startStream(): the stream is already running!";
    else if ( stream_.state == STREAM_STOPPING || stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiWasapi::startStream(): the stream is stopping or closed!";
    MUTEX_UNLOCK( &stream_.mutex );
    return error( RTAUDIO_WARNING );
  }

  /*
  #if defined( HAVE_GETTIMEOFDAY )
  gettimeofday( &stream_.lastTickTimestamp, NULL );
  #endif
  */
  
  joinStreamThread();

  // update stream state
  guard_->run++;
  stream_.state = STREAM_RUNNING;

  // create WASAPI stream thread
  stream_.callbackInfo.thread = ( ThreadHandle ) CreateThread( NULL, 0, runWasapiThread, this, CREATE_SUSPENDED, NULL );

  if ( !stream_.callbackInfo.thread ) {
    stream_.state = STREAM_STOPPED;
    errorText_ = "RtApiWasapi::startStream: Unable to instantiate callback thread.";
    MUTEX_UNLOCK( &stream_.mutex );
    return error( RTAUDIO_THREAD_ERROR );
  }
  else {
    SetThreadPriority( ( void* ) stream_.callbackInfo.thread, stream_.callbackInfo.priority );
    ResumeThread( ( void* ) stream_.callbackInfo.thread );
  }
  MUTEX_UNLOCK( &stream_.mutex );
  return RTAUDIO_NO_ERROR;
}

//-----------------------------------------------------------------------------

RtAudioErrorType RtApiWasapi::stopStream( void )
{
  if ( guard_->inCallback() ) { // the thread ends after this callback
    stream_.state = STREAM_STOPPING;
    return RTAUDIO_NO_ERROR;
  }

  StreamLock lock( guard_ );
  MUTEX_LOCK( &stream_.mutex );
  if ( stream_.state != STREAM_RUNNING && stream_.state != STREAM_STOPPING ) {
    if ( stream_.state == STREAM_STOPPED )
      errorText_ = "RtApiWasapi::stopStream(): the stream is already stopped!";
    else if ( stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiWasapi::stopStream(): the stream is closed!";
    MUTEX_UNLOCK( &stream_.mutex );
    return error( RTAUDIO_WARNING );
  }

  // inform stream thread by setting stream state to STREAM_STOPPING
  stream_.state = STREAM_STOPPING;
  joinStreamThread();
  stream_.state = STREAM_STOPPED; // the thread may have ended before by itself
  MUTEX_UNLOCK( &stream_.mutex );
  return RTAUDIO_NO_ERROR;
}

//-----------------------------------------------------------------------------

RtAudioErrorType RtApiWasapi::abortStream( void )
{
  if ( guard_->inCallback() ) { // the thread ends after this callback
    stream_.state = STREAM_STOPPING;
    return RTAUDIO_NO_ERROR;
  }

  StreamLock lock( guard_ );
  MUTEX_LOCK( &stream_.mutex );
  if ( stream_.state != STREAM_RUNNING ) {
    if ( stream_.state == STREAM_STOPPED )
      errorText_ = "RtApiWasapi::abortStream(): the stream is already stopped!";
    else if ( stream_.state == STREAM_STOPPING || stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiWasapi::abortStream(): the stream is stopping or closed!";
    MUTEX_UNLOCK( &stream_.mutex );
    return error( RTAUDIO_WARNING );
  }
    
  // inform stream thread by setting stream state to STREAM_STOPPING
  stream_.state = STREAM_STOPPING;
  joinStreamThread();
  stream_.state = STREAM_STOPPED; // the thread may have ended before by itself
  MUTEX_UNLOCK( &stream_.mutex );
  return RTAUDIO_NO_ERROR;
}

//-----------------------------------------------------------------------------

bool RtApiWasapi::probeDeviceOpen( unsigned int deviceId, StreamMode mode, unsigned int channels,
                                   unsigned int firstChannel, unsigned int sampleRate,
                                   RtAudioFormat format, unsigned int* bufferSize,
                                   RtAudio::StreamOptions* options )
{
  MUTEX_LOCK( &stream_.mutex );
  bool methodResult = FAILURE;
  ComPtr<IMMDevice> devicePtr = NULL;
  WAVEFORMATEX* deviceFormat = NULL;
  unsigned int bufferBytes;
  bool isInput = false;
  std::string id;

  unsigned int deviceIdx;
  for ( deviceIdx=0; deviceIdx<deviceList_.size(); deviceIdx++ ) {
    if ( deviceList_[deviceIdx].ID == deviceId ) {
      id = deviceIds_[deviceIdx].first;
      if ( deviceIds_[deviceIdx].second ) isInput = true;
      break;
    }
  }

  errorText_.clear();
  RtAudioErrorType errorType = RTAUDIO_INVALID_USE;
  if ( id.empty() ) {
    errorText_ = "RtApiWasapi::probeDeviceOpen: the device ID was not found!";
    MUTEX_UNLOCK( &stream_.mutex );
    return FAILURE;
  }

  if ( isInput && mode != INPUT ) {
    errorText_ = "RtApiWasapi::probeDeviceOpen: deviceId specified does not support output mode.";
    MUTEX_UNLOCK( &stream_.mutex );
    return FAILURE;
  }

  // Get the device pointer from the device Id
  errorType = RTAUDIO_DRIVER_ERROR;
  std::wstring temp = std::wstring(id.begin(), id.end());
  HRESULT hr = deviceEnumerator_->GetDevice( (LPWSTR)temp.c_str(), &devicePtr );
  if ( FAILED( hr ) ) {
    errorText_ = "RtApiWasapi::probeDeviceOpen: Unable to retrieve device handle.";
    MUTEX_UNLOCK( &stream_.mutex );
    return FAILURE;
  }
  
  // Create API handle if not already created.
  if ( !stream_.apiHandle )
    stream_.apiHandle = ( void* ) new WasapiHandle();

  // From here on there is something to close, here or if the second half of a
  // duplex stream fails.
  stream_.state = STREAM_STOPPED;

  if ( isInput ) {
    ComPtr<IAudioClient>& captureAudioClient = ( ( WasapiHandle* ) stream_.apiHandle )->captureAudioClient;

    hr = devicePtr->Activate( __uuidof( IAudioClient ), CLSCTX_ALL,
                              NULL, ( void** ) &captureAudioClient );
    if ( FAILED( hr ) ) {
      errorText_ = "RtApiWasapi::probeDeviceOpen: Unable to retrieve capture device audio client.";
      goto Exit;
    }

    hr = captureAudioClient->GetMixFormat( &deviceFormat );
    if ( FAILED( hr ) ) {
      errorText_ = "RtApiWasapi::probeDeviceOpen: Unable to retrieve capture device mix format.";
      goto Exit;
    }

    stream_.nDeviceChannels[mode] = deviceFormat->nChannels;
  }

  // If an output device and is configured for loopback (input mode)
  if ( isInput == false && mode == INPUT ) {
    // If renderAudioClient is not initialised, initialise it now
    ComPtr<IAudioClient>& renderAudioClient = ( ( WasapiHandle* ) stream_.apiHandle )->renderAudioClient;
    if ( !renderAudioClient ) {
      MUTEX_UNLOCK( &stream_.mutex );
      if ( !probeDeviceOpen( deviceId, OUTPUT, channels, firstChannel, sampleRate, format, bufferSize, options ) )
        return FAILURE; // openStream() closes what is left
      MUTEX_LOCK( &stream_.mutex );
    }

    // Retrieve captureAudioClient from our stream handle.
    ComPtr<IAudioClient>& captureAudioClient = ( ( WasapiHandle* ) stream_.apiHandle )->captureAudioClient;

    hr = devicePtr->Activate( __uuidof( IAudioClient ), CLSCTX_ALL,
                              NULL, ( void** ) &captureAudioClient );
    if ( FAILED( hr ) ) {
      errorText_ = "RtApiWasapi::probeDeviceOpen: Unable to retrieve render device audio client.";
      goto Exit;
    }

    hr = captureAudioClient->GetMixFormat( &deviceFormat );
    if ( FAILED( hr ) ) {
      errorText_ = "RtApiWasapi::probeDeviceOpen: Unable to retrieve render device mix format.";
      goto Exit;
    }

    stream_.nDeviceChannels[mode] = deviceFormat->nChannels;
  }

  // If output device and is configured for output.
  if ( isInput == false && mode == OUTPUT ) {
    // If renderAudioClient is already initialised, don't initialise it again
    ComPtr<IAudioClient>& renderAudioClient = ( ( WasapiHandle* ) stream_.apiHandle )->renderAudioClient;
    if ( renderAudioClient ) {
      methodResult = SUCCESS;
      goto Exit;
    }

    hr = devicePtr->Activate( __uuidof( IAudioClient ), CLSCTX_ALL,
                              NULL, ( void** ) &renderAudioClient );
    if ( FAILED( hr ) ) {
      errorText_ = "RtApiWasapi::probeDeviceOpen: Unable to retrieve render device audio client.";
      goto Exit;
    }

    ( ( WasapiHandle* ) stream_.apiHandle )->renderDevice = devicePtr;

    hr = renderAudioClient->GetMixFormat( &deviceFormat );
    if ( FAILED( hr ) ) {
      errorText_ = "RtApiWasapi::probeDeviceOpen: Unable to retrieve render device mix format.";
      goto Exit;
    }

    stream_.nDeviceChannels[mode] = deviceFormat->nChannels;
  }

  // Fill stream data
  if ( ( stream_.mode == OUTPUT && mode == INPUT ) ||
       ( stream_.mode == INPUT && mode == OUTPUT ) ) {
    stream_.mode = DUPLEX;
  }
  else {
    stream_.mode = mode;
  }

  stream_.deviceId[mode] = deviceId;
  stream_.doByteSwap[mode] = false;
  stream_.sampleRate = sampleRate;
  stream_.bufferSize = *bufferSize;
  stream_.nBuffers = 1;
  stream_.nUserChannels[mode] = channels;
  stream_.channelOffset[mode] = firstChannel;
  stream_.userFormat = format;
  stream_.deviceFormat[mode] = deviceList_[deviceIdx].nativeFormats;

  if ( options && options->flags & RTAUDIO_NONINTERLEAVED )
    stream_.userInterleaved = false;
  else
    stream_.userInterleaved = true;
  stream_.deviceInterleaved[mode] = true;

  // Set flags for buffer conversion.
  stream_.doConvertBuffer[mode] = false;
  if ( stream_.userFormat != stream_.deviceFormat[mode] ||
       stream_.nUserChannels[0] != stream_.nDeviceChannels[0] ||
       stream_.nUserChannels[1] != stream_.nDeviceChannels[1] )
    stream_.doConvertBuffer[mode] = true;
  else if ( stream_.userInterleaved != stream_.deviceInterleaved[mode] &&
            stream_.nUserChannels[mode] > 1 )
    stream_.doConvertBuffer[mode] = true;

  if ( stream_.doConvertBuffer[mode] )
    setConvertInfo( mode, firstChannel );

  // Allocate necessary internal buffers
  bufferBytes = stream_.nUserChannels[mode] * stream_.bufferSize * formatBytes( stream_.userFormat );

  stream_.userBuffer[mode] = ( char* ) calloc( bufferBytes, 1 );
  if ( !stream_.userBuffer[mode] ) {
    errorType = RTAUDIO_MEMORY_ERROR;
    errorText_ = "RtApiWasapi::probeDeviceOpen: Error allocating user buffer memory.";
    goto Exit;
  }

  if ( options && options->flags & RTAUDIO_SCHEDULE_REALTIME )
    stream_.callbackInfo.priority = 15;
  else
    stream_.callbackInfo.priority = 0;

  ///! TODO: RTAUDIO_MINIMIZE_LATENCY // Provide stream buffers directly to callback
  ///! TODO: RTAUDIO_HOG_DEVICE       // Exclusive mode

  methodResult = SUCCESS;

 Exit:
  //clean up
  CoTaskMemFree( deviceFormat );

  // if method failed, close the stream
  if ( methodResult == FAILURE )
  {
    const std::string text = errorText_;
    MUTEX_UNLOCK( &stream_.mutex );
    closeStream();
    MUTEX_LOCK( &stream_.mutex );
    errorText_ = text;
  }

  if ( !errorText_.empty() ) {
    const std::string text = errorText_;
    error( errorType );
    if ( methodResult == FAILURE ) errorText_ = text; // openStream() reports it once more
  }

  MUTEX_UNLOCK( &stream_.mutex );
  return methodResult;
}

//=============================================================================

DWORD WINAPI RtApiWasapi::runWasapiThread( void* wasapiPtr )
{
  if ( wasapiPtr )
    ( ( RtApiWasapi* ) wasapiPtr )->wasapiThread();

  return 0;
}

//-----------------------------------------------------------------------------

RtAudio::StreamTimestamps RtApiWasapi::getStreamTimestamps( void ) const
{
  return guard_->readTimes( [this]( RtAudio::StreamTimestamps &times ) {
    WasapiHandle *handle = ( WasapiHandle* ) stream_.apiHandle;
    if ( stream_.mode != INPUT ) {
      double seconds = 0;
      const unsigned long long time = handle->outputClock.time( seconds );
      // Until the output of a duplex stream begins, nobody knows how much silence comes first.
      setTime( times.hasOutputTime, times.outputTime, handle->outputBegun ? time : 0, ( seconds + handle->waiting / handle->deviceRate[0] ) * 1e9 );
    }
    if ( stream_.mode != OUTPUT ) {
      const WasapiHandle::Anchor &anchor = handle->inputFrame < handle->gap ? handle->beforeGap : handle->anchor;
      setTime( times.hasInputTime, times.inputTime, anchor.time, ( handle->inputFrame - anchor.frame ) * 1e9 / handle->deviceRate[1] );
    }
  } );
}

//-----------------------------------------------------------------------------

void RtApiWasapi::wasapiThread()
{
  // as this is a new thread, we must CoInitialize it
  CoInitialize( NULL );

  HRESULT hr = S_OK;

  ComPtr<IAudioClient> captureAudioClient = ( ( WasapiHandle* ) stream_.apiHandle )->captureAudioClient;
  ComPtr<IAudioClient> renderAudioClient = ( ( WasapiHandle* ) stream_.apiHandle )->renderAudioClient;
  ComPtr<IAudioCaptureClient> captureClient = ( ( WasapiHandle* ) stream_.apiHandle )->captureClient;
  ComPtr<IAudioRenderClient> renderClient = ( ( WasapiHandle* ) stream_.apiHandle )->renderClient;
  HANDLE captureEvent = ( ( WasapiHandle* ) stream_.apiHandle )->captureEvent;
  HANDLE renderEvent = ( ( WasapiHandle* ) stream_.apiHandle )->renderEvent;

  WAVEFORMATEX* captureFormat = NULL;
  WAVEFORMATEX* renderFormat = NULL;
  float captureSrRatio = 0.0f;
  float renderSrRatio = 0.0f;
  WasapiBuffer captureBuffer;
  WasapiBuffer renderBuffer;
  WasapiResampler* captureResampler = NULL;
  WasapiResampler* renderResampler = NULL;

  // declare local stream variables
  RtAudioCallback callback = stream_.callbackInfo.callback;
  BYTE* streamBuffer = NULL;
  DWORD captureFlags = 0;
  unsigned int bufferFrameCount = 0;
  unsigned int numFramesPadding = 0;
  unsigned int convBufferSize = 0;
  bool loopbackEnabled = stream_.deviceId[INPUT] == stream_.deviceId[OUTPUT];
  bool callbackPushed = true;
  bool callbackPulled = false;
  bool callbackStopped = false;
  int callbackResult = 0;
  unsigned long long renderPushed = 0;   // frames of the callback given to renderBuffer
  unsigned long long renderReleased = 0; // frames of renderBuffer given to WASAPI
  unsigned long long renderEnd = 0;      // renderPushed after the last buffer of the callback
  unsigned int capturedFrames = 0;       // frames of the next buffer of the callback so far
  unsigned long long capturePushed = 0;  // frames of WASAPI given to captureBuffer
  WasapiInputGaps inputGaps;
  unsigned long long callbackFrames = 0; // frames that the callback has given or got
  WasapiHandle* handle = ( WasapiHandle* ) stream_.apiHandle;

  // for the output of a duplex stream
  bool outputBegun = false;              // there is enough of it to go on without a gap
  bool inputCame = false;                // all input was taken, and then some has come
  unsigned long long waitEnd = 0;        // when the thread had last waited for input
  bool firstTry = true;                  // to begin, since the start
  unsigned long long enoughTime = 0;     // when there was enough output to begin at any time
  unsigned long long enoughFrames = 0;   // callbackFrames at that time
  unsigned int slowCallbacks = 0;        // one after the other, each longer than its buffer
  unsigned int inputPeriod = 0;          // frames that WASAPI gives at once
  unsigned int renderNeed = 0;           // frames that the output needs after an input, if the callback has got all of it
  unsigned int renderUsual = 0;          // frames that the buffer of the device usually has
  unsigned int renderRoom = 0;           // frames of the callback that can wait in renderBuffer
  long long renderSilence = 0;           // frames of silence put before those of the callback, less those dropped

  // convBuffer is used to store converted buffers between WASAPI and the user
  char* convBuffer = NULL;
  unsigned int convBuffSize = 0;
  unsigned int deviceBuffSize = 0;

  std::string errorText;
  RtAudioErrorType errorType = RTAUDIO_DRIVER_ERROR;

  // Attempt to assign "Pro Audio" characteristic to thread
  HMODULE AvrtDll = LoadLibraryW( L"AVRT.dll" );
  if ( AvrtDll ) {
    DWORD taskIndex = 0;
    TAvSetMmThreadCharacteristicsPtr AvSetMmThreadCharacteristicsPtr =
      ( TAvSetMmThreadCharacteristicsPtr ) (void(*)()) GetProcAddress( AvrtDll, "AvSetMmThreadCharacteristicsW" );
    AvSetMmThreadCharacteristicsPtr( L"Pro Audio", &taskIndex );
    FreeLibrary( AvrtDll );
  }

  // start capture stream if applicable
  if ( captureAudioClient ) {
    hr = captureAudioClient->GetMixFormat( &captureFormat );
    if ( FAILED( hr ) ) {
      errorText = "RtApiWasapi::wasapiThread: Unable to retrieve device mix format.";
      goto Exit;
    }

    // init captureResampler
    captureResampler = new WasapiResampler( stream_.deviceFormat[INPUT] == RTAUDIO_FLOAT32 || stream_.deviceFormat[INPUT] == RTAUDIO_FLOAT64,
                                            formatBytes( stream_.deviceFormat[INPUT] ) * 8, stream_.nDeviceChannels[INPUT],
                                            captureFormat->nSamplesPerSec, stream_.sampleRate );

    captureSrRatio = ( ( float ) captureFormat->nSamplesPerSec / stream_.sampleRate );

    if ( !captureClient ) {
      ComPtr<IAudioClient3> captureAudioClient3 = nullptr;
      captureAudioClient->QueryInterface( __uuidof( IAudioClient3 ), ( void** ) &captureAudioClient3 );
      if ( captureAudioClient3 && !loopbackEnabled )
      {
        UINT32 Ignore;
        UINT32 MinPeriodInFrames;
        hr = captureAudioClient3->GetSharedModeEnginePeriod( captureFormat,
                                                             &Ignore,
                                                             &Ignore,
                                                             &MinPeriodInFrames,
                                                             &Ignore );
        if ( FAILED( hr ) ) {
          errorText = "RtApiWasapi::wasapiThread: Unable to initialize capture audio client.";
          goto Exit;
        }
        
        hr = captureAudioClient3->InitializeSharedAudioStream( AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                                               MinPeriodInFrames,
                                                               captureFormat,
                                                               NULL );
        handle->inputPeriod = MinPeriodInFrames;
      }
      else
      {
        hr = captureAudioClient->Initialize( AUDCLNT_SHAREMODE_SHARED,
                                             loopbackEnabled ? AUDCLNT_STREAMFLAGS_LOOPBACK : AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                             0,
                                             0,
                                             captureFormat,
                                             NULL );
      }

      if ( FAILED( hr ) ) {
        errorText = "RtApiWasapi::wasapiThread: Unable to initialize capture audio client.";
        goto Exit;
      }

      hr = captureAudioClient->GetService( __uuidof( IAudioCaptureClient ),
                                           ( void** ) &captureClient );
      if ( FAILED( hr ) ) {
        errorText = "RtApiWasapi::wasapiThread: Unable to retrieve capture client handle.";
        goto Exit;
      }

      // don't configure captureEvent if in loopback mode
      if ( !loopbackEnabled )
      {
        // configure captureEvent to trigger on every available capture buffer
        captureEvent = CreateEvent( NULL, FALSE, FALSE, NULL );
        if ( !captureEvent ) {
          errorType = RTAUDIO_SYSTEM_ERROR;
          errorText = "RtApiWasapi::wasapiThread: Unable to create capture event.";
          goto Exit;
        }

        hr = captureAudioClient->SetEventHandle( captureEvent );
        if ( FAILED( hr ) ) {
          errorText = "RtApiWasapi::wasapiThread: Unable to set capture event handle.";
          goto Exit;
        }

        ( ( WasapiHandle* ) stream_.apiHandle )->captureEvent = captureEvent;
      }

      ( ( WasapiHandle* ) stream_.apiHandle )->captureClient = captureClient;

      // reset the capture stream
      hr = captureAudioClient->Reset();
      if ( FAILED( hr ) ) {
        errorText = "RtApiWasapi::wasapiThread: Unable to reset capture stream.";
        goto Exit;
      }

      // start the capture stream
      hr = captureAudioClient->Start();
      if ( FAILED( hr ) ) {
        errorText = "RtApiWasapi::wasapiThread: Unable to start capture stream.";
        goto Exit;
      }
    }
    handle->resetInput();
    handle->deviceRate[INPUT] = captureFormat->nSamplesPerSec;
    handle->inputPeriod = handle->inputPeriod ? handle->inputPeriod : wasapiPeriod( captureAudioClient.Get(), captureFormat->nSamplesPerSec );
    inputPeriod = handle->inputPeriod;

    unsigned int inBufferSize = 0;
    hr = captureAudioClient->GetBufferSize( &inBufferSize );
    if ( FAILED( hr ) ) {
      errorText = "RtApiWasapi::wasapiThread: Unable to get capture buffer size.";
      goto Exit;
    }

    // scale outBufferSize according to stream->user sample rate ratio
    unsigned int outBufferSize = ( unsigned int ) ceilf( stream_.bufferSize * captureSrRatio ) * stream_.nDeviceChannels[INPUT];
    inBufferSize *= stream_.nDeviceChannels[INPUT];

    // set captureBuffer size
    captureBuffer.setBufferSize( inBufferSize + outBufferSize, formatBytes( stream_.deviceFormat[INPUT] ) );
  }

  // start render stream if applicable
  if ( renderAudioClient ) {
    hr = renderAudioClient->GetMixFormat( &renderFormat );
    if ( FAILED( hr ) ) {
      errorText = "RtApiWasapi::wasapiThread: Unable to retrieve device mix format.";
      goto Exit;
    }

    // init renderResampler
    renderResampler = new WasapiResampler( stream_.deviceFormat[OUTPUT] == RTAUDIO_FLOAT32 || stream_.deviceFormat[OUTPUT] == RTAUDIO_FLOAT64,
                                           formatBytes( stream_.deviceFormat[OUTPUT] ) * 8, stream_.nDeviceChannels[OUTPUT],
                                           stream_.sampleRate, renderFormat->nSamplesPerSec );

    renderSrRatio = ( ( float ) renderFormat->nSamplesPerSec / stream_.sampleRate );

    if ( !renderClient ) {
      UINT32 MinPeriodInFrames = 0, DefaultPeriodInFrames = 0;
      ComPtr<IAudioClient3> renderAudioClient3 = nullptr;
      renderAudioClient->QueryInterface( __uuidof( IAudioClient3 ), ( void** ) &renderAudioClient3 );
      if ( renderAudioClient3 )
      {
        UINT32 Ignore;
        hr = renderAudioClient3->GetSharedModeEnginePeriod( renderFormat,
                                                            &DefaultPeriodInFrames,
                                                            &Ignore,
                                                            &MinPeriodInFrames,
                                                            &Ignore );
        if ( FAILED( hr ) ) {
          errorText = "RtApiWasapi::wasapiThread: Unable to initialize render audio client.";
          goto Exit;
        }
      }

      // WASAPI can stand still for a period or two, and then take more at once
      // than its usual buffer has. A duplex stream has more output that waits,
      // so ask for a buffer that takes all of it. That is not possible with
      // the shorter periods of some devices.
      bool initialized = false;
      if ( captureAudioClient && MinPeriodInFrames == DefaultPeriodInFrames ) {
        const unsigned int period = wasapiPeriod( renderAudioClient.Get(), renderFormat->nSamplesPerSec );
        const double frames = wasapiReserve( wasapiUsualBuffer( period ), period, inputPeriod, ( double ) renderFormat->nSamplesPerSec / handle->deviceRate[INPUT] )
                              + ceilf( stream_.bufferSize * renderSrRatio );
        const double least = wasapiUsualBuffer( period );
        initialized = period > 0 && SUCCEEDED( renderAudioClient->Initialize( AUDCLNT_SHAREMODE_SHARED,
                                                                              AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                                                              ( REFERENCE_TIME ) ( std::max( frames, least ) * 1e7 / renderFormat->nSamplesPerSec + 1 ),
                                                                              0,
                                                                              renderFormat,
                                                                              NULL ) );
      }

      // A client that has refused may not take another call, so go on with a new one.
      if ( captureAudioClient && MinPeriodInFrames == DefaultPeriodInFrames && !initialized ) {
        renderAudioClient.Reset();
        renderAudioClient3.Reset();
        hr = handle->renderDevice->Activate( __uuidof( IAudioClient ), CLSCTX_ALL, NULL, ( void** ) &renderAudioClient );
        if ( FAILED( hr ) ) {
          errorText = "RtApiWasapi::wasapiThread: Unable to retrieve render device audio client.";
          goto Exit;
        }
        handle->renderAudioClient = renderAudioClient;
        if ( MinPeriodInFrames ) renderAudioClient->QueryInterface( __uuidof( IAudioClient3 ), ( void** ) &renderAudioClient3 );
      }

      if ( initialized ) hr = S_OK;
      else if ( renderAudioClient3 )
      {
        hr = renderAudioClient3->InitializeSharedAudioStream( AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                                              MinPeriodInFrames,
                                                              renderFormat,
                                                              NULL );
      }
      else
      {
        hr = renderAudioClient->Initialize( AUDCLNT_SHAREMODE_SHARED,
                                            AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                            0,
                                            0,
                                            renderFormat,
                                            NULL );
      }

      if ( FAILED( hr ) ) {
        errorText = "RtApiWasapi::wasapiThread: Unable to initialize render audio client.";
        goto Exit;
      }

      hr = renderAudioClient->GetService( __uuidof( IAudioRenderClient ),
                                          ( void** ) &renderClient );
      if ( FAILED( hr ) ) {
        errorText = "RtApiWasapi::wasapiThread: Unable to retrieve render client handle.";
        goto Exit;
      }

      // configure renderEvent to trigger on every available render buffer
      renderEvent = CreateEvent( NULL, FALSE, FALSE, NULL );
      if ( !renderEvent ) {
        errorType = RTAUDIO_SYSTEM_ERROR;
        errorText = "RtApiWasapi::wasapiThread: Unable to create render event.";
        goto Exit;
      }

      hr = renderAudioClient->SetEventHandle( renderEvent );
      if ( FAILED( hr ) ) {
        errorText = "RtApiWasapi::wasapiThread: Unable to set render event handle.";
        goto Exit;
      }

      ( ( WasapiHandle* ) stream_.apiHandle )->renderClient = renderClient;
      ( ( WasapiHandle* ) stream_.apiHandle )->renderEvent = renderEvent;

      // reset the render stream
      hr = renderAudioClient->Reset();
      if ( FAILED( hr ) ) {
        errorText = "RtApiWasapi::wasapiThread: Unable to reset render stream.";
        goto Exit;
      }

      // start the render stream
      hr = renderAudioClient->Start();
      if ( FAILED( hr ) ) {
        errorText = "RtApiWasapi::wasapiThread: Unable to start render stream.";
        goto Exit;
      }

      handle->outputClock.open( renderAudioClient.Get(), renderFormat->nSamplesPerSec, MinPeriodInFrames );
      handle->outputClock.begin( renderEvent, !captureAudioClient );
    }
    else {
      // The client goes on while the stream is stopped, and mostly runs empty.
      // Then its clock is wrong, but nothing is played, so it can start again.
      UINT32 padding = 0;
      if ( FAILED( handle->outputClock.check( padding ) ) || padding == 0 ) {
        hr = handle->outputClock.restart( renderEvent, !captureAudioClient );
        if ( FAILED( hr ) ) {
          errorText = "RtApiWasapi::wasapiThread: Unable to restart render stream.";
          goto Exit;
        }
      }
    }
    handle->deviceRate[OUTPUT] = renderFormat->nSamplesPerSec;

    unsigned int outBufferSize = 0;
    hr = renderAudioClient->GetBufferSize( &outBufferSize );
    if ( FAILED( hr ) ) {
      errorText = "RtApiWasapi::wasapiThread: Unable to get render buffer size.";
      goto Exit;
    }

    // scale inBufferSize according to user->stream sample rate ratio
    unsigned int inBufferSize = ( unsigned int ) ceilf( stream_.bufferSize * renderSrRatio ) * stream_.nDeviceChannels[OUTPUT];
    outBufferSize *= stream_.nDeviceChannels[OUTPUT];

    // set renderBuffer size
    renderRoom = inBufferSize + outBufferSize;
    if ( captureAudioClient ) {
      const unsigned int channels = stream_.nDeviceChannels[OUTPUT], all = outBufferSize / channels;
      const unsigned int period = std::min( handle->outputClock.period(), all );
      renderUsual = wasapiUsualBuffer( period );
      if ( all < renderUsual + period ) renderUsual = all; // it was opened without a wish
      renderNeed = wasapiReserve( renderUsual, period, inputPeriod, ( double ) handle->deviceRate[OUTPUT] / handle->deviceRate[INPUT] );
      // Before the output begins, all of this waits here, and one buffer more.
      // Later there is no more than what else fits into the one of WASAPI, and
      // no more in both than with its usual one.
      const unsigned int most = ( renderNeed + 2 ) * channels + 2 * inBufferSize, usual = renderUsual * channels;
      renderBuffer.setBufferSize( std::max( most, renderRoom ), formatBytes( stream_.deviceFormat[OUTPUT] ) );
      const unsigned int both = std::max( inBufferSize + 2 * usual, most );
      renderRoom = std::max( inBufferSize + period * channels, both > outBufferSize ? both - outBufferSize : 0 );
    }
    else
      renderBuffer.setBufferSize( renderRoom, formatBytes( stream_.deviceFormat[OUTPUT] ) );
  }

  // malloc buffer memory
  if ( stream_.mode == INPUT )
  {
    using namespace std; // for ceilf
    convBuffSize = ( unsigned int ) ( ceilf( stream_.bufferSize * captureSrRatio ) ) * stream_.nDeviceChannels[INPUT] * formatBytes( stream_.deviceFormat[INPUT] );
    deviceBuffSize = stream_.bufferSize * stream_.nDeviceChannels[INPUT] * formatBytes( stream_.deviceFormat[INPUT] );
  }
  else if ( stream_.mode == OUTPUT )
  {
    convBuffSize = ( unsigned int ) ( ceilf( stream_.bufferSize * renderSrRatio ) ) * stream_.nDeviceChannels[OUTPUT] * formatBytes( stream_.deviceFormat[OUTPUT] );
    deviceBuffSize = stream_.bufferSize * stream_.nDeviceChannels[OUTPUT] * formatBytes( stream_.deviceFormat[OUTPUT] );
  }
  else if ( stream_.mode == DUPLEX )
  {
    convBuffSize = std::max( ( unsigned int ) ( ceilf( stream_.bufferSize * captureSrRatio ) ) * stream_.nDeviceChannels[INPUT] * formatBytes( stream_.deviceFormat[INPUT] ),
                             ( unsigned int ) ( ceilf( stream_.bufferSize * renderSrRatio ) ) * stream_.nDeviceChannels[OUTPUT] * formatBytes( stream_.deviceFormat[OUTPUT] ) );
    deviceBuffSize = std::max( stream_.bufferSize * stream_.nDeviceChannels[INPUT] * formatBytes( stream_.deviceFormat[INPUT] ),
                               stream_.bufferSize * stream_.nDeviceChannels[OUTPUT] * formatBytes( stream_.deviceFormat[OUTPUT] ) );
  }

  convBuffSize *= 2; // allow overflow for *SrRatio remainders
  convBuffer = ( char* ) calloc( convBuffSize, 1 );
  free( stream_.deviceBuffer ); // of an earlier start
  stream_.deviceBuffer = ( char* ) calloc( deviceBuffSize, 1 );
  if ( !convBuffer || !stream_.deviceBuffer ) {
    errorType = RTAUDIO_MEMORY_ERROR;
    errorText = "RtApiWasapi::wasapiThread: Error allocating device buffer memory.";
    goto Exit;
  }

  // What the client has recorded before, while the stream was stopped, is too late already.
  while ( captureAudioClient ) {
    hr = captureClient->GetBuffer( &streamBuffer, &bufferFrameCount, &captureFlags, NULL, NULL );
    if ( SUCCEEDED( hr ) ) hr = captureClient->ReleaseBuffer( bufferFrameCount );
    if ( FAILED( hr ) ) {
      errorText = "RtApiWasapi::wasapiThread: Unable to empty the capture buffer.";
      goto Exit;
    }
    if ( bufferFrameCount == 0 ) break;
  }
  handle->outputClock.start();

  stream_.latency[OUTPUT] = stream_.latency[INPUT] = 0; // until the output begins

  // stream process loop
  while ( stream_.state != STREAM_STOPPING ) {
    if ( !callbackPulled ) {
      // Callback Input
      // ==============
      // 1. Pull callback buffer from inputBuffer
      // 2. If 1. was successful: Convert callback buffer to user sample rate and channel count
      //                          Convert callback buffer to user format

      if ( captureAudioClient )
      {
        // What is converted already stays in deviceBuffer when captureBuffer
        // has no more, and the next round goes on after it.
        while ( capturedFrames < stream_.bufferSize )
        {
          const unsigned int frameBytes = stream_.nDeviceChannels[INPUT] * formatBytes( stream_.deviceFormat[INPUT] );
          const unsigned int missing = stream_.bufferSize - capturedFrames;
          char* place = stream_.deviceBuffer + capturedFrames * frameBytes;

          // First what did not fit into the last buffer
          unsigned int convSamples = captureResampler->Pull( place, missing * frameBytes );
          if ( convSamples == 0 )
          {
            // Pull callback buffer from inputBuffer
            const unsigned int samplesToPull = std::max( ( unsigned int ) floorf( missing * captureSrRatio ), 1u );
            if ( !captureBuffer.pullBuffer( convBuffer,
                                            samplesToPull * stream_.nDeviceChannels[INPUT],
                                            stream_.deviceFormat[INPUT] ) )
            {
              break;
            }

            // Convert callback buffer to user sample rate
            captureResampler->Convert( place, convBuffer, samplesToPull, convSamples, missing );
          }
          capturedFrames += convSamples;
        }
        callbackPulled = capturedFrames == stream_.bufferSize;

        if ( callbackPulled )
        {
          capturedFrames = 0;
          if ( stream_.doConvertBuffer[INPUT] ) {
            // Convert callback buffer to user format
            convertBuffer( stream_.userBuffer[INPUT],
                           stream_.deviceBuffer,
                           stream_.convertInfo[INPUT] );
          }
          else {
            // no further conversion, simple copy deviceBuffer to userBuffer
            memcpy( stream_.userBuffer[INPUT],
                    stream_.deviceBuffer,
                    stream_.bufferSize * stream_.nUserChannels[INPUT] * formatBytes( stream_.userFormat ) );
          }
        }
      }
      else {
        // if there is no capture stream, set callbackPulled flag
        callbackPulled = true;
      }

      // Execute Callback
      // ================
      // 1. Execute user callback method
      // 2. Handle return value from callback

      // if callback has not requested the stream to stop
      if ( callbackPulled && !callbackStopped ) {
        // The resamplers keep some frames back, so count at the rate of the stream.
        if ( renderAudioClient )
          handle->waiting = ( double ) callbackFrames * handle->deviceRate[OUTPUT] / stream_.sampleRate + ( double ) renderSilence - ( double ) renderReleased;
        handle->outputBegun = outputBegun || !captureAudioClient;
        if ( captureAudioClient )
          handle->inputFrame = ( double ) callbackFrames * handle->deviceRate[INPUT] / stream_.sampleRate;
        callbackFrames += stream_.bufferSize;

        const unsigned long long callbackBegin = steadyNanoseconds();

        RtAudioStreamStatus status = 0;
        if ( captureAudioClient && inputGaps.before( capturePushed - captureBuffer.level() / stream_.nDeviceChannels[INPUT] ) ) status |= RTAUDIO_INPUT_OVERFLOW;
        if ( renderAudioClient && handle->outputClock.underflow() ) status |= RTAUDIO_OUTPUT_UNDERFLOW;

        // Execute user callback method
        {
          CallbackScope scope( *guard_ );
          RunScope scopeOfRun( *guard_, stream_.state, guard_->run ); // a stop waits for this thread
          if ( !scopeOfRun.runs() ) break;
          TimesScope times( *guard_ );
          callbackResult = callback( stream_.userBuffer[OUTPUT],
                                     stream_.userBuffer[INPUT],
                                     stream_.bufferSize,
                                     getStreamTime(),
                                     status,
                                     stream_.callbackInfo.userData );
        }

        const bool slow = steadyNanoseconds() - callbackBegin > stream_.bufferSize * 1000000000ull / stream_.sampleRate;
        slowCallbacks = slow ? std::min( slowCallbacks + 1, 3u ) : 0;

        // tick stream time
        RtApi::tickStreamTime();

        // Handle return value from callback
        // This thread ends by itself, and the state is STREAM_STOPPED then.
        // With 1, the output that the callback has given is played before.
        if ( callbackResult == 2 || ( callbackResult == 1 && !renderAudioClient ) ) {
          stream_.state = STREAM_STOPPING;
          break;
        }
        callbackStopped = callbackResult == 1;
      }
      else if ( callbackPulled && stream_.userBuffer[OUTPUT] ) {
        // Silence follows the last buffer of the callback.
        memset( stream_.userBuffer[OUTPUT], 0,
                stream_.bufferSize * stream_.nUserChannels[OUTPUT] * formatBytes( stream_.userFormat ) );
      }
    }

    // Callback Output
    // ===============
    // 1. Convert callback buffer to stream format
    // 2. Convert callback buffer to stream sample rate and channel count
    // 3. Push callback buffer into outputBuffer

    if ( renderAudioClient && callbackPulled )
    {
      // if the last call to renderBuffer.PushBuffer() was successful
      if ( callbackPushed || convBufferSize == 0 )
      {
        if ( stream_.doConvertBuffer[OUTPUT] )
        {
          // Convert callback buffer to stream format
          convertBuffer( stream_.deviceBuffer,
                         stream_.userBuffer[OUTPUT],
                         stream_.convertInfo[OUTPUT] );

        }
        else {
          // no further conversion, simple copy userBuffer to deviceBuffer
          memcpy( stream_.deviceBuffer,
                  stream_.userBuffer[OUTPUT],
                  stream_.bufferSize * stream_.nUserChannels[OUTPUT] * formatBytes( stream_.userFormat ) );
        }

        // Convert callback buffer to stream sample rate
        renderResampler->Convert( convBuffer,
                                  stream_.deviceBuffer,
                                  stream_.bufferSize,
                                  convBufferSize );
      }

      // After a stall much input can wait. While there is enough output before
      // it begins, the oldest is late, and would stay so.
      const unsigned int samples = convBufferSize * stream_.nDeviceChannels[OUTPUT];
      if ( enoughTime && !outputBegun && renderEnd == 0 && convBufferSize <= renderPushed && samples <= renderBuffer.level() ) {
        renderBuffer.drop( samples );
        renderSilence -= convBufferSize;
        renderPushed -= convBufferSize;
      }

      // After it has begun, no more than usual may wait.
      const bool full = outputBegun && samples > 0 && renderBuffer.level() + samples >= renderRoom;

      // Push callback buffer into outputBuffer
      callbackPushed = !full &&
                       renderBuffer.pushBuffer( convBuffer, samples, stream_.deviceFormat[OUTPUT] );
      if ( callbackPushed ) {
        renderPushed += convBufferSize;
        if ( callbackStopped && renderEnd == 0 ) renderEnd = renderPushed;
      }
    }
    else {
      // if there is no render stream, set callbackPushed flag
      callbackPushed = true;
    }

    // Stream Render
    // =============
    // 1. Get render buffer from stream
    // 2. Pull next buffer from outputBuffer
    // 3. If 2. was successful: Fill render buffer with next buffer
    //                          Release render buffer

    if ( renderAudioClient ) {
      // if the callback output buffer was not pushed to renderBuffer, wait for next render event
      if ( callbackPulled && !callbackPushed ) {
        WaitForSingleObject( renderEvent, 2000 ); // bounded, as above
      }

      // Get render buffer from stream
      hr = renderAudioClient->GetBufferSize( &bufferFrameCount );
      if ( FAILED( hr ) ) {
        errorText = "RtApiWasapi::wasapiThread: Unable to retrieve render buffer size.";
        goto Exit;
      }

      hr = handle->outputClock.check( numFramesPadding );
      if ( FAILED( hr ) ) {
        errorText = "RtApiWasapi::wasapiThread: Unable to retrieve render buffer padding.";
        goto Exit;
      }

      bufferFrameCount -= numFramesPadding;

      if ( renderEnd && renderReleased >= renderEnd + numFramesPadding ) {
        stream_.state = STREAM_STOPPING; // the last buffer has been played
        break;
      }

      // The output of a duplex stream has run empty, so begin as after a start.
      if ( outputBegun && captureAudioClient && renderEnd == 0 && handle->outputClock.ranEmpty() ) outputBegun = inputCame = false;

      // A duplex stream can leave out what waits in renderBuffer when it begins
      // again, so all of that must be silence then. An output alone keeps it.
      const bool restIsSafe = !captureAudioClient || !handle->outputClock.silenceHelps() ||
                              ( callbackPushed && renderBuffer.silent( stream_.deviceFormat[OUTPUT] ) );

      if ( handle->outputClock.lost( captureAudioClient && !outputBegun, restIsSafe ) ) {
        // The sound has a gap already, or only silence is played, and there
        // would be no time stamps later.
        hr = handle->outputClock.restart( renderEvent, !captureAudioClient );
        if ( FAILED( hr ) ) {
          errorText = "RtApiWasapi::wasapiThread: Unable to restart render stream.";
          goto Exit;
        }
        bufferFrameCount += numFramesPadding; // only silence was left
        numFramesPadding = 0;
        if ( captureAudioClient && renderEnd == 0 ) outputBegun = inputCame = false; // that silence was the reserve
      }

      if ( captureAudioClient ) {
        // Begin when all input is used, just after some has come, or when the
        // output is enough at any time. Then use the input that waits as well,
        // as long as the callback is clearly faster than it comes.
        const unsigned int ahead = numFramesPadding + renderBuffer.level() / stream_.nDeviceChannels[OUTPUT];
        const unsigned int given = ( unsigned int ) ceilf( stream_.bufferSize * renderSrRatio ), period = handle->outputClock.period();
        // While each callback takes longer than two periods and than its own
        // buffer, gaps cannot be avoided. Then more silence does not help.
        const bool overload = slowCallbacks == 3 && period > 0 && given >= 2 * period;
        const bool enough = ahead >= ( overload ? std::min( renderNeed, renderUsual ) : renderNeed + given );
        bool forced = false;
        if ( !enough || outputBegun ) enoughTime = 0;
        else if ( enoughTime == 0 ) {
          enoughTime = steadyNanoseconds();
          enoughFrames = callbackFrames;
        }
        if ( enoughTime ) {
          const double periods = ( steadyNanoseconds() - enoughTime ) * 1e-9 * handle->deviceRate[OUTPUT] / period;
          const double used = ( double ) ( callbackFrames - enoughFrames ) * handle->deviceRate[OUTPUT] / stream_.sampleRate / period;
          forced = overload || periods > 5 || ( periods > 1 && used < 1.25 * periods );
        }
        if ( !outputBegun && renderPushed > 0 && ( enough || ( !callbackPulled && inputCame ) ) && handle->outputClock.settled() ) {
          UINT32 packet = 0;
          hr = captureClient->GetNextPacketSize( &packet );
          if ( FAILED( hr ) ) {
            errorText = "RtApiWasapi::wasapiThread: Unable to retrieve capture packet size.";
            goto Exit;
          }
          // If the first callback was slow, the next input is nearer than usual,
          // and the output would stay later than it must. So take the next one.
          if ( !enough && packet == 0 && firstTry && steadyNanoseconds() - waitEnd > 2000000 ) firstTry = inputCame = false;
          else if ( ( packet == 0 && !callbackPulled ) || forced ) {
            // At other times more of the input can wait for a full buffer of the
            // callback than now, and that much less output is there.
            const unsigned int rest = capturedFrames + ( unsigned int ) ( captureBuffer.level() / stream_.nDeviceChannels[INPUT] / captureSrRatio );
            unsigned int step = stream_.bufferSize, other = ( unsigned int ) ( inputPeriod / captureSrRatio + 0.5f );
            while ( other != 0 ) { const unsigned int next = step % other; step = other; other = next; }
            unsigned int most = stream_.bufferSize - step + rest % step;
            // The resampler does not give the same number of frames each time.
            if ( handle->deviceRate[INPUT] != stream_.sampleRate && ( rest % step < 4 || rest % step + 4 > step ) ) most = stream_.bufferSize;
            const unsigned int need = renderNeed + ( most > rest ? ( unsigned int ) ceilf( ( most - rest ) * renderSrRatio ) : 0 );

            const unsigned int channels = stream_.nDeviceChannels[OUTPUT];
            unsigned int waiting = ahead;
            if ( waiting > need && packet == 0 && !forced && renderEnd == 0 ) {
              // The oldest output is late. Nothing plays now, so leave it out.
              const unsigned int old = std::min( waiting - need, renderBuffer.level() / channels );
              renderBuffer.drop( old * channels );
              renderSilence -= old;
              renderPushed -= old;
              waiting -= old;
            }
            if ( need > waiting && !overload && renderBuffer.pushSilenceInFront( ( need - waiting ) * channels ) ) {
              renderSilence += need - waiting;
              renderPushed += need - waiting;
              if ( renderEnd ) renderEnd += need - waiting;
              waiting = need;
            }
            outputBegun = true;
            firstTry = false;
            enoughTime = 0;

            // The input that has just come is heard after all of this.
            UINT32 pending = 0;
            if ( packet ) captureAudioClient->GetCurrentPadding( &pending );
            REFERENCE_TIME latency[2] = { 0, 0 };
            renderAudioClient->GetStreamLatency( &latency[OUTPUT] );
            captureAudioClient->GetStreamLatency( &latency[INPUT] );
            stream_.latency[OUTPUT] = ( unsigned long ) ( waiting / renderSrRatio + rest + pending / captureSrRatio + latency[OUTPUT] * 1e-7 * stream_.sampleRate + 0.5 );
            stream_.latency[INPUT] = ( unsigned long ) ( latency[INPUT] * 1e-7 * stream_.sampleRate + 0.5 );
          }
        }

        // Give what is there. The rest of the room is for the next input.
        bufferFrameCount = outputBegun ? std::min( bufferFrameCount, renderBuffer.level() / stream_.nDeviceChannels[OUTPUT] ) : 0;
      }

      if ( bufferFrameCount != 0 ) {
        hr = renderClient->GetBuffer( bufferFrameCount, &streamBuffer );
        if ( FAILED( hr ) ) {
          errorText = "RtApiWasapi::wasapiThread: Unable to retrieve render buffer.";
          goto Exit;
        }

        // Pull next buffer from outputBuffer
        // Fill render buffer with next buffer
        if ( renderBuffer.pullBuffer( ( char* ) streamBuffer,
                                      bufferFrameCount * stream_.nDeviceChannels[OUTPUT],
                                      stream_.deviceFormat[OUTPUT] ) )
        {
          const bool silence = handle->outputClock.silenceHelps() &&
                               onlySilence( ( const char* ) streamBuffer, bufferFrameCount * stream_.nDeviceChannels[OUTPUT], stream_.deviceFormat[OUTPUT] );

          // Release render buffer
          hr = renderClient->ReleaseBuffer( bufferFrameCount, 0 );
          if ( FAILED( hr ) ) {
            errorText = "RtApiWasapi::wasapiThread: Unable to release render buffer.";
            goto Exit;
          }
          renderReleased += bufferFrameCount;
          handle->outputClock.release( bufferFrameCount, silence );
        }
        else
        {
          // Inform WASAPI that render was unsuccessful
          hr = renderClient->ReleaseBuffer( 0, 0 );
          if ( FAILED( hr ) ) {
            errorText = "RtApiWasapi::wasapiThread: Unable to release render buffer.";
            goto Exit;
          }
        }
      }
      else
      {
        // Inform WASAPI that render was unsuccessful
        hr = renderClient->ReleaseBuffer( 0, 0 );
        if ( FAILED( hr ) ) {
          errorText = "RtApiWasapi::wasapiThread: Unable to release render buffer.";
          goto Exit;
        }
      }
    }

    // Stream Capture
    // ==============
    // 1. Get capture buffer from stream
    // 2. Push capture buffer into inputBuffer
    // 3. If 2. was successful: Release capture buffer

    if ( captureAudioClient ) {
      // if the callback input buffer was not pulled from captureBuffer, wait for next capture event
      if ( !callbackPulled ) {
        // Bounded, as in Microsoft's event-driven WASAPI samples: a device that
        // stops signaling (one removed mid-stream) must not hold this thread, and
        // stopStream() waiting for it, for good. After a timeout the loop goes on
        // and finds the stream stopping or the device gone.
        // One event can stand for several packets, so first take those that are there.
        UINT32 packet = 0;
        hr = captureClient->GetNextPacketSize( &packet );
        if ( FAILED( hr ) ) {
          errorText = "RtApiWasapi::wasapiThread: Unable to retrieve capture packet size.";
          goto Exit;
        }
        if ( packet == 0 ) {
          // The output that does not yet fit into the buffer of WASAPI follows
          // when there is room, also if the input is late.
          HANDLE events[] = { captureEvent, renderEvent };
          if ( loopbackEnabled )
            WaitForSingleObject( renderEvent, 2000 );
          else
            WaitForMultipleObjects( renderAudioClient && renderBuffer.level() > 0 ? 2 : 1, events, FALSE, 2000 );
          waitEnd = steadyNanoseconds();
          inputCame = false;
        }
      }

      // Get capture buffer from stream
      UINT64 captureTime = 0, capturePosition = 0;
      hr = captureClient->GetBuffer( &streamBuffer,
                                     &bufferFrameCount,
                                     &captureFlags, &capturePosition, &captureTime );
      if ( FAILED( hr ) ) {
        errorText = "RtApiWasapi::wasapiThread: Unable to retrieve capture buffer.";
        goto Exit;
      }

      if ( bufferFrameCount != 0 ) {
        // Push capture buffer into inputBuffer
        if ( captureBuffer.pushBuffer( ( char* ) streamBuffer,
                                       bufferFrameCount * stream_.nDeviceChannels[INPUT],
                                       stream_.deviceFormat[INPUT] ) )
        {
          if ( captureFlags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY ) {
            handle->beforeGap = handle->anchor;
            handle->gap = ( double ) capturePushed;
          }
          inputGaps.packet( captureFlags, capturePosition, bufferFrameCount, capturePushed, inputPeriod );
          handle->anchor.frame = ( double ) capturePushed;
          handle->anchor.time = captureFlags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR ? 0 : captureTime * 100;
          capturePushed += bufferFrameCount;
          inputCame = waitEnd != 0;

          // Release capture buffer
          hr = captureClient->ReleaseBuffer( bufferFrameCount );
          if ( FAILED( hr ) ) {
            errorText = "RtApiWasapi::wasapiThread: Unable to release capture buffer.";
            goto Exit;
          }
        }
        else
        {
          // Inform WASAPI that capture was unsuccessful
          hr = captureClient->ReleaseBuffer( 0 );
          if ( FAILED( hr ) ) {
            errorText = "RtApiWasapi::wasapiThread: Unable to release capture buffer.";
            goto Exit;
          }
        }
      }
      else
      {
        // Inform WASAPI that capture was unsuccessful
        hr = captureClient->ReleaseBuffer( 0 );
        if ( FAILED( hr ) ) {
          errorText = "RtApiWasapi::wasapiThread: Unable to release capture buffer.";
          goto Exit;
        }
      }
    }

    // if the callback buffer was pushed renderBuffer reset callbackPulled flag
    if ( callbackPushed ) {
      // unsetting the callbackPulled flag lets the stream know that
      // the audio device is ready for another callback output buffer.
      callbackPulled = false;
    }

  }

Exit:
  // clean up
  CoTaskMemFree( captureFormat );
  CoTaskMemFree( renderFormat );

  free ( convBuffer );
  delete renderResampler;
  delete captureResampler;

  CoUninitialize();

  const bool lost = !errorText.empty() && errorType == RTAUDIO_DRIVER_ERROR && wasapiDeviceIsLost( hr );
  if ( !errorText.empty() && !lost )
  {
    errorText_ = errorText;
    error( errorType );
  }

  // closeStream() waits for the end of this thread, so the object stays
  // valid until here.
  const std::shared_ptr<StreamGuard> guard = guard_;
  const unsigned long stream = guard->stream;

  // update stream state
  stream_.state = STREAM_STOPPED;
  if ( lost ) reportLostDevice( guard, stream );
}

//******************** End of __WINDOWS_WASAPI__ *********************//
#endif


#if defined(__WINDOWS_DS__) // Windows DirectSound API

// Modified by Robin Davies, October 2005
// - Improvements to DirectX pointer chasing. 
// - Bug fix for non-power-of-two Asio granularity used by Edirol PCR-A30.
// - Auto-call CoInitialize for DSOUND and ASIO platforms.
// Various revisions for RtAudio 4.0 by Gary Scavone, April 2007
// Changed device query structure for RtAudio 4.0.7, January 2010

#include <windows.h>
#include <process.h>
#include <mmsystem.h>
#include <mmreg.h>
#include <dsound.h>
#include <assert.h>
#include <algorithm>

#if defined(__MINGW32__)
  // missing from latest mingw winapi
#define WAVE_FORMAT_96M08 0x00010000 /* 96 kHz, Mono, 8-bit */
#define WAVE_FORMAT_96S08 0x00020000 /* 96 kHz, Stereo, 8-bit */
#define WAVE_FORMAT_96M16 0x00040000 /* 96 kHz, Mono, 16-bit */
#define WAVE_FORMAT_96S16 0x00080000 /* 96 kHz, Stereo, 16-bit */
#endif

#define MINIMUM_DEVICE_BUFFER_SIZE 32768

#ifdef _MSC_VER // if Microsoft Visual C++
#pragma comment( lib, "winmm.lib" ) // then, auto-link winmm.lib. Otherwise, it has to be added manually.
#endif

static inline DWORD dsPointerBetween( DWORD pointer, DWORD laterPointer, DWORD earlierPointer, DWORD bufferSize )
{
  if ( pointer > bufferSize ) pointer -= bufferSize;
  if ( laterPointer < earlierPointer ) laterPointer += bufferSize;
  if ( pointer < earlierPointer ) pointer += bufferSize;
  return pointer >= earlierPointer && pointer < laterPointer;
}

// A structure to hold various information related to the DirectSound
// API implementation.
struct DsHandle {
  std::atomic<unsigned int> drainCounter; // Tracks callback counts when draining. Who raises it from 0 does the stop.
  std::atomic<bool> internalDrain;        // Indicates if stop is initiated from callback or not.
  void *id[2];
  void *buffer[2];
  bool xrun[2];
  UINT bufferPointer[2];  
  DWORD dsBufferSize[2];
  DWORD dsPointerLeadTime[2]; // the number of bytes ahead of the safe pointer to lead by.
  HANDLE condition;

  DsHandle()
    :drainCounter(0), internalDrain(false) { id[0] = 0; id[1] = 0; buffer[0] = 0; buffer[1] = 0; xrun[0] = false; xrun[1] = false; bufferPointer[0] = 0; bufferPointer[1] = 0; }
};

// Declarations for utility functions, callbacks, and structures
// specific to the DirectSound implementation.
static BOOL CALLBACK deviceQueryCallback( LPGUID lpguid,
                                          LPCTSTR description,
                                          LPCTSTR module,
                                          LPVOID lpContext );

static const char* getErrorString( int code );

static unsigned __stdcall callbackHandler( void *ptr );

struct DsDevice {
  LPGUID id;
  bool isInput;
  std::string name;
  std::string epID; // endpoint ID

  DsDevice()
    : isInput(false) {}
};

struct DsProbeData {
  bool isInput;
  std::vector<struct DsDevice>* dsDevices;
};

RtApiDs :: RtApiDs()
{
  // Dsound will run both-threaded. If CoInitialize fails, then just
  // accept whatever the mainline chose for a threading model.
  coInitialized_ = false;
  HRESULT hr = CoInitialize( NULL );
  if ( !FAILED( hr ) ) coInitialized_ = true;
}

RtApiDs :: ~RtApiDs()
{
  if ( stream_.state != STREAM_CLOSED ) closeStream();
  if ( coInitialized_ ) CoUninitialize(); // balanced call.
}

void RtApiDs :: probeDevices( void )
{
  // See list of required functionality in RtApi::probeDevices().

  // Query DirectSound devices.
  struct DsProbeData probeInfo;
  probeInfo.isInput = false;
  std::vector< struct DsDevice > devices;
  probeInfo.dsDevices = &devices;
  HRESULT result = DirectSoundEnumerate( (LPDSENUMCALLBACK) deviceQueryCallback, &probeInfo );
  if ( FAILED( result ) ) {
    errorStream_ << "RtApiDs::probeDevices: error (" << getErrorString( result ) << ") enumerating output devices!";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
  }

  // Query DirectSoundCapture devices.
  probeInfo.isInput = true;
  result = DirectSoundCaptureEnumerate( (LPDSENUMCALLBACK) deviceQueryCallback, &probeInfo );
  if ( FAILED( result ) ) {
    errorStream_ << "RtApiDs::probeDevices: error (" << getErrorString( result ) << ") enumerating input devices!";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
  }

  // Now fill or update our deviceList_ vector.
  unsigned int m, n;
  for ( n=0; n<devices.size(); n++ ) {
    for ( m=0; m<dsDevices_.size(); m++ ) {
      if ( ( dsDevices_[m].epID == devices[n].epID ) && ( devices[n].isInput == dsDevices_[m].isInput ) ) {
        dsDevices_[m].id = devices[n].id; // Update the ID, since it seems to change when devices are added/removed
        break; // We already have this device.
      }
    }
    if ( m == dsDevices_.size() ) { // new device
      RtAudio::DeviceInfo info;
      if ( probeDeviceInfo( info, devices[n] ) == false ) continue; // ignore if probe fails
      info.ID = currentDeviceId_++;  // arbitrary internal device ID
      deviceList_.push_back( info );
      dsDevices_.push_back( devices[n] );
    }
  }

  // Remove any devices left in the list that are no longer available.
  for ( std::vector< struct DsDevice >::iterator it=dsDevices_.begin(); it!=dsDevices_.end(); ) {
    for ( n=0; n<devices.size(); n++ ) {
      if ( (*it).epID == devices[n].epID ) {
        ++it;
        break;
      }
    }
    if ( n == devices.size() ) { // not found so remove it from our list
      it = dsDevices_.erase( it );
      deviceList_.erase( deviceList_.begin() + distance(dsDevices_.begin(), it ) );
    }
  }

  // Determine the default devices
  for ( n=0; n<dsDevices_.size(); n++ ) {
    if ( dsDevices_[n].id == NULL ) { // default device
      if ( dsDevices_[n].isInput )
        deviceList_[n].isDefaultInput = true;
      else
        deviceList_[n].isDefaultOutput = true;
    }
    else if ( dsDevices_[n].isInput )
      deviceList_[n].isDefaultInput = false;
    else
      deviceList_[n].isDefaultOutput = false;
  }
}

bool RtApiDs :: probeDeviceInfo( RtAudio::DeviceInfo &info, DsDevice &dsDevice )
{
  // Devices will either be input or output devices but not both.
  HRESULT result;
  if ( dsDevice.isInput ) goto probeInput;

  LPDIRECTSOUND output;
  DSCAPS outCaps;
  result = DirectSoundCreate( dsDevice.id, &output, NULL );
  if ( FAILED( result ) ) {
    errorStream_ << "RtApiDs::probeDeviceInfo: error (" << getErrorString( result ) << ") opening output device (" << dsDevice.name << ")!";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    goto probeInput;
  }

  outCaps.dwSize = sizeof( outCaps );
  result = output->GetCaps( &outCaps );
  if ( FAILED( result ) ) {
    output->Release();
    errorStream_ << "RtApiDs::probeDeviceInfo: error (" << getErrorString( result ) << ") getting capabilities!";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    goto probeInput;
  }

  // Get output channel information.
  info.outputChannels = ( outCaps.dwFlags & DSCAPS_PRIMARYSTEREO ) ? 2 : 1;

  // Get sample rate information.
  info.sampleRates.clear();
  for ( unsigned int k=0; k<MAX_SAMPLE_RATES; k++ ) {
    if ( SAMPLE_RATES[k] >= (unsigned int) outCaps.dwMinSecondarySampleRate &&
         SAMPLE_RATES[k] <= (unsigned int) outCaps.dwMaxSecondarySampleRate ) {
      info.sampleRates.push_back( SAMPLE_RATES[k] );

      if ( !info.preferredSampleRate || ( SAMPLE_RATES[k] <= 48000 && SAMPLE_RATES[k] > info.preferredSampleRate ) )
        info.preferredSampleRate = SAMPLE_RATES[k];
    }
  }

  // Get format information.
  if ( outCaps.dwFlags & DSCAPS_PRIMARY16BIT ) info.nativeFormats |= RTAUDIO_SINT16;
  if ( outCaps.dwFlags & DSCAPS_PRIMARY8BIT ) info.nativeFormats |= RTAUDIO_SINT8;

  output->Release();

  info.name = dsDevice.name;
  return true;

 probeInput:

  LPDIRECTSOUNDCAPTURE input;
  result = DirectSoundCaptureCreate( dsDevice.id, &input, NULL );
  if ( FAILED( result ) ) {
    errorStream_ << "RtApiDs::probeDeviceInfo: error (" << getErrorString( result ) << ") opening input device (" << dsDevice.name << ")!";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  DSCCAPS inCaps;
  inCaps.dwSize = sizeof( inCaps );
  result = input->GetCaps( &inCaps );
  if ( FAILED( result ) ) {
    input->Release();
    errorStream_ << "RtApiDs::probeDeviceInfo: error (" << getErrorString( result ) << ") getting object capabilities (" << dsDevice.name << ")!";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  // Get input channel information.
  info.inputChannels = inCaps.dwChannels;

  // Get sample rate and format information.
  std::vector<unsigned int> rates;
  if ( inCaps.dwChannels >= 2 ) {
    if ( inCaps.dwFormats & WAVE_FORMAT_1S16 ) info.nativeFormats |= RTAUDIO_SINT16;
    if ( inCaps.dwFormats & WAVE_FORMAT_2S16 ) info.nativeFormats |= RTAUDIO_SINT16;
    if ( inCaps.dwFormats & WAVE_FORMAT_4S16 ) info.nativeFormats |= RTAUDIO_SINT16;
    if ( inCaps.dwFormats & WAVE_FORMAT_96S16 ) info.nativeFormats |= RTAUDIO_SINT16;
    if ( inCaps.dwFormats & WAVE_FORMAT_1S08 ) info.nativeFormats |= RTAUDIO_SINT8;
    if ( inCaps.dwFormats & WAVE_FORMAT_2S08 ) info.nativeFormats |= RTAUDIO_SINT8;
    if ( inCaps.dwFormats & WAVE_FORMAT_4S08 ) info.nativeFormats |= RTAUDIO_SINT8;
    if ( inCaps.dwFormats & WAVE_FORMAT_96S08 ) info.nativeFormats |= RTAUDIO_SINT8;

    if ( info.nativeFormats & RTAUDIO_SINT16 ) {
      if ( inCaps.dwFormats & WAVE_FORMAT_1S16 ) rates.push_back( 11025 );
      if ( inCaps.dwFormats & WAVE_FORMAT_2S16 ) rates.push_back( 22050 );
      if ( inCaps.dwFormats & WAVE_FORMAT_4S16 ) rates.push_back( 44100 );
      if ( inCaps.dwFormats & WAVE_FORMAT_96S16 ) rates.push_back( 96000 );
    }
    else if ( info.nativeFormats & RTAUDIO_SINT8 ) {
      if ( inCaps.dwFormats & WAVE_FORMAT_1S08 ) rates.push_back( 11025 );
      if ( inCaps.dwFormats & WAVE_FORMAT_2S08 ) rates.push_back( 22050 );
      if ( inCaps.dwFormats & WAVE_FORMAT_4S08 ) rates.push_back( 44100 );
      if ( inCaps.dwFormats & WAVE_FORMAT_96S08 ) rates.push_back( 96000 );
    }
  }
  else if ( inCaps.dwChannels == 1 ) {
    if ( inCaps.dwFormats & WAVE_FORMAT_1M16 ) info.nativeFormats |= RTAUDIO_SINT16;
    if ( inCaps.dwFormats & WAVE_FORMAT_2M16 ) info.nativeFormats |= RTAUDIO_SINT16;
    if ( inCaps.dwFormats & WAVE_FORMAT_4M16 ) info.nativeFormats |= RTAUDIO_SINT16;
    if ( inCaps.dwFormats & WAVE_FORMAT_96M16 ) info.nativeFormats |= RTAUDIO_SINT16;
    if ( inCaps.dwFormats & WAVE_FORMAT_1M08 ) info.nativeFormats |= RTAUDIO_SINT8;
    if ( inCaps.dwFormats & WAVE_FORMAT_2M08 ) info.nativeFormats |= RTAUDIO_SINT8;
    if ( inCaps.dwFormats & WAVE_FORMAT_4M08 ) info.nativeFormats |= RTAUDIO_SINT8;
    if ( inCaps.dwFormats & WAVE_FORMAT_96M08 ) info.nativeFormats |= RTAUDIO_SINT8;

    if ( info.nativeFormats & RTAUDIO_SINT16 ) {
      if ( inCaps.dwFormats & WAVE_FORMAT_1M16 ) rates.push_back( 11025 );
      if ( inCaps.dwFormats & WAVE_FORMAT_2M16 ) rates.push_back( 22050 );
      if ( inCaps.dwFormats & WAVE_FORMAT_4M16 ) rates.push_back( 44100 );
      if ( inCaps.dwFormats & WAVE_FORMAT_96M16 ) rates.push_back( 96000 );
    }
    else if ( info.nativeFormats & RTAUDIO_SINT8 ) {
      if ( inCaps.dwFormats & WAVE_FORMAT_1M08 ) rates.push_back( 11025 );
      if ( inCaps.dwFormats & WAVE_FORMAT_2M08 ) rates.push_back( 22050 );
      if ( inCaps.dwFormats & WAVE_FORMAT_4M08 ) rates.push_back( 44100 );
      if ( inCaps.dwFormats & WAVE_FORMAT_96M08 ) rates.push_back( 96000 );
    }
  }
  else info.inputChannels = 0; // technically, this would be an error

  input->Release();

  if ( info.inputChannels == 0 ) return false;

  // Copy the supported rates to the info structure but avoid duplication.
  bool found;
  for ( unsigned int i=0; i<rates.size(); i++ ) {
    found = false;
    for ( unsigned int j=0; j<info.sampleRates.size(); j++ ) {
      if ( rates[i] == info.sampleRates[j] ) {
        found = true;
        break;
      }
    }
    if ( found == false ) info.sampleRates.push_back( rates[i] );
  }
  std::sort( info.sampleRates.begin(), info.sampleRates.end() );
  for ( unsigned int i=0; i<info.sampleRates.size(); i++ ) {
    if ( !info.preferredSampleRate || ( info.sampleRates[i] <= 48000 && info.sampleRates[i] > info.preferredSampleRate ) )
      info.preferredSampleRate = info.sampleRates[i];
  }

  // Copy name and return.
  info.name = dsDevice.name;
  return true;
}

bool RtApiDs :: probeDeviceOpen( unsigned int deviceId, StreamMode mode, unsigned int channels,
                                 unsigned int firstChannel, unsigned int sampleRate,
                                 RtAudioFormat format, unsigned int *bufferSize,
                                 RtAudio::StreamOptions *options )
{
  if ( channels + firstChannel > 2 ) {
    errorText_ = "RtApiDs::probeDeviceOpen: DirectSound does not support more than 2 channels per device.";
    return FAILURE;
  }

  size_t nDevices = dsDevices_.size();
  if ( nDevices == 0 ) {
    // This should not happen because a check is made before this function is called.
    errorText_ = "RtApiDs::probeDeviceOpen: no devices found!";
    return FAILURE;
  }

  int deviceIdx = -1;
  for ( unsigned int m=0; m<deviceList_.size(); m++ ) {
    if ( deviceList_[m].ID == deviceId ) {
      deviceIdx = m;
      break;
    }
  }

  if ( deviceIdx < 0 ) {
    errorText_ = "RtApiDs::probeDeviceOpen: device ID is invalid!";
    return FAILURE;
  }

  if ( mode == OUTPUT ) {
    if ( dsDevices_[ deviceIdx ].isInput ) {
      errorStream_ << "RtApiDs::probeDeviceOpen: device (" << deviceIdx << ") does not support output!";
      errorText_ = errorStream_.str();
      return FAILURE;
    }
  }
  else { // mode == INPUT
    if ( dsDevices_[ deviceIdx ].isInput == false ) {
      errorStream_ << "RtApiDs::probeDeviceOpen: device (" << deviceIdx << ") does not support input!";
      errorText_ = errorStream_.str();
      return FAILURE;
    }
  }

  // According to a note in PortAudio, using GetDesktopWindow()
  // instead of GetForegroundWindow() is supposed to avoid problems
  // that occur when the application's window is not the foreground
  // window.  Also, if the application window closes before the
  // DirectSound buffer, DirectSound can crash.  In the past, I had
  // problems when using GetDesktopWindow() but it seems fine now
  // (January 2010).  I'll leave it commented here.
  // HWND hWnd = GetForegroundWindow();
  HWND hWnd = GetDesktopWindow();

  // Check the numberOfBuffers parameter and limit the lowest value to
  // two.  This is a judgement call and a value of two is probably too
  // low for capture, but it should work for playback.
  int nBuffers = 0;
  if ( options ) nBuffers = options->numberOfBuffers;
  if ( options && options->flags & RTAUDIO_MINIMIZE_LATENCY ) nBuffers = 2;
  if ( nBuffers < 2 ) nBuffers = 3;

  // Check the lower range of the user-specified buffer size and set
  // (arbitrarily) to a lower bound of 32.
  if ( *bufferSize < 32 ) *bufferSize = 32;

  // Create the wave format structure.  The data format setting will
  // be determined later.
  WAVEFORMATEX waveFormat;
  ZeroMemory( &waveFormat, sizeof(WAVEFORMATEX) );
  waveFormat.wFormatTag = WAVE_FORMAT_PCM;
  waveFormat.nChannels = channels + firstChannel;
  waveFormat.nSamplesPerSec = (unsigned long) sampleRate;

  // Determine the device buffer size. By default, we'll use the value
  // defined above (32K), but we will grow it to make allowances for
  // very large software buffer sizes.
  DWORD dsBufferSize = MINIMUM_DEVICE_BUFFER_SIZE;
  DWORD dsPointerLeadTime = 0;

  void *ohandle = 0, *bhandle = 0;
  HRESULT result;
  if ( mode == OUTPUT ) {

    LPDIRECTSOUND output;
    result = DirectSoundCreate( dsDevices_[ deviceIdx ].id, &output, NULL );
    if ( FAILED( result ) ) {
      errorStream_ << "RtApiDs::probeDeviceOpen: error (" << getErrorString( result ) << ") opening output device (" << dsDevices_[ deviceIdx ].name << ")!";
      errorText_ = errorStream_.str();
      return FAILURE;
    }

    DSCAPS outCaps;
    outCaps.dwSize = sizeof( outCaps );
    result = output->GetCaps( &outCaps );
    if ( FAILED( result ) ) {
      output->Release();
      errorStream_ << "RtApiDs::probeDeviceOpen: error (" << getErrorString( result ) << ") getting capabilities (" << dsDevices_[ deviceIdx ].name << ")!";
      errorText_ = errorStream_.str();
      return FAILURE;
    }

    // Check channel information.
    if ( channels + firstChannel == 2 && !( outCaps.dwFlags & DSCAPS_PRIMARYSTEREO ) ) {
      errorStream_ << "RtApiDs::probeDeviceInfo: the output device (" << dsDevices_[ deviceIdx ].name << ") does not support stereo playback.";
      errorText_ = errorStream_.str();
      return FAILURE;
    }

    // Check format information.  Use 16-bit format unless not
    // supported or user requests 8-bit.
    if ( outCaps.dwFlags & DSCAPS_PRIMARY16BIT &&
         !( format == RTAUDIO_SINT8 && outCaps.dwFlags & DSCAPS_PRIMARY8BIT ) ) {
      waveFormat.wBitsPerSample = 16;
      stream_.deviceFormat[mode] = RTAUDIO_SINT16;
    }
    else {
      waveFormat.wBitsPerSample = 8;
      stream_.deviceFormat[mode] = RTAUDIO_SINT8;
    }
    stream_.userFormat = format;

    // Update wave format structure and buffer information.
    waveFormat.nBlockAlign = waveFormat.nChannels * waveFormat.wBitsPerSample / 8;
    waveFormat.nAvgBytesPerSec = waveFormat.nSamplesPerSec * waveFormat.nBlockAlign;
    dsPointerLeadTime = nBuffers * (*bufferSize) * (waveFormat.wBitsPerSample / 8) * channels;

    // If the user wants an even bigger buffer, increase the device buffer size accordingly.
    while ( dsPointerLeadTime * 2U > dsBufferSize )
      dsBufferSize *= 2;

    // Set cooperative level to DSSCL_EXCLUSIVE ... sound stops when window focus changes.
    // result = output->SetCooperativeLevel( hWnd, DSSCL_EXCLUSIVE );
    // Set cooperative level to DSSCL_PRIORITY ... sound remains when window focus changes.
    result = output->SetCooperativeLevel( hWnd, DSSCL_PRIORITY );
    if ( FAILED( result ) ) {
      output->Release();
      errorStream_ << "RtApiDs::probeDeviceOpen: error (" << getErrorString( result ) << ") setting cooperative level (" << dsDevices_[ deviceIdx ].name << ")!";
      errorText_ = errorStream_.str();
      return FAILURE;
    }

    // Even though we will write to the secondary buffer, we need to
    // access the primary buffer to set the correct output format
    // (since the default is 8-bit, 22 kHz!).  Setup the DS primary
    // buffer description.
    DSBUFFERDESC bufferDescription;
    ZeroMemory( &bufferDescription, sizeof( DSBUFFERDESC ) );
    bufferDescription.dwSize = sizeof( DSBUFFERDESC );
    bufferDescription.dwFlags = DSBCAPS_PRIMARYBUFFER;

    // Obtain the primary buffer
    LPDIRECTSOUNDBUFFER buffer;
    result = output->CreateSoundBuffer( &bufferDescription, &buffer, NULL );
    if ( FAILED( result ) ) {
      output->Release();
      errorStream_ << "RtApiDs::probeDeviceOpen: error (" << getErrorString( result ) << ") accessing primary buffer (" << dsDevices_[ deviceIdx ].name << ")!";
      errorText_ = errorStream_.str();
      return FAILURE;
    }

    // Set the primary DS buffer sound format.
    result = buffer->SetFormat( &waveFormat );
    if ( FAILED( result ) ) {
      output->Release();
      errorStream_ << "RtApiDs::probeDeviceOpen: error (" << getErrorString( result ) << ") setting primary buffer format (" << dsDevices_[ deviceIdx ].name << ")!";
      errorText_ = errorStream_.str();
      return FAILURE;
    }

    // Setup the secondary DS buffer description.
    ZeroMemory( &bufferDescription, sizeof( DSBUFFERDESC ) );
    bufferDescription.dwSize = sizeof( DSBUFFERDESC );
    bufferDescription.dwFlags = ( DSBCAPS_STICKYFOCUS |
                                  DSBCAPS_GLOBALFOCUS |
                                  DSBCAPS_GETCURRENTPOSITION2 |
                                  DSBCAPS_LOCHARDWARE );  // Force hardware mixing
    bufferDescription.dwBufferBytes = dsBufferSize;
    bufferDescription.lpwfxFormat = &waveFormat;

    // Try to create the secondary DS buffer.  If that doesn't work,
    // try to use software mixing.  Otherwise, there's a problem.
    result = output->CreateSoundBuffer( &bufferDescription, &buffer, NULL );
    if ( FAILED( result ) ) {
      bufferDescription.dwFlags = ( DSBCAPS_STICKYFOCUS |
                                    DSBCAPS_GLOBALFOCUS |
                                    DSBCAPS_GETCURRENTPOSITION2 |
                                    DSBCAPS_LOCSOFTWARE );  // Force software mixing
      result = output->CreateSoundBuffer( &bufferDescription, &buffer, NULL );
      if ( FAILED( result ) ) {
        output->Release();
        errorStream_ << "RtApiDs::probeDeviceOpen: error (" << getErrorString( result ) << ") creating secondary buffer (" << dsDevices_[ deviceIdx ].name << ")!";
        errorText_ = errorStream_.str();
        return FAILURE;
      }
    }

    // Get the buffer size ... might be different from what we specified.
    DSBCAPS dsbcaps;
    dsbcaps.dwSize = sizeof( DSBCAPS );
    result = buffer->GetCaps( &dsbcaps );
    if ( FAILED( result ) ) {
      output->Release();
      buffer->Release();
      errorStream_ << "RtApiDs::probeDeviceOpen: error (" << getErrorString( result ) << ") getting buffer settings (" << dsDevices_[ deviceIdx ].name << ")!";
      errorText_ = errorStream_.str();
      return FAILURE;
    }

    dsBufferSize = dsbcaps.dwBufferBytes;

    // Lock the DS buffer
    LPVOID audioPtr;
    DWORD dataLen;
    result = buffer->Lock( 0, dsBufferSize, &audioPtr, &dataLen, NULL, NULL, 0 );
    if ( FAILED( result ) ) {
      output->Release();
      buffer->Release();
      errorStream_ << "RtApiDs::probeDeviceOpen: error (" << getErrorString( result ) << ") locking buffer (" << dsDevices_[ deviceIdx ].name << ")!";
      errorText_ = errorStream_.str();
      return FAILURE;
    }

    // Zero the DS buffer
    ZeroMemory( audioPtr, dataLen );

    // Unlock the DS buffer
    result = buffer->Unlock( audioPtr, dataLen, NULL, 0 );
    if ( FAILED( result ) ) {
      output->Release();
      buffer->Release();
      errorStream_ << "RtApiDs::probeDeviceOpen: error (" << getErrorString( result ) << ") unlocking buffer (" << dsDevices_[ deviceIdx ].name << ")!";
      errorText_ = errorStream_.str();
      return FAILURE;
    }

    ohandle = (void *) output;
    bhandle = (void *) buffer;
  }

  if ( mode == INPUT ) {

    LPDIRECTSOUNDCAPTURE input;
    result = DirectSoundCaptureCreate( dsDevices_[ deviceIdx ].id, &input, NULL );
    if ( FAILED( result ) ) {
      errorStream_ << "RtApiDs::probeDeviceOpen: error (" << getErrorString( result ) << ") opening input device (" << dsDevices_[ deviceIdx ].name << ")!";
      errorText_ = errorStream_.str();
      return FAILURE;
    }

    DSCCAPS inCaps;
    inCaps.dwSize = sizeof( inCaps );
    result = input->GetCaps( &inCaps );
    if ( FAILED( result ) ) {
      input->Release();
      errorStream_ << "RtApiDs::probeDeviceOpen: error (" << getErrorString( result ) << ") getting input capabilities (" << dsDevices_[ deviceIdx ].name << ")!";
      errorText_ = errorStream_.str();
      return FAILURE;
    }

    // Check channel information.
    if ( inCaps.dwChannels < channels + firstChannel ) {
      errorText_ = "RtApiDs::probeDeviceInfo: the input device does not support requested input channels.";
      return FAILURE;
    }

    // Check format information.  Use 16-bit format unless user
    // requests 8-bit.
    DWORD deviceFormats;
    if ( channels + firstChannel == 2 ) {
      deviceFormats = WAVE_FORMAT_1S08 | WAVE_FORMAT_2S08 | WAVE_FORMAT_4S08 | WAVE_FORMAT_96S08;
      if ( format == RTAUDIO_SINT8 && inCaps.dwFormats & deviceFormats ) {
        waveFormat.wBitsPerSample = 8;
        stream_.deviceFormat[mode] = RTAUDIO_SINT8;
      }
      else { // assume 16-bit is supported
        waveFormat.wBitsPerSample = 16;
        stream_.deviceFormat[mode] = RTAUDIO_SINT16;
      }
    }
    else { // channel == 1
      deviceFormats = WAVE_FORMAT_1M08 | WAVE_FORMAT_2M08 | WAVE_FORMAT_4M08 | WAVE_FORMAT_96M08;
      if ( format == RTAUDIO_SINT8 && inCaps.dwFormats & deviceFormats ) {
        waveFormat.wBitsPerSample = 8;
        stream_.deviceFormat[mode] = RTAUDIO_SINT8;
      }
      else { // assume 16-bit is supported
        waveFormat.wBitsPerSample = 16;
        stream_.deviceFormat[mode] = RTAUDIO_SINT16;
      }
    }
    stream_.userFormat = format;

    // Update wave format structure and buffer information.
    waveFormat.nBlockAlign = waveFormat.nChannels * waveFormat.wBitsPerSample / 8;
    waveFormat.nAvgBytesPerSec = waveFormat.nSamplesPerSec * waveFormat.nBlockAlign;
    dsPointerLeadTime = nBuffers * (*bufferSize) * (waveFormat.wBitsPerSample / 8) * channels;

    // If the user wants an even bigger buffer, increase the device buffer size accordingly.
    while ( dsPointerLeadTime * 2U > dsBufferSize )
      dsBufferSize *= 2;

    // Setup the secondary DS buffer description.
    DSCBUFFERDESC bufferDescription;
    ZeroMemory( &bufferDescription, sizeof( DSCBUFFERDESC ) );
    bufferDescription.dwSize = sizeof( DSCBUFFERDESC );
    bufferDescription.dwFlags = 0;
    bufferDescription.dwReserved = 0;
    bufferDescription.dwBufferBytes = dsBufferSize;
    bufferDescription.lpwfxFormat = &waveFormat;

    // Create the capture buffer.
    LPDIRECTSOUNDCAPTUREBUFFER buffer;
    result = input->CreateCaptureBuffer( &bufferDescription, &buffer, NULL );
    if ( FAILED( result ) ) {
      input->Release();
      errorStream_ << "RtApiDs::probeDeviceOpen: error (" << getErrorString( result ) << ") creating input buffer (" << dsDevices_[ deviceIdx ].name << ")!";
      errorText_ = errorStream_.str();
      return FAILURE;
    }

    // Get the buffer size ... might be different from what we specified.
    DSCBCAPS dscbcaps;
    dscbcaps.dwSize = sizeof( DSCBCAPS );
    result = buffer->GetCaps( &dscbcaps );
    if ( FAILED( result ) ) {
      input->Release();
      buffer->Release();
      errorStream_ << "RtApiDs::probeDeviceOpen: error (" << getErrorString( result ) << ") getting buffer settings (" << dsDevices_[ deviceIdx ].name << ")!";
      errorText_ = errorStream_.str();
      return FAILURE;
    }

    dsBufferSize = dscbcaps.dwBufferBytes;

    // NOTE: We could have a problem here if this is a duplex stream
    // and the play and capture hardware buffer sizes are different
    // (I'm actually not sure if that is a problem or not).
    // Currently, we are not verifying that.

    // Lock the capture buffer
    LPVOID audioPtr;
    DWORD dataLen;
    result = buffer->Lock( 0, dsBufferSize, &audioPtr, &dataLen, NULL, NULL, 0 );
    if ( FAILED( result ) ) {
      input->Release();
      buffer->Release();
      errorStream_ << "RtApiDs::probeDeviceOpen: error (" << getErrorString( result ) << ") locking input buffer (" << dsDevices_[ deviceIdx ].name << ")!";
      errorText_ = errorStream_.str();
      return FAILURE;
    }

    // Zero the buffer
    ZeroMemory( audioPtr, dataLen );

    // Unlock the buffer
    result = buffer->Unlock( audioPtr, dataLen, NULL, 0 );
    if ( FAILED( result ) ) {
      input->Release();
      buffer->Release();
      errorStream_ << "RtApiDs::probeDeviceOpen: error (" << getErrorString( result ) << ") unlocking input buffer (" << dsDevices_[ deviceIdx ].name << ")!";
      errorText_ = errorStream_.str();
      return FAILURE;
    }

    ohandle = (void *) input;
    bhandle = (void *) buffer;
  }

  // Set various stream parameters
  DsHandle *handle = 0;
  stream_.nDeviceChannels[mode] = channels + firstChannel;
  stream_.nUserChannels[mode] = channels;
  stream_.bufferSize = *bufferSize;
  stream_.channelOffset[mode] = firstChannel;
  stream_.deviceInterleaved[mode] = true;
  if ( options && options->flags & RTAUDIO_NONINTERLEAVED ) stream_.userInterleaved = false;
  else stream_.userInterleaved = true;

  // Set flag for buffer conversion
  stream_.doConvertBuffer[mode] = false;
  if (stream_.nUserChannels[mode] != stream_.nDeviceChannels[mode])
    stream_.doConvertBuffer[mode] = true;
  if (stream_.userFormat != stream_.deviceFormat[mode])
    stream_.doConvertBuffer[mode] = true;
  if ( stream_.userInterleaved != stream_.deviceInterleaved[mode] &&
       stream_.nUserChannels[mode] > 1 )
    stream_.doConvertBuffer[mode] = true;

  // Allocate necessary internal buffers
  long bufferBytes = stream_.nUserChannels[mode] * *bufferSize * formatBytes( stream_.userFormat );
  stream_.userBuffer[mode] = (char *) calloc( bufferBytes, 1 );
  if ( stream_.userBuffer[mode] == NULL ) {
    errorText_ = "RtApiDs::probeDeviceOpen: error allocating user buffer memory.";
    goto error;
  }

  if ( stream_.doConvertBuffer[mode] ) {

    bool makeBuffer = true;
    bufferBytes = stream_.nDeviceChannels[mode] * formatBytes( stream_.deviceFormat[mode] );
    if ( mode == INPUT ) {
      if ( stream_.mode == OUTPUT && stream_.deviceBuffer ) {
        unsigned long bytesOut = stream_.nDeviceChannels[0] * formatBytes( stream_.deviceFormat[0] );
        if ( bufferBytes <= (long) bytesOut ) makeBuffer = false;
      }
    }

    if ( makeBuffer ) {
      bufferBytes *= *bufferSize;
      if ( stream_.deviceBuffer ) free( stream_.deviceBuffer );
      stream_.deviceBuffer = (char *) calloc( bufferBytes, 1 );
      if ( stream_.deviceBuffer == NULL ) {
        errorText_ = "RtApiDs::probeDeviceOpen: error allocating device buffer memory.";
        goto error;
      }
    }
  }

  // Allocate our DsHandle structures for the stream.
  if ( stream_.apiHandle == 0 ) {
    try {
      handle = new DsHandle;
    }
    catch ( std::bad_alloc& ) {
      errorText_ = "RtApiDs::probeDeviceOpen: error allocating AsioHandle memory.";
      goto error;
    }

    // Create a manual-reset event.
    handle->condition = CreateEvent( NULL,   // no security
                                     TRUE,   // manual-reset
                                     FALSE,  // non-signaled initially
                                     NULL ); // unnamed
    stream_.apiHandle = (void *) handle;
  }
  else
    handle = (DsHandle *) stream_.apiHandle;
  handle->id[mode] = ohandle;
  handle->buffer[mode] = bhandle;
  handle->dsBufferSize[mode] = dsBufferSize;
  handle->dsPointerLeadTime[mode] = dsPointerLeadTime;

  stream_.deviceId[mode] = deviceIdx;
  stream_.state = STREAM_STOPPED;
  if ( stream_.mode == OUTPUT && mode == INPUT )
    // We had already set up an output stream.
    stream_.mode = DUPLEX;
  else
    stream_.mode = mode;
  stream_.nBuffers = nBuffers;
  stream_.sampleRate = sampleRate;

  // Setup the buffer conversion information structure.
  if ( stream_.doConvertBuffer[mode] ) setConvertInfo( mode, firstChannel );

  // Setup the callback thread.
  if ( stream_.callbackInfo.isRunning == false ) {
    unsigned threadId;
    stream_.callbackInfo.isRunning = true;
    stream_.callbackInfo.object = (void *) this;
    stream_.callbackInfo.thread = _beginthreadex( NULL, 0, &callbackHandler,
                                                  &stream_.callbackInfo, 0, &threadId );
    if ( stream_.callbackInfo.thread == 0 ) {
      errorText_ = "RtApiDs::probeDeviceOpen: error creating callback thread!";
      goto error;
    }

    // Boost DS thread priority
    SetThreadPriority( (HANDLE) stream_.callbackInfo.thread, THREAD_PRIORITY_HIGHEST );
  }
  return SUCCESS;

 error:
  if ( handle ) {
    if ( handle->buffer[0] ) { // the object pointer can be NULL and valid
      LPDIRECTSOUND object = (LPDIRECTSOUND) handle->id[0];
      LPDIRECTSOUNDBUFFER buffer = (LPDIRECTSOUNDBUFFER) handle->buffer[0];
      if ( buffer ) buffer->Release();
      object->Release();
    }
    if ( handle->buffer[1] ) {
      LPDIRECTSOUNDCAPTURE object = (LPDIRECTSOUNDCAPTURE) handle->id[1];
      LPDIRECTSOUNDCAPTUREBUFFER buffer = (LPDIRECTSOUNDCAPTUREBUFFER) handle->buffer[1];
      if ( buffer ) buffer->Release();
      object->Release();
    }
    CloseHandle( handle->condition );
    delete handle;
    stream_.apiHandle = 0;
  }

  for ( int i=0; i<2; i++ ) {
    if ( stream_.userBuffer[i] ) {
      free( stream_.userBuffer[i] );
      stream_.userBuffer[i] = 0;
    }
  }

  if ( stream_.deviceBuffer ) {
    free( stream_.deviceBuffer );
    stream_.deviceBuffer = 0;
  }

  stream_.state = STREAM_CLOSED;
  return FAILURE;
}

void RtApiDs :: closeStream()
{
  if ( stream_.state == STREAM_CLOSED ) {
    errorText_ = "RtApiDs::closeStream(): no open stream to close!";
    error( RTAUDIO_WARNING );
    return;
  }

  // Stop the callback thread.
  stream_.callbackInfo.isRunning = false;
  WaitForSingleObject( (HANDLE) stream_.callbackInfo.thread, INFINITE );
  CloseHandle( (HANDLE) stream_.callbackInfo.thread );

  DsHandle *handle = (DsHandle *) stream_.apiHandle;
  if ( handle ) {
    if ( handle->buffer[0] ) { // the object pointer can be NULL and valid
      LPDIRECTSOUND object = (LPDIRECTSOUND) handle->id[0];
      LPDIRECTSOUNDBUFFER buffer = (LPDIRECTSOUNDBUFFER) handle->buffer[0];
      if ( buffer ) {
        buffer->Stop();
        buffer->Release();
      }
      object->Release();
    }
    if ( handle->buffer[1] ) {
      LPDIRECTSOUNDCAPTURE object = (LPDIRECTSOUNDCAPTURE) handle->id[1];
      LPDIRECTSOUNDCAPTUREBUFFER buffer = (LPDIRECTSOUNDCAPTUREBUFFER) handle->buffer[1];
      if ( buffer ) {
        buffer->Stop();
        buffer->Release();
      }
      object->Release();
    }
    CloseHandle( handle->condition );
    delete handle;
    stream_.apiHandle = 0;
  }

  for ( int i=0; i<2; i++ ) {
    if ( stream_.userBuffer[i] ) {
      free( stream_.userBuffer[i] );
      stream_.userBuffer[i] = 0;
    }
  }

  if ( stream_.deviceBuffer ) {
    free( stream_.deviceBuffer );
    stream_.deviceBuffer = 0;
  }

  clearStreamInfo();
  //stream_.mode = UNINITIALIZED;
  //stream_.state = STREAM_CLOSED;
}

RtAudioErrorType RtApiDs :: startStream()
{
  if ( stream_.state != STREAM_STOPPED ) {
    if ( stream_.state == STREAM_RUNNING )
      errorText_ = "RtApiDs::startStream(): the stream is already running!";
    else if ( stream_.state == STREAM_STOPPING || stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiDs::startStream(): the stream is stopping or closed!";
    return error( RTAUDIO_WARNING );
  }

  /*
  #if defined( HAVE_GETTIMEOFDAY )
  gettimeofday( &stream_.lastTickTimestamp, NULL );
  #endif
  */
  
  DsHandle *handle = (DsHandle *) stream_.apiHandle;

  // Increase scheduler frequency on lesser windows (a side-effect of
  // increasing timer accuracy).  On greater windows (Win2K or later),
  // this is already in effect.
  timeBeginPeriod( 1 ); 

  buffersRolling = false;
  duplexPrerollBytes = 0;

  if ( stream_.mode == DUPLEX ) {
    // 0.5 seconds of silence in DUPLEX mode while the devices spin up and synchronize.
    duplexPrerollBytes = (int) ( 0.5 * stream_.sampleRate * formatBytes( stream_.deviceFormat[1] ) * stream_.nDeviceChannels[1] );
  }

  HRESULT result = 0;
  if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX ) {

    LPDIRECTSOUNDBUFFER buffer = (LPDIRECTSOUNDBUFFER) handle->buffer[0];
    result = buffer->Play( 0, 0, DSBPLAY_LOOPING );
    if ( FAILED( result ) ) {
      errorStream_ << "RtApiDs::startStream: error (" << getErrorString( result ) << ") starting output buffer!";
      errorText_ = errorStream_.str();
      goto unlock;
    }
  }

  if ( stream_.mode == INPUT || stream_.mode == DUPLEX ) {

    LPDIRECTSOUNDCAPTUREBUFFER buffer = (LPDIRECTSOUNDCAPTUREBUFFER) handle->buffer[1];
    result = buffer->Start( DSCBSTART_LOOPING );
    if ( FAILED( result ) ) {
      errorStream_ << "RtApiDs::startStream: error (" << getErrorString( result ) << ") starting input buffer!";
      errorText_ = errorStream_.str();
      goto unlock;
    }
  }

  handle->drainCounter = 0;
  handle->internalDrain = false;
  ResetEvent( handle->condition );
  guard_->run++;
  stream_.state = STREAM_RUNNING;

 unlock:
  if ( FAILED( result ) ) error( RTAUDIO_SYSTEM_ERROR );
  return RTAUDIO_NO_ERROR;
}

RtAudioErrorType RtApiDs :: stopStream()
{
  if ( stream_.state != STREAM_RUNNING && stream_.state != STREAM_STOPPING ) {
    if ( stream_.state == STREAM_STOPPED )
      errorText_ = "RtApiDs::stopStream(): the stream is already stopped!";
    else if ( stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiDs::stopStream(): the stream is closed!";
    return error( RTAUDIO_WARNING );
  }

  HRESULT result = 0;
  LPVOID audioPtr;
  DWORD dataLen;
  DsHandle *handle = (DsHandle *) stream_.apiHandle;
  if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX ) {
    unsigned int expected = 0;
    if ( handle->drainCounter.compare_exchange_strong( expected, 2 ) ) {
      WaitForSingleObject( handle->condition, INFINITE );  // block until signaled
    }

    stream_.state = STREAM_STOPPED;

    MUTEX_LOCK( &stream_.mutex );

    // Stop the buffer and clear memory
    LPDIRECTSOUNDBUFFER buffer = (LPDIRECTSOUNDBUFFER) handle->buffer[0];
    result = buffer->Stop();
    if ( FAILED( result ) ) {
      errorStream_ << "RtApiDs::stopStream: error (" << getErrorString( result ) << ") stopping output buffer!";
      errorText_ = errorStream_.str();
      goto unlock;
    }

    // Lock the buffer and clear it so that if we start to play again,
    // we won't have old data playing.
    result = buffer->Lock( 0, handle->dsBufferSize[0], &audioPtr, &dataLen, NULL, NULL, 0 );
    if ( FAILED( result ) ) {
      errorStream_ << "RtApiDs::stopStream: error (" << getErrorString( result ) << ") locking output buffer!";
      errorText_ = errorStream_.str();
      goto unlock;
    }

    // Zero the DS buffer
    ZeroMemory( audioPtr, dataLen );

    // Unlock the DS buffer
    result = buffer->Unlock( audioPtr, dataLen, NULL, 0 );
    if ( FAILED( result ) ) {
      errorStream_ << "RtApiDs::stopStream: error (" << getErrorString( result ) << ") unlocking output buffer!";
      errorText_ = errorStream_.str();
      goto unlock;
    }

    // If we start playing again, we must begin at beginning of buffer.
    handle->bufferPointer[0] = 0;
  }

  if ( stream_.mode == INPUT || stream_.mode == DUPLEX ) {
    LPDIRECTSOUNDCAPTUREBUFFER buffer = (LPDIRECTSOUNDCAPTUREBUFFER) handle->buffer[1];
    audioPtr = NULL;
    dataLen = 0;

    stream_.state = STREAM_STOPPED;

    if ( stream_.mode != DUPLEX )
      MUTEX_LOCK( &stream_.mutex );

    result = buffer->Stop();
    if ( FAILED( result ) ) {
      errorStream_ << "RtApiDs::stopStream: error (" << getErrorString( result ) << ") stopping input buffer!";
      errorText_ = errorStream_.str();
      goto unlock;
    }

    // Lock the buffer and clear it so that if we start to play again,
    // we won't have old data playing.
    result = buffer->Lock( 0, handle->dsBufferSize[1], &audioPtr, &dataLen, NULL, NULL, 0 );
    if ( FAILED( result ) ) {
      errorStream_ << "RtApiDs::stopStream: error (" << getErrorString( result ) << ") locking input buffer!";
      errorText_ = errorStream_.str();
      goto unlock;
    }

    // Zero the DS buffer
    ZeroMemory( audioPtr, dataLen );

    // Unlock the DS buffer
    result = buffer->Unlock( audioPtr, dataLen, NULL, 0 );
    if ( FAILED( result ) ) {
      errorStream_ << "RtApiDs::stopStream: error (" << getErrorString( result ) << ") unlocking input buffer!";
      errorText_ = errorStream_.str();
      goto unlock;
    }

    // If we start recording again, we must begin at beginning of buffer.
    handle->bufferPointer[1] = 0;
  }

 unlock:
  timeEndPeriod( 1 ); // revert to normal scheduler frequency on lesser windows.
  MUTEX_UNLOCK( &stream_.mutex );

  if ( FAILED( result ) ) error( RTAUDIO_SYSTEM_ERROR );
  return RTAUDIO_NO_ERROR;
}

RtAudioErrorType RtApiDs :: abortStream()
{
  if ( stream_.state != STREAM_RUNNING ) {
    if ( stream_.state == STREAM_STOPPED )
      errorText_ = "RtApiDs::abortStream(): the stream is already stopped!";
    else if ( stream_.state == STREAM_STOPPING || stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiDs::abortStream(): the stream is stopping or closed!";
    return error( RTAUDIO_WARNING );
  }

  DsHandle *handle = (DsHandle *) stream_.apiHandle;
  handle->drainCounter = 2;

  return stopStream();
}

void RtApiDs :: callbackEvent()
{
  const unsigned long run = guard_->run;
  if ( stream_.state == STREAM_STOPPED || stream_.state == STREAM_STOPPING ) {
    Sleep( 50 ); // sleep 50 milliseconds
    return;
  }

  if ( stream_.state == STREAM_CLOSED ) {
    errorText_ = "RtApiDs::callbackEvent(): the stream is closed ... this shouldn't happen!";
    error( RTAUDIO_WARNING );
    return;
  }

  RunScope scopeOfRun( *guard_, stream_.state, run );
  if ( !scopeOfRun.runs() ) return;

  CallbackInfo *info = (CallbackInfo *) &stream_.callbackInfo;
  DsHandle *handle = (DsHandle *) stream_.apiHandle;

  // Check if we were draining the stream and signal is finished.
  if ( handle->drainCounter > stream_.nBuffers + 2 ) {

    // The application can have stopped the stream already, and its state stays.
    StreamState running = STREAM_RUNNING;
    const bool first = stream_.state.compare_exchange_strong( running, STREAM_STOPPING );
    if ( handle->internalDrain == false )
      SetEvent( handle->condition );
    else if ( first )
      stopStream();
    return;
  }

  // Invoke user callback to get fresh output data UNLESS we are
  // draining stream.
  if ( handle->drainCounter == 0 ) {
    RtAudioCallback callback = info->callback;
    double streamTime = getStreamTime();
    RtAudioStreamStatus status = 0;
    if ( stream_.mode != INPUT && handle->xrun[0] == true ) {
      status |= RTAUDIO_OUTPUT_UNDERFLOW;
      handle->xrun[0] = false;
    }
    if ( stream_.mode != OUTPUT && handle->xrun[1] == true ) {
      status |= RTAUDIO_INPUT_OVERFLOW;
      handle->xrun[1] = false;
    }
    int cbReturnValue = callback( stream_.userBuffer[0], stream_.userBuffer[1],
                                  stream_.bufferSize, streamTime, status, info->userData );
    // If a stop of the application already drains the stream, it goes on.
    unsigned int expected = 0;
    if ( cbReturnValue == 2 ) {
      if ( handle->drainCounter.compare_exchange_strong( expected, 2 ) ) {
        // The application can have stopped the stream already, and its state stays.
        StreamState running = STREAM_RUNNING;
        if ( stream_.state.compare_exchange_strong( running, STREAM_STOPPING ) ) stopStream();
        return;
      }
    }
    else if ( cbReturnValue == 1 ) {
      if ( handle->drainCounter.compare_exchange_strong( expected, 1 ) )
        handle->internalDrain = true;
    }
  }

  HRESULT result;
  DWORD currentWritePointer, safeWritePointer;
  DWORD currentReadPointer, safeReadPointer;
  UINT nextWritePointer;

  LPVOID buffer1 = NULL;
  LPVOID buffer2 = NULL;
  DWORD bufferSize1 = 0;
  DWORD bufferSize2 = 0;

  char *buffer;
  long bufferBytes;

  MUTEX_LOCK( &stream_.mutex );
  if ( stream_.state == STREAM_STOPPED ) {
    MUTEX_UNLOCK( &stream_.mutex );
    return;
  }

  if ( buffersRolling == false ) {
    if ( stream_.mode == DUPLEX ) {
      //assert( handle->dsBufferSize[0] == handle->dsBufferSize[1] );

      // It takes a while for the devices to get rolling. As a result,
      // there's no guarantee that the capture and write device pointers
      // will move in lockstep.  Wait here for both devices to start
      // rolling, and then set our buffer pointers accordingly.
      // e.g. Crystal Drivers: the capture buffer starts up 5700 to 9600
      // bytes later than the write buffer.

      // Stub: a serious risk of having a pre-emptive scheduling round
      // take place between the two GetCurrentPosition calls... but I'm
      // really not sure how to solve the problem.  Temporarily boost to
      // Realtime priority, maybe; but I'm not sure what priority the
      // DirectSound service threads run at. We *should* be roughly
      // within a ms or so of correct.

      LPDIRECTSOUNDBUFFER dsWriteBuffer = (LPDIRECTSOUNDBUFFER) handle->buffer[0];
      LPDIRECTSOUNDCAPTUREBUFFER dsCaptureBuffer = (LPDIRECTSOUNDCAPTUREBUFFER) handle->buffer[1];

      DWORD startSafeWritePointer, startSafeReadPointer;

      result = dsWriteBuffer->GetCurrentPosition( NULL, &startSafeWritePointer );
      if ( FAILED( result ) ) {
        errorStream_ << "RtApiDs::callbackEvent: error (" << getErrorString( result ) << ") getting current write position!";
        errorText_ = errorStream_.str();
        MUTEX_UNLOCK( &stream_.mutex );
        error( RTAUDIO_SYSTEM_ERROR );
        return;
      }
      result = dsCaptureBuffer->GetCurrentPosition( NULL, &startSafeReadPointer );
      if ( FAILED( result ) ) {
        errorStream_ << "RtApiDs::callbackEvent: error (" << getErrorString( result ) << ") getting current read position!";
        errorText_ = errorStream_.str();
        MUTEX_UNLOCK( &stream_.mutex );
        error( RTAUDIO_SYSTEM_ERROR );
        return;
      }
      while ( true ) {
        result = dsWriteBuffer->GetCurrentPosition( NULL, &safeWritePointer );
        if ( FAILED( result ) ) {
          errorStream_ << "RtApiDs::callbackEvent: error (" << getErrorString( result ) << ") getting current write position!";
          errorText_ = errorStream_.str();
          MUTEX_UNLOCK( &stream_.mutex );
          error( RTAUDIO_SYSTEM_ERROR );
          return;
        }
        result = dsCaptureBuffer->GetCurrentPosition( NULL, &safeReadPointer );
        if ( FAILED( result ) ) {
          errorStream_ << "RtApiDs::callbackEvent: error (" << getErrorString( result ) << ") getting current read position!";
          errorText_ = errorStream_.str();
          MUTEX_UNLOCK( &stream_.mutex );
          error( RTAUDIO_SYSTEM_ERROR );
          return;
        }
        if ( safeWritePointer != startSafeWritePointer && safeReadPointer != startSafeReadPointer ) break;
        Sleep( 1 );
      }

      //assert( handle->dsBufferSize[0] == handle->dsBufferSize[1] );

      handle->bufferPointer[0] = safeWritePointer + handle->dsPointerLeadTime[0];
      if ( handle->bufferPointer[0] >= handle->dsBufferSize[0] ) handle->bufferPointer[0] -= handle->dsBufferSize[0];
      handle->bufferPointer[1] = safeReadPointer;
    }
    else if ( stream_.mode == OUTPUT ) {

      // Set the proper nextWritePosition after initial startup.
      LPDIRECTSOUNDBUFFER dsWriteBuffer = (LPDIRECTSOUNDBUFFER) handle->buffer[0];
      result = dsWriteBuffer->GetCurrentPosition( &currentWritePointer, &safeWritePointer );
      if ( FAILED( result ) ) {
        errorStream_ << "RtApiDs::callbackEvent: error (" << getErrorString( result ) << ") getting current write position!";
        errorText_ = errorStream_.str();
        MUTEX_UNLOCK( &stream_.mutex );
        error( RTAUDIO_SYSTEM_ERROR );
        return;
      }
      handle->bufferPointer[0] = safeWritePointer + handle->dsPointerLeadTime[0];
      if ( handle->bufferPointer[0] >= handle->dsBufferSize[0] ) handle->bufferPointer[0] -= handle->dsBufferSize[0];
    }

    buffersRolling = true;
  }

  if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX ) {
    
    LPDIRECTSOUNDBUFFER dsBuffer = (LPDIRECTSOUNDBUFFER) handle->buffer[0];

    if ( handle->drainCounter > 1 ) { // write zeros to the output stream
      bufferBytes = stream_.bufferSize * stream_.nUserChannels[0];
      bufferBytes *= formatBytes( stream_.userFormat );
      memset( stream_.userBuffer[0], 0, bufferBytes );
    }

    // Setup parameters and do buffer conversion if necessary.
    if ( stream_.doConvertBuffer[0] ) {
      buffer = stream_.deviceBuffer;
      convertBuffer( buffer, stream_.userBuffer[0], stream_.convertInfo[0] );
      bufferBytes = stream_.bufferSize * stream_.nDeviceChannels[0];
      bufferBytes *= formatBytes( stream_.deviceFormat[0] );
    }
    else {
      buffer = stream_.userBuffer[0];
      bufferBytes = stream_.bufferSize * stream_.nUserChannels[0];
      bufferBytes *= formatBytes( stream_.userFormat );
    }

    // No byte swapping necessary in DirectSound implementation.

    // Ahhh ... windoze.  16-bit data is signed but 8-bit data is
    // unsigned.  So, we need to convert our signed 8-bit data here to
    // unsigned.
    if ( stream_.deviceFormat[0] == RTAUDIO_SINT8 )
      for ( int i=0; i<bufferBytes; i++ ) buffer[i] = (unsigned char) ( buffer[i] + 128 );

    DWORD dsBufferSize = handle->dsBufferSize[0];
    nextWritePointer = handle->bufferPointer[0];

    DWORD endWrite, leadPointer;
    while ( true ) {
      // Find out where the read and "safe write" pointers are.
      result = dsBuffer->GetCurrentPosition( &currentWritePointer, &safeWritePointer );
      if ( FAILED( result ) ) {
        errorStream_ << "RtApiDs::callbackEvent: error (" << getErrorString( result ) << ") getting current write position!";
        errorText_ = errorStream_.str();
        MUTEX_UNLOCK( &stream_.mutex );
        error( RTAUDIO_SYSTEM_ERROR );
        return;
      }

      // We will copy our output buffer into the region between
      // safeWritePointer and leadPointer.  If leadPointer is not
      // beyond the next endWrite position, wait until it is.
      leadPointer = safeWritePointer + handle->dsPointerLeadTime[0];
      //std::cout << "safeWritePointer = " << safeWritePointer << ", leadPointer = " << leadPointer << ", nextWritePointer = " << nextWritePointer << std::endl;
      if ( leadPointer > dsBufferSize ) leadPointer -= dsBufferSize;
      if ( leadPointer < nextWritePointer ) leadPointer += dsBufferSize; // unwrap offset
      endWrite = nextWritePointer + bufferBytes;

      // Check whether the entire write region is behind the play pointer.
      if ( leadPointer >= endWrite ) break;

      // If we are here, then we must wait until the leadPointer advances
      // beyond the end of our next write region. We use the
      // Sleep() function to suspend operation until that happens.
      double millis = ( endWrite - leadPointer ) * 1000.0;
      millis /= ( formatBytes( stream_.deviceFormat[0]) * stream_.nDeviceChannels[0] * stream_.sampleRate);
      if ( millis < 1.0 ) millis = 1.0;
      Sleep( (DWORD) millis );
    }

    if ( dsPointerBetween( nextWritePointer, safeWritePointer, currentWritePointer, dsBufferSize )
         || dsPointerBetween( endWrite, safeWritePointer, currentWritePointer, dsBufferSize ) ) { 
      // We've strayed into the forbidden zone ... resync the read pointer.
      handle->xrun[0] = true;
      nextWritePointer = safeWritePointer + handle->dsPointerLeadTime[0] - bufferBytes;
      if ( nextWritePointer >= dsBufferSize ) nextWritePointer -= dsBufferSize;
      handle->bufferPointer[0] = nextWritePointer;
      endWrite = nextWritePointer + bufferBytes;
    }

    // Lock free space in the buffer
    result = dsBuffer->Lock( nextWritePointer, bufferBytes, &buffer1,
                             &bufferSize1, &buffer2, &bufferSize2, 0 );
    if ( FAILED( result ) ) {
      errorStream_ << "RtApiDs::callbackEvent: error (" << getErrorString( result ) << ") locking buffer during playback!";
      errorText_ = errorStream_.str();
      MUTEX_UNLOCK( &stream_.mutex );
      error( RTAUDIO_SYSTEM_ERROR );
      return;
    }

    // Copy our buffer into the DS buffer
    CopyMemory( buffer1, buffer, bufferSize1 );
    if ( buffer2 != NULL ) CopyMemory( buffer2, buffer+bufferSize1, bufferSize2 );

    // Update our buffer offset and unlock sound buffer
    dsBuffer->Unlock( buffer1, bufferSize1, buffer2, bufferSize2 );
    if ( FAILED( result ) ) {
      errorStream_ << "RtApiDs::callbackEvent: error (" << getErrorString( result ) << ") unlocking buffer during playback!";
      errorText_ = errorStream_.str();
      MUTEX_UNLOCK( &stream_.mutex );
      error( RTAUDIO_SYSTEM_ERROR );
      return;
    }
    nextWritePointer = ( nextWritePointer + bufferSize1 + bufferSize2 ) % dsBufferSize;
    handle->bufferPointer[0] = nextWritePointer;
  }

  // Don't bother draining input
  if ( handle->drainCounter ) {
    handle->drainCounter++;
    goto unlock;
  }

  if ( stream_.mode == INPUT || stream_.mode == DUPLEX ) {

    // Setup parameters.
    if ( stream_.doConvertBuffer[1] ) {
      buffer = stream_.deviceBuffer;
      bufferBytes = stream_.bufferSize * stream_.nDeviceChannels[1];
      bufferBytes *= formatBytes( stream_.deviceFormat[1] );
    }
    else {
      buffer = stream_.userBuffer[1];
      bufferBytes = stream_.bufferSize * stream_.nUserChannels[1];
      bufferBytes *= formatBytes( stream_.userFormat );
    }

    LPDIRECTSOUNDCAPTUREBUFFER dsBuffer = (LPDIRECTSOUNDCAPTUREBUFFER) handle->buffer[1];
    long nextReadPointer = handle->bufferPointer[1];
    DWORD dsBufferSize = handle->dsBufferSize[1];

    // Find out where the write and "safe read" pointers are.
    result = dsBuffer->GetCurrentPosition( &currentReadPointer, &safeReadPointer );
    if ( FAILED( result ) ) {
      errorStream_ << "RtApiDs::callbackEvent: error (" << getErrorString( result ) << ") getting current read position!";
      errorText_ = errorStream_.str();
      MUTEX_UNLOCK( &stream_.mutex );
      error( RTAUDIO_SYSTEM_ERROR );
      return;
    }

    if ( safeReadPointer < (DWORD)nextReadPointer ) safeReadPointer += dsBufferSize; // unwrap offset
    DWORD endRead = nextReadPointer + bufferBytes;

    // Handling depends on whether we are INPUT or DUPLEX. 
    // If we're in INPUT mode then waiting is a good thing. If we're in DUPLEX mode,
    // then a wait here will drag the write pointers into the forbidden zone.
    // 
    // In DUPLEX mode, rather than wait, we will back off the read pointer until 
    // it's in a safe position. This causes dropouts, but it seems to be the only 
    // practical way to sync up the read and write pointers reliably, given the 
    // the very complex relationship between phase and increment of the read and write 
    // pointers.
    //
    // In order to minimize audible dropouts in DUPLEX mode, we will
    // provide a pre-roll period of 0.5 seconds in which we return
    // zeros from the read buffer while the pointers sync up.

    if ( stream_.mode == DUPLEX ) {
      if ( safeReadPointer < endRead ) {
        if ( duplexPrerollBytes <= 0 ) {
          // Pre-roll time over. Be more aggressive.
          int adjustment = endRead-safeReadPointer;

          handle->xrun[1] = true;
          // Two cases:
          //   - large adjustments: we've probably run out of CPU cycles, so just resync exactly,
          //     and perform fine adjustments later.
          //   - small adjustments: back off by twice as much.
          if ( adjustment >= 2*bufferBytes )
            nextReadPointer = safeReadPointer-2*bufferBytes;
          else
            nextReadPointer = safeReadPointer-bufferBytes-adjustment;

          if ( nextReadPointer < 0 ) nextReadPointer += dsBufferSize;

        }
        else {
          // In pre=roll time. Just do it.
          nextReadPointer = safeReadPointer - bufferBytes;
          while ( nextReadPointer < 0 ) nextReadPointer += dsBufferSize;
        }
        endRead = nextReadPointer + bufferBytes;
      }
    }
    else { // mode == INPUT
      while ( safeReadPointer < endRead && stream_.callbackInfo.isRunning ) {
        // See comments for playback.
        double millis = (endRead - safeReadPointer) * 1000.0;
        millis /= ( formatBytes(stream_.deviceFormat[1]) * stream_.nDeviceChannels[1] * stream_.sampleRate);
        if ( millis < 1.0 ) millis = 1.0;
        Sleep( (DWORD) millis );

        // Wake up and find out where we are now.
        result = dsBuffer->GetCurrentPosition( &currentReadPointer, &safeReadPointer );
        if ( FAILED( result ) ) {
          errorStream_ << "RtApiDs::callbackEvent: error (" << getErrorString( result ) << ") getting current read position!";
          errorText_ = errorStream_.str();
          MUTEX_UNLOCK( &stream_.mutex );
          error( RTAUDIO_SYSTEM_ERROR );
          return;
        }
      
        if ( safeReadPointer < (DWORD)nextReadPointer ) safeReadPointer += dsBufferSize; // unwrap offset
      }
    }

    // Lock free space in the buffer
    result = dsBuffer->Lock( nextReadPointer, bufferBytes, &buffer1,
                             &bufferSize1, &buffer2, &bufferSize2, 0 );
    if ( FAILED( result ) ) {
      errorStream_ << "RtApiDs::callbackEvent: error (" << getErrorString( result ) << ") locking capture buffer!";
      errorText_ = errorStream_.str();
      MUTEX_UNLOCK( &stream_.mutex );
      error( RTAUDIO_SYSTEM_ERROR );
      return;
    }

    if ( duplexPrerollBytes <= 0 ) {
      // Copy our buffer into the DS buffer
      CopyMemory( buffer, buffer1, bufferSize1 );
      if ( buffer2 != NULL ) CopyMemory( buffer+bufferSize1, buffer2, bufferSize2 );
    }
    else {
      memset( buffer, 0, bufferSize1 );
      if ( buffer2 != NULL ) memset( buffer + bufferSize1, 0, bufferSize2 );
      duplexPrerollBytes -= bufferSize1 + bufferSize2;
    }

    // Update our buffer offset and unlock sound buffer
    nextReadPointer = ( nextReadPointer + bufferSize1 + bufferSize2 ) % dsBufferSize;
    dsBuffer->Unlock( buffer1, bufferSize1, buffer2, bufferSize2 );
    if ( FAILED( result ) ) {
      errorStream_ << "RtApiDs::callbackEvent: error (" << getErrorString( result ) << ") unlocking capture buffer!";
      errorText_ = errorStream_.str();
      MUTEX_UNLOCK( &stream_.mutex );
      error( RTAUDIO_SYSTEM_ERROR );
      return;
    }
    handle->bufferPointer[1] = nextReadPointer;

    // No byte swapping necessary in DirectSound implementation.

    // If necessary, convert 8-bit data from unsigned to signed.
    if ( stream_.deviceFormat[1] == RTAUDIO_SINT8 )
      for ( int j=0; j<bufferBytes; j++ ) buffer[j] = (signed char) ( buffer[j] - 128 );

    // Do buffer conversion if necessary.
    if ( stream_.doConvertBuffer[1] )
      convertBuffer( stream_.userBuffer[1], stream_.deviceBuffer, stream_.convertInfo[1] );
  }

 unlock:
  MUTEX_UNLOCK( &stream_.mutex );
  RtApi::tickStreamTime();
}

// Definitions for utility functions and callbacks
// specific to the DirectSound implementation.

static unsigned __stdcall callbackHandler( void *ptr )
{
  CallbackInfo *info = (CallbackInfo *) ptr;
  RtApiDs *object = (RtApiDs *) info->object;
  RunningFlag* isRunning = &info->isRunning;

  while ( *isRunning == true ) {
    object->callbackEvent();
  }

  _endthreadex( 0 );
  return 0;
}

static BOOL CALLBACK deviceQueryCallback( LPGUID lpguid,
                                          LPCTSTR description,
                                          LPCTSTR lpctstr,
                                          LPVOID lpContext )
{
  struct DsProbeData& probeInfo = *(struct DsProbeData*) lpContext;
  std::vector<struct DsDevice>& dsDevices = *probeInfo.dsDevices;

  HRESULT hr;
  bool validDevice = false;
  if ( probeInfo.isInput == true ) {
    DSCCAPS caps;
    LPDIRECTSOUNDCAPTURE object;

    hr = DirectSoundCaptureCreate(  lpguid, &object,   NULL );
    if ( hr != DS_OK ) return TRUE;

    caps.dwSize = sizeof(caps);
    hr = object->GetCaps( &caps );
    if ( hr == DS_OK ) {
      if ( caps.dwChannels > 0 && caps.dwFormats > 0 )
        validDevice = true;
    }
    object->Release();
  }
  else {
    DSCAPS caps;
    LPDIRECTSOUND object;
    hr = DirectSoundCreate(  lpguid, &object,   NULL );
    if ( hr != DS_OK ) return TRUE;

    caps.dwSize = sizeof(caps);
    hr = object->GetCaps( &caps );
    if ( hr == DS_OK ) {
      if ( caps.dwFlags & DSCAPS_PRIMARYMONO || caps.dwFlags & DSCAPS_PRIMARYSTEREO )
        validDevice = true;
    }
    object->Release();
  }

  if ( validDevice ) {
    // If good device, then save its name and guid.
    DsDevice device;
    device.name = convertCharPointerToStdString( description );
    device.epID = convertCharPointerToStdString(lpctstr);
    device.id = lpguid;
    device.isInput = probeInfo.isInput;
    dsDevices.push_back( device );
  }

  return TRUE;
}

static const char* getErrorString( int code )
{
  switch ( code ) {

  case DSERR_ALLOCATED:
    return "Already allocated";

  case DSERR_CONTROLUNAVAIL:
    return "Control unavailable";

  case DSERR_INVALIDPARAM:
    return "Invalid parameter";

  case DSERR_INVALIDCALL:
    return "Invalid call";

  case DSERR_GENERIC:
    return "Generic error";

  case DSERR_PRIOLEVELNEEDED:
    return "Priority level needed";

  case DSERR_OUTOFMEMORY:
    return "Out of memory";

  case DSERR_BADFORMAT:
    return "The sample rate or the channel format is not supported";

  case DSERR_UNSUPPORTED:
    return "Not supported";

  case DSERR_NODRIVER:
    return "No driver";

  case DSERR_ALREADYINITIALIZED:
    return "Already initialized";

  case DSERR_NOAGGREGATION:
    return "No aggregation";

  case DSERR_BUFFERLOST:
    return "Buffer lost";

  case DSERR_OTHERAPPHASPRIO:
    return "Another application already has priority";

  case DSERR_UNINITIALIZED:
    return "Uninitialized";

  default:
    return "DirectSound unknown error";
  }
}
//******************** End of __WINDOWS_DS__ *********************//
#endif


#if defined(__LINUX_ALSA__)

#include <alsa/asoundlib.h>
#include <unistd.h>

  // A structure to hold various information related to the ALSA API
  // implementation.
struct AlsaHandle {
  snd_pcm_t *handles[2];
  // Per-channel pointers for non-interleaved transfers (snd_pcm_readn /
  // snd_pcm_writen), one array per mode. Sized in probeDeviceOpen() so the
  // callback thread never allocates.
  std::vector<void *> channelBuffers[2];
  std::vector<char> silence; // one buffer of the output of a duplex stream
  bool synchronized;
  bool xrun[2];
  pthread_cond_t runnable_cv;
  bool runnable;
  bool inputRead; // the user buffer has the input of the last read, and nothing was read after it
  int ahead; // buffers of silence that the output of a duplex stream still needs before its first one
  int reserve; // what "ahead" was at the start, or zero if that is not known yet
  int checks; // callbacks that still look if that was enough
  // For a duplex stream, since it has begun, or begun again. The frames that
  // wait in both directions together stay the same with one clock, also when
  // this thread is late. The devices give their places in steps, so one value
  // can be wrong by such a step, but the mean of many hardly is.
  struct Watch {
    enum { COUNT = 64 };
    struct Mean {
      double value, spread; // the spread is the mean distance from the value
    };
    int outputs;
    snd_pcm_sframes_t both[COUNT];   // after each of the last outputs
    Mean first;                      // of the first outputs
    bool slow;                       // a slow callback, and the input that waits since then is not used up
    int late;                        // outputs since the last one in time
    unsigned long long times[4];     // of the last gaps that no slow callback has made, in nanoseconds
    unsigned long long begun, inputTime; // when the last input was read
    Watch() { begin( 0 ); }
    void begin( unsigned long long now )
    {
      outputs = 0;
      first.value = first.spread = 0;
      slow = false;
      late = 0;
      for ( int i=0; i<4; i++ ) times[i] = 0;
      begun = now;
      inputTime = 0;
    }
    Mean mean( void ) const
    {
      Mean result = { 0, 0 };
      for ( int i=0; i<COUNT; i++ ) result.value += (double) both[i] / COUNT;
      for ( int i=0; i<COUNT; i++ ) result.spread += std::abs( (double) both[i] - result.value ) / COUNT;
      return result;
    }
    void add( snd_pcm_sframes_t frames, bool isLate )
    {
      both[outputs % COUNT] = frames;
      late = isLate ? std::min( late + 1, 128 ) : 0;
      if ( ++outputs == COUNT ) first = mean();
      if ( outputs == 1024 * COUNT ) outputs = 2 * COUNT; // it never ends
    }
    // True if clearly less waits than at the start. If there were several gaps
    // already, a smaller difference is enough.
    bool less( double some ) const
    {
      if ( outputs < 2 * COUNT ) return false;
      const Mean last = mean();
      return ( first.value - last.value ) * ( often() ? 2 : 1 ) > std::max( some, std::max( first.spread, last.spread ) / 2 );
    }
    void addTime( unsigned long long now )
    {
      for ( int i=3; i>0; i-- ) times[i] = times[i-1];
      times[0] = now;
    }
    // Four such gaps in ten seconds, or no output in time for longer than it
    // takes to make up for a slow callback.
    bool often( void ) const { return ( times[3] > 0 && times[0] - times[3] < 10000000000ull ) || late == 128; }
  } watch;
  bool early; // the last start came soon after the one before

  AlsaHandle()
#if _cplusplus >= 201103L
    :handles{nullptr, nullptr}, synchronized(false), runnable(false), inputRead(false), ahead(1), reserve(0), checks(0), early(false) { xrun[0] = false; xrun[1] = false; }
#else 
    : synchronized(false), runnable(false), inputRead(false), ahead(1), reserve(0), checks(0), early(false) { handles[0] = NULL; handles[1] = NULL; xrun[0] = false; xrun[1] = false; }
#endif
};

static void *alsaCallbackHandler( void * ptr );

// ALSA has no notice for a device that is gone: every call on it fails.
static bool alsaDeviceIsLost( snd_pcm_t *handle, int result )
{
  return result == -ENODEV || ( result < 0 && snd_pcm_state( handle ) == SND_PCM_STATE_DISCONNECTED );
}

RtApiAlsa :: RtApiAlsa()
{
  usesWorker_ = true;
}

RtApiAlsa :: ~RtApiAlsa()
{
  detachGuard();
  if ( stream_.state != STREAM_CLOSED ) closeStream();
}

void RtApiAlsa :: probeDevices( void )
{
  // See list of required functionality in RtApi::probeDevices().
  
  int result, device, card;
  char name[128];
  snd_ctl_t *handle = 0;
  snd_ctl_card_info_t *ctlinfo;
  snd_pcm_info_t *pcminfo;
  snd_ctl_card_info_alloca(&ctlinfo);
  snd_pcm_info_alloca(&pcminfo);
  // First element isthe device hw ID, second is the device "pretty name"
  std::vector<std::pair<std::string, std::string>> deviceID_prettyName;
  snd_pcm_stream_t stream;
  std::string defaultDeviceName;

  // Add the default interface if available.
  result = snd_ctl_open( &handle, "default", 0 );
  if (result == 0) {
    deviceID_prettyName.push_back({"default", "Default ALSA Device"});
    defaultDeviceName = deviceID_prettyName[0].second;
    snd_ctl_close( handle );
    snd_config_update_free_global();
  }

  // Add the Pulse interface if available.
  result = snd_ctl_open( &handle, "pulse", 0 );
  if (result == 0) {
    deviceID_prettyName.push_back({"pulse",  "PulseAudio Sound Server"});
    snd_ctl_close( handle );
    snd_config_update_free_global();
  }
  
  // Count cards and devices and get ascii identifiers.
  card = -1;
  snd_card_next( &card );
  while ( card >= 0 ) {
    sprintf( name, "hw:%d", card );
    result = snd_ctl_open( &handle, name, 0 );
    if ( result < 0 ) {
      handle = 0;
      errorStream_ << "RtApiAlsa::probeDevices: control open, card = " << card << ", " << snd_strerror( result ) << ".";
      errorText_ = errorStream_.str();
      error( RTAUDIO_WARNING );
      goto nextcard;
    }
    result = snd_ctl_card_info( handle, ctlinfo );
    if ( result < 0 ) {
      errorStream_ << "RtApiAlsa::probeDevices: control info, card = " << card << ", " << snd_strerror( result ) << ".";
      errorText_ = errorStream_.str();
      error( RTAUDIO_WARNING );
      goto nextcard;
    }
    device = -1;
    while( 1 ) {
      result = snd_ctl_pcm_next_device( handle, &device );
      if ( result < 0 ) {
        errorStream_ << "RtApiAlsa::probeDevices: control next device, card = " << card << ", " << snd_strerror( result ) << ".";
        errorText_ = errorStream_.str();
        error( RTAUDIO_WARNING );
        break;
      }
      if ( device < 0 )
        break;

      snd_pcm_info_set_device( pcminfo, device );
      snd_pcm_info_set_subdevice( pcminfo, 0 );
      stream = SND_PCM_STREAM_PLAYBACK;
      snd_pcm_info_set_stream( pcminfo, stream );
      result = snd_ctl_pcm_info( handle, pcminfo );
      if ( result < 0 ) {
        if ( result == -ENOENT ) { // try as input stream
          stream = SND_PCM_STREAM_CAPTURE;
          snd_pcm_info_set_stream( pcminfo, stream );
          result = snd_ctl_pcm_info( handle, pcminfo );
          if ( result < 0 ) {
            errorStream_ << "RtApiAlsa::probeDevices: control pcm info, card = " << card << ", device = " << device << ", " << snd_strerror( result ) << ".";
            errorText_ = errorStream_.str();
            error( RTAUDIO_WARNING );
            continue;
          }
        }
        else continue;
      }
      sprintf( name, "hw:%s,%d", snd_ctl_card_info_get_id(ctlinfo), device );
      std::string id(name);
      sprintf( name, "%s (%s)", snd_ctl_card_info_get_name(ctlinfo), snd_pcm_info_get_id(pcminfo) );
      std::string prettyName(name);
      deviceID_prettyName.push_back( {id, prettyName} );
      if ( card == 0 && device == 0 && defaultDeviceName.empty() )
        defaultDeviceName = name;
    }
  nextcard:
    if ( handle ) {
      snd_ctl_close( handle );
      snd_config_update_free_global();
    }
    snd_card_next( &card );
  }

  if ( deviceID_prettyName.size() == 0 ) {
    deviceList_.clear();
    deviceIdPairs_.clear();
    return;
  }

  // Clean removed devices
  for ( auto it = deviceIdPairs_.begin(); it != deviceIdPairs_.end(); ) {
    bool found = false;
    for ( auto& d: deviceID_prettyName ) {
      if ( d.first == (*it).first ) {
        found = true;
        break;
      }
    }

    if ( found )
      ++it;
    else
      it = deviceIdPairs_.erase(it);
  }

  // Fill or update the deviceList_ and also save a corresponding list of Ids.
  for ( auto& d : deviceID_prettyName ) {
    bool found = false;
    for ( auto& dID : deviceIdPairs_ ) {
      if ( d.first == dID.first ) {
        found = true;
        break; // We already have this device.
      }
    }

    if ( found )
      continue;

    // new device
    RtAudio::DeviceInfo info;
    info.name = d.second;
    info.uid = d.first;
    if ( probeDeviceInfo( info, d.first ) == false ) continue; // ignore if probe fails
    info.ID = currentDeviceId_++;  // arbitrary internal device ID
    if ( info.name == defaultDeviceName ) {
      if ( info.outputChannels > 0 ) info.isDefaultOutput = true;
      if ( info.inputChannels > 0 ) info.isDefaultInput = true;
    }
    deviceList_.push_back( info );
    deviceIdPairs_.push_back({d.first, info.ID});
    // I don't see that ALSA provides property listeners to know if
    // devices are removed or added.
  }

  // Remove any devices left in the list that are no longer available.
  for ( std::vector<RtAudio::DeviceInfo>::iterator it=deviceList_.begin(); it!=deviceList_.end(); )
  {
    auto itID = deviceIdPairs_.begin();
    while ( itID != deviceIdPairs_.end() ) {
      if ( (*it).ID == (*itID).second ) {
        break;
      }
      ++itID;
    }

    if ( itID == deviceIdPairs_.end() ) {
      // not found so remove it from our list
      it = deviceList_.erase( it );
    }
    else
      ++it;
  }
}

bool RtApiAlsa :: probeDeviceInfo( RtAudio::DeviceInfo& info, std::string name )
{
  int result, openMode = SND_PCM_ASYNC;
  snd_pcm_stream_t stream;
  snd_pcm_t *phandle;
  snd_pcm_hw_params_t *params;
  snd_pcm_hw_params_alloca( &params );

  // First try for playback
  stream = SND_PCM_STREAM_PLAYBACK;
  result = snd_pcm_open( &phandle, name.c_str(), stream, openMode | SND_PCM_NONBLOCK );
  if ( result < 0 ) {
    if ( result == -16 ) return false; // device busy ... can't probe or use
    if ( result != -2 ) { // device doesn't support playback
      errorStream_ << "RtApiAlsa::probeDeviceInfo: snd_pcm_open (playback) error for device (" << name << "), " << snd_strerror( result ) << ".";
      errorText_ = errorStream_.str();
      error( RTAUDIO_WARNING );
    }
    goto captureProbe;
  }

  // The device is open ... fill the parameter structure.
  result = snd_pcm_hw_params_any( phandle, params );
  if ( result < 0 ) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
    errorStream_ << "RtApiAlsa::probeDeviceInfo: snd_pcm_hw_params error for device (" << name << "), " << snd_strerror( result ) << ".";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    goto captureProbe;
  }

  // Get output channel information.
  unsigned int value;
  result = snd_pcm_hw_params_get_channels_max( params, &value );
  if ( result < 0 ) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
    errorStream_ << "RtApiAlsa::probeDeviceInfo: error getting device (" << name << ") output channels, " << snd_strerror( result ) << ".";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    goto captureProbe;
  }
  info.outputChannels = value;
  snd_pcm_close( phandle );
  snd_config_update_free_global();

 captureProbe:
  stream = SND_PCM_STREAM_CAPTURE;
  result = snd_pcm_open( &phandle, name.c_str(), stream, openMode | SND_PCM_NONBLOCK);
  if ( result < 0 && result ) {
    if ( result != -2 && result != -16 ) { // device busy or doesn't support capture
      errorStream_ << "RtApiAlsa::probeDeviceInfo: snd_pcm_open (capture) error for device (" << name << "), " << snd_strerror( result ) << ".";
      errorText_ = errorStream_.str();
      error( RTAUDIO_WARNING );
    }
    if ( info.outputChannels == 0 ) return false;
    goto probeParameters;
  }

  // The device is open ... fill the parameter structure.
  result = snd_pcm_hw_params_any( phandle, params );
  if ( result < 0 ) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
    errorStream_ << "RtApiAlsa::probeDeviceInfo: snd_pcm_hw_params error for device (" << name << "), " << snd_strerror( result ) << ".";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    if ( info.outputChannels == 0 ) return false;
    goto probeParameters;
  }

  result = snd_pcm_hw_params_get_channels_max( params, &value );
  if ( result < 0 ) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
    errorStream_ << "RtApiAlsa::probeDeviceInfo: error getting device (" << name << ") input channels, " << snd_strerror( result ) << ".";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    if ( info.outputChannels == 0 ) return false;
    goto probeParameters;
  }
  info.inputChannels = value;
  snd_pcm_close( phandle );
  snd_config_update_free_global();

  // If device opens for both playback and capture, we determine the channels.
  if ( info.outputChannels > 0 && info.inputChannels > 0 )
    info.duplexChannels = (info.outputChannels > info.inputChannels) ? info.inputChannels : info.outputChannels;

 probeParameters:
  // At this point, we just need to figure out the supported data
  // formats and sample rates.  We'll proceed by opening the device in
  // the direction with the maximum number of channels, or playback if
  // they are equal.  This might limit our sample rate options, but so
  // be it.

  if ( info.outputChannels >= info.inputChannels )
    stream = SND_PCM_STREAM_PLAYBACK;
  else
    stream = SND_PCM_STREAM_CAPTURE;

  result = snd_pcm_open( &phandle, name.c_str(), stream, openMode | SND_PCM_NONBLOCK);
  if ( result < 0 ) {
    errorStream_ << "RtApiAlsa::probeDeviceInfo: snd_pcm_open error for device (" << name << "), " << snd_strerror( result ) << ".";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  // The device is open ... fill the parameter structure.
  result = snd_pcm_hw_params_any( phandle, params );
  if ( result < 0 ) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
    errorStream_ << "RtApiAlsa::probeDeviceInfo: snd_pcm_hw_params error for device (" << name << "), " << snd_strerror( result ) << ".";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  // Test our discrete set of sample rate values.
  info.sampleRates.clear();
  for ( unsigned int i=0; i<MAX_SAMPLE_RATES; i++ ) {
    if ( snd_pcm_hw_params_test_rate( phandle, params, SAMPLE_RATES[i], 0 ) == 0 ) {
      info.sampleRates.push_back( SAMPLE_RATES[i] );

      if ( !info.preferredSampleRate || ( SAMPLE_RATES[i] <= 48000 && SAMPLE_RATES[i] > info.preferredSampleRate ) )
        info.preferredSampleRate = SAMPLE_RATES[i];
    }
  }
  if ( info.sampleRates.size() == 0 ) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
    errorStream_ << "RtApiAlsa::probeDeviceInfo: no supported sample rates found for device (" << name << ").";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  // Probe the supported data formats ... we don't care about endian-ness just yet
  snd_pcm_format_t format;
  info.nativeFormats = 0;
  format = SND_PCM_FORMAT_S8;
  if ( snd_pcm_hw_params_test_format( phandle, params, format ) == 0 )
    info.nativeFormats |= RTAUDIO_SINT8;
  format = SND_PCM_FORMAT_S16;
  if ( snd_pcm_hw_params_test_format( phandle, params, format ) == 0 )
    info.nativeFormats |= RTAUDIO_SINT16;
  format = SND_PCM_FORMAT_S24;
  if ( snd_pcm_hw_params_test_format( phandle, params, format ) == 0 )
    info.nativeFormats |= RTAUDIO_SINT24;
  format = SND_PCM_FORMAT_S24_3LE;
  if ( snd_pcm_hw_params_test_format( phandle, params, format ) == 0 )
    info.nativeFormats |= RTAUDIO_SINT24;
  format = SND_PCM_FORMAT_S32;
  if ( snd_pcm_hw_params_test_format( phandle, params, format ) == 0 )
    info.nativeFormats |= RTAUDIO_SINT32;
  format = SND_PCM_FORMAT_FLOAT;
  if ( snd_pcm_hw_params_test_format( phandle, params, format ) == 0 )
    info.nativeFormats |= RTAUDIO_FLOAT32;
  format = SND_PCM_FORMAT_FLOAT64;
  if ( snd_pcm_hw_params_test_format( phandle, params, format ) == 0 )
    info.nativeFormats |= RTAUDIO_FLOAT64;

  // Check that we have at least one supported format
  if ( info.nativeFormats == 0 ) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
    errorStream_ << "RtApiAlsa::probeDeviceInfo: pcm device (" << name << ") data format not supported by RtAudio.";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  // Close the device and return
  snd_pcm_close( phandle );
  snd_config_update_free_global();
  return true;
}

bool RtApiAlsa :: probeDeviceOpen( unsigned int deviceId, StreamMode mode, unsigned int channels,
                                   unsigned int firstChannel, unsigned int sampleRate,
                                   RtAudioFormat format, unsigned int *bufferSize,
                                   RtAudio::StreamOptions *options )

{
#if defined(__RTAUDIO_DEBUG__)
  struct SndOutputTdealloc {
    SndOutputTdealloc() : _out(NULL) { snd_output_stdio_attach(&_out, stderr, 0); }
    ~SndOutputTdealloc() { snd_output_close(_out); }
    operator snd_output_t*() { return _out; }
    snd_output_t *_out;
  } out;
#endif

  std::string name;
  for ( auto& id : deviceIdPairs_) {
    if ( id.second == deviceId ) {
      name = id.first;
      break;
    }
  }

  snd_pcm_stream_t stream;
  if ( mode == OUTPUT )
    stream = SND_PCM_STREAM_PLAYBACK;
  else
    stream = SND_PCM_STREAM_CAPTURE;

  snd_pcm_t *phandle;
  int openMode = SND_PCM_ASYNC;
  int result = snd_pcm_open( &phandle, name.c_str(), stream, openMode );
  if ( result < 0 ) {
    if ( mode == OUTPUT )
      errorStream_ << "RtApiAlsa::probeDeviceOpen: pcm device (" << name << ") won't open for output.";
    else
      errorStream_ << "RtApiAlsa::probeDeviceOpen: pcm device (" << name << ") won't open for input.";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  // Fill the parameter structure.
  snd_pcm_hw_params_t *hw_params;
  snd_pcm_hw_params_alloca( &hw_params );
  result = snd_pcm_hw_params_any( phandle, hw_params );
  if ( result < 0 ) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
    errorStream_ << "RtApiAlsa::probeDeviceOpen: error getting pcm device (" << name << ") parameters, " << snd_strerror( result ) << ".";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

#if defined(__RTAUDIO_DEBUG__)
  fprintf( stderr, "\nRtApiAlsa: dump hardware params just after device open:\n\n" );
  snd_pcm_hw_params_dump( hw_params, out );
#endif

  // Set access ... check user preference.
  if ( options && options->flags & RTAUDIO_NONINTERLEAVED ) {
    stream_.userInterleaved = false;
    result = snd_pcm_hw_params_set_access( phandle, hw_params, SND_PCM_ACCESS_RW_NONINTERLEAVED );
    if ( result < 0 ) {
      result = snd_pcm_hw_params_set_access( phandle, hw_params, SND_PCM_ACCESS_RW_INTERLEAVED );
      stream_.deviceInterleaved[mode] =  true;
    }
    else
      stream_.deviceInterleaved[mode] = false;
  }
  else {
    stream_.userInterleaved = true;
    result = snd_pcm_hw_params_set_access( phandle, hw_params, SND_PCM_ACCESS_RW_INTERLEAVED );
    if ( result < 0 ) {
      result = snd_pcm_hw_params_set_access( phandle, hw_params, SND_PCM_ACCESS_RW_NONINTERLEAVED );
      stream_.deviceInterleaved[mode] =  false;
    }
    else
      stream_.deviceInterleaved[mode] =  true;
  }

  if ( result < 0 ) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
    errorStream_ << "RtApiAlsa::probeDeviceOpen: error setting pcm device (" << name << ") access, " << snd_strerror( result ) << ".";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  // Determine how to set the device format.
  stream_.userFormat = format;
  snd_pcm_format_t deviceFormat = SND_PCM_FORMAT_UNKNOWN;

  if ( format == RTAUDIO_SINT8 )
    deviceFormat = SND_PCM_FORMAT_S8;
  else if ( format == RTAUDIO_SINT16 )
    deviceFormat = SND_PCM_FORMAT_S16;
  else if ( format == RTAUDIO_SINT24 )
    deviceFormat = SND_PCM_FORMAT_S24;
  else if ( format == RTAUDIO_SINT32 )
    deviceFormat = SND_PCM_FORMAT_S32;
  else if ( format == RTAUDIO_FLOAT32 )
    deviceFormat = SND_PCM_FORMAT_FLOAT;
  else if ( format == RTAUDIO_FLOAT64 )
    deviceFormat = SND_PCM_FORMAT_FLOAT64;

  if ( snd_pcm_hw_params_test_format(phandle, hw_params, deviceFormat) == 0) {
    stream_.deviceFormat[mode] = format;
    goto setFormat;
  }

  // The user requested format is not natively supported by the device.
  deviceFormat = SND_PCM_FORMAT_FLOAT64;
  if ( snd_pcm_hw_params_test_format( phandle, hw_params, deviceFormat ) == 0 ) {
    stream_.deviceFormat[mode] = RTAUDIO_FLOAT64;
    goto setFormat;
  }

  deviceFormat = SND_PCM_FORMAT_FLOAT;
  if ( snd_pcm_hw_params_test_format(phandle, hw_params, deviceFormat ) == 0 ) {
    stream_.deviceFormat[mode] = RTAUDIO_FLOAT32;
    goto setFormat;
  }

  deviceFormat = SND_PCM_FORMAT_S32;
  if ( snd_pcm_hw_params_test_format(phandle, hw_params, deviceFormat ) == 0 ) {
    stream_.deviceFormat[mode] = RTAUDIO_SINT32;
    goto setFormat;
  }

  deviceFormat = SND_PCM_FORMAT_S24;
  if ( snd_pcm_hw_params_test_format(phandle, hw_params, deviceFormat ) == 0 ) {
    stream_.deviceFormat[mode] = RTAUDIO_SINT24;
    goto setFormat;
  }

  deviceFormat = SND_PCM_FORMAT_S16;
  if ( snd_pcm_hw_params_test_format(phandle, hw_params, deviceFormat ) == 0 ) {
    stream_.deviceFormat[mode] = RTAUDIO_SINT16;
    goto setFormat;
  }

  deviceFormat = SND_PCM_FORMAT_S8;
  if ( snd_pcm_hw_params_test_format(phandle, hw_params, deviceFormat ) == 0 ) {
    stream_.deviceFormat[mode] = RTAUDIO_SINT8;
    goto setFormat;
  }

  // If we get here, no supported format was found.
  snd_pcm_close( phandle );
  snd_config_update_free_global();
  errorStream_ << "RtApiAlsa::probeDeviceOpen: pcm device (" << name << ") data format not supported by RtAudio.";
  errorText_ = errorStream_.str();
  return FAILURE;

 setFormat:
  result = snd_pcm_hw_params_set_format( phandle, hw_params, deviceFormat );
  if ( result < 0 ) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
    errorStream_ << "RtApiAlsa::probeDeviceOpen: error setting pcm device (" << name << ") data format, " << snd_strerror( result ) << ".";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  // Determine whether byte-swaping is necessary.
  stream_.doByteSwap[mode] = false;
  if ( deviceFormat != SND_PCM_FORMAT_S8 ) {
    result = snd_pcm_format_cpu_endian( deviceFormat );
    if ( result == 0 )
      stream_.doByteSwap[mode] = true;
    else if (result < 0) {
      snd_pcm_close( phandle );
      snd_config_update_free_global();
      errorStream_ << "RtApiAlsa::probeDeviceOpen: error getting pcm device (" << name << ") endian-ness, " << snd_strerror( result ) << ".";
      errorText_ = errorStream_.str();
      return FAILURE;
    }
  }

  // Set the sample rate.
  result = snd_pcm_hw_params_set_rate_near( phandle, hw_params, (unsigned int*) &sampleRate, 0 );
  if ( result < 0 ) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
    errorStream_ << "RtApiAlsa::probeDeviceOpen: error setting sample rate on device (" << name << "), " << snd_strerror( result ) << ".";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  // Determine the number of channels for this device.  We support a possible
  // minimum device channel number > than the value requested by the user.
  stream_.nUserChannels[mode] = channels;
  unsigned int value;
  result = snd_pcm_hw_params_get_channels_max( hw_params, &value );
  unsigned int deviceChannels = value;
  if ( result < 0 || deviceChannels < channels + firstChannel ) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
    errorStream_ << "RtApiAlsa::probeDeviceOpen: requested channel parameters not supported by device (" << name << "), " << snd_strerror( result ) << ".";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  result = snd_pcm_hw_params_get_channels_min( hw_params, &value );
  if ( result < 0 ) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
    errorStream_ << "RtApiAlsa::probeDeviceOpen: error getting minimum channels for device (" << name << "), " << snd_strerror( result ) << ".";
    errorText_ = errorStream_.str();
    return FAILURE;
  }
  deviceChannels = value;
  if ( deviceChannels < channels + firstChannel ) deviceChannels = channels + firstChannel;
  stream_.nDeviceChannels[mode] = deviceChannels;

  // Set the device channels.
  result = snd_pcm_hw_params_set_channels( phandle, hw_params, deviceChannels );
  if ( result < 0 ) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
    errorStream_ << "RtApiAlsa::probeDeviceOpen: error setting channels for device (" << name << "), " << snd_strerror( result ) << ".";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  // Set the buffer (or period) size.
  int dir = 0;
  snd_pcm_uframes_t periodSize = *bufferSize;
  result = snd_pcm_hw_params_set_period_size_near( phandle, hw_params, &periodSize, &dir );
  if ( result < 0 ) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
    errorStream_ << "RtApiAlsa::probeDeviceOpen: error setting period size for device (" << name << "), " << snd_strerror( result ) << ".";
    errorText_ = errorStream_.str();
    return FAILURE;
  }
  *bufferSize = periodSize;

  // Set the buffer number, which in ALSA is referred to as the "period".
  unsigned int periods = 0;
  if ( options && options->flags & RTAUDIO_MINIMIZE_LATENCY ) periods = 2;
  if ( options && options->numberOfBuffers > 0 ) periods = options->numberOfBuffers;
  if ( periods < 2 ) periods = 4; // a fairly safe default value
  result = snd_pcm_hw_params_set_periods_near( phandle, hw_params, &periods, &dir );
  if ( result < 0 ) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
    errorStream_ << "RtApiAlsa::probeDeviceOpen: error setting periods for device (" << name << "), " << snd_strerror( result ) << ".";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  // If attempting to setup a duplex stream, the bufferSize parameter
  // MUST be the same in both directions!
  if ( stream_.mode == OUTPUT && mode == INPUT && *bufferSize != stream_.bufferSize ) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
    errorStream_ << "RtApiAlsa::probeDeviceOpen: system error setting buffer size for duplex stream on device (" << name << ").";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  stream_.bufferSize = *bufferSize;

  // Install the hardware configuration
  result = snd_pcm_hw_params( phandle, hw_params );
  if ( result < 0 ) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
    errorStream_ << "RtApiAlsa::probeDeviceOpen: error installing hardware configuration on device (" << name << "), " << snd_strerror( result ) << ".";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

#if defined(__RTAUDIO_DEBUG__)
  fprintf(stderr, "\nRtApiAlsa: dump hardware params after installation:\n\n");
  snd_pcm_hw_params_dump( hw_params, out );
#endif

  // Set the software configuration to fill buffers with zeros and prevent device stopping on xruns.
  snd_pcm_sw_params_t *sw_params = NULL;
  snd_pcm_sw_params_alloca( &sw_params );
  snd_pcm_sw_params_current( phandle, sw_params );
  snd_pcm_sw_params_set_start_threshold( phandle, sw_params, *bufferSize );
  snd_pcm_sw_params_set_stop_threshold( phandle, sw_params, ULONG_MAX );
  snd_pcm_sw_params_set_silence_threshold( phandle, sw_params, 0 );

  // The following two settings were suggested by Theo Veenker
  //snd_pcm_sw_params_set_avail_min( phandle, sw_params, *bufferSize );
  //snd_pcm_sw_params_set_xfer_align( phandle, sw_params, 1 );

  // here are two options for a fix
  //snd_pcm_sw_params_set_silence_size( phandle, sw_params, ULONG_MAX );
  snd_pcm_uframes_t val;
  snd_pcm_sw_params_get_boundary( sw_params, &val );
  snd_pcm_sw_params_set_silence_size( phandle, sw_params, val );

  // For getStreamTimestamps().
  snd_pcm_tstamp_type_t clock;
  snd_pcm_sw_params_set_tstamp_mode( phandle, sw_params, SND_PCM_TSTAMP_ENABLE );
  if ( snd_pcm_sw_params_get_tstamp_type( sw_params, &clock ) == 0 && clock != SND_PCM_TSTAMP_TYPE_MONOTONIC )
    snd_pcm_sw_params_set_tstamp_type( phandle, sw_params, SND_PCM_TSTAMP_TYPE_MONOTONIC );

  result = snd_pcm_sw_params( phandle, sw_params );
  if ( result < 0 ) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
    errorStream_ << "RtApiAlsa::probeDeviceOpen: error installing software configuration on device (" << name << "), " << snd_strerror( result ) << ".";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

#if defined(__RTAUDIO_DEBUG__)
  fprintf(stderr, "\nRtApiAlsa: dump software params after installation:\n\n");
  snd_pcm_sw_params_dump( sw_params, out );
#endif

  // Set flags for buffer conversion
  stream_.doConvertBuffer[mode] = false;
  if ( stream_.userFormat != stream_.deviceFormat[mode] )
    stream_.doConvertBuffer[mode] = true;
  if ( stream_.nUserChannels[mode] < stream_.nDeviceChannels[mode] )
    stream_.doConvertBuffer[mode] = true;
  if ( stream_.userInterleaved != stream_.deviceInterleaved[mode] &&
       stream_.nUserChannels[mode] > 1 )
    stream_.doConvertBuffer[mode] = true;

  // Allocate the ApiHandle if necessary and then save.
  AlsaHandle *apiInfo = 0;
  if ( stream_.apiHandle == 0 ) {
    try {
      apiInfo = (AlsaHandle *) new AlsaHandle;
    }
    catch ( std::bad_alloc& ) {
      errorText_ = "RtApiAlsa::probeDeviceOpen: error allocating AlsaHandle memory.";
      goto error;
    }

    if ( pthread_cond_init( &apiInfo->runnable_cv, NULL ) ) {
      errorText_ = "RtApiAlsa::probeDeviceOpen: error initializing pthread condition variable.";
      goto error;
    }

    stream_.apiHandle = (void *) apiInfo;
    apiInfo->handles[0] = 0;
    apiInfo->handles[1] = 0;
  }
  else {
    apiInfo = (AlsaHandle *) stream_.apiHandle;
  }
  apiInfo->handles[mode] = phandle;
  phandle = 0;

  // The callback passes either the device buffer (nDeviceChannels) or the
  // user buffer (nUserChannels) to ALSA, so size for the larger of the two.
  try {
    apiInfo->channelBuffers[mode].assign( std::max( stream_.nUserChannels[mode],
                                                    stream_.nDeviceChannels[mode] ),
                                          (void *) 0 );
  }
  catch ( std::bad_alloc& ) {
    errorText_ = "RtApiAlsa::probeDeviceOpen: error allocating channel pointer memory.";
    goto error;
  }

  // Allocate necessary internal buffers.
  unsigned long bufferBytes;
  bufferBytes = stream_.nUserChannels[mode] * *bufferSize * formatBytes( stream_.userFormat );
  stream_.userBuffer[mode] = (char *) calloc( bufferBytes, 1 );
  if ( stream_.userBuffer[mode] == NULL ) {
    errorText_ = "RtApiAlsa::probeDeviceOpen: error allocating user buffer memory.";
    goto error;
  }

  if ( stream_.doConvertBuffer[mode] ) {

    bool makeBuffer = true;
    bufferBytes = stream_.nDeviceChannels[mode] * formatBytes( stream_.deviceFormat[mode] );
    if ( mode == INPUT ) {
      if ( stream_.mode == OUTPUT && stream_.deviceBuffer ) {
        unsigned long bytesOut = stream_.nDeviceChannels[0] * formatBytes( stream_.deviceFormat[0] );
        if ( bufferBytes <= bytesOut ) makeBuffer = false;
      }
    }

    if ( makeBuffer ) {
      bufferBytes *= *bufferSize;
      if ( stream_.deviceBuffer ) free( stream_.deviceBuffer );
      stream_.deviceBuffer = (char *) calloc( bufferBytes, 1 );
      if ( stream_.deviceBuffer == NULL ) {
        errorText_ = "RtApiAlsa::probeDeviceOpen: error allocating device buffer memory.";
        goto error;
      }
    }
  }

  stream_.sampleRate = sampleRate;
  stream_.nBuffers = periods;
  stream_.deviceId[mode] = deviceId;
  stream_.state = STREAM_STOPPED;

  // Setup the buffer conversion information structure.
  if ( stream_.doConvertBuffer[mode] ) setConvertInfo( mode, firstChannel );

  // Setup thread if necessary.
  if ( stream_.mode == OUTPUT && mode == INPUT ) {
    // We had already set up an output stream.
    stream_.mode = DUPLEX;
    try {
      apiInfo->silence.assign( (size_t) stream_.bufferSize * apiInfo->channelBuffers[0].size() *
                               std::max( formatBytes( stream_.userFormat ), formatBytes( stream_.deviceFormat[0] ) ), 0 );
    }
    catch ( std::bad_alloc& ) {
      errorText_ = "RtApiAlsa::probeDeviceOpen: error allocating buffer memory.";
      goto error;
    }
    // Link the streams if possible.
    apiInfo->synchronized = false;
    if ( snd_pcm_link( apiInfo->handles[0], apiInfo->handles[1] ) == 0 )
      apiInfo->synchronized = true;
    else {
      errorText_ = "RtApiAlsa::probeDeviceOpen: unable to synchronize input and output devices.";
      error( RTAUDIO_WARNING );
    }
  }
  else {
    stream_.mode = mode;

    // Setup callback thread.
    stream_.callbackInfo.object = (void *) this;

    // Set the thread attributes for joinable and realtime scheduling
    // priority (optional).  The higher priority will only take affect
    // if the program is run as root or suid. Note, under Linux
    // processes with CAP_SYS_NICE privilege, a user can change
    // scheduling policy and priority (thus need not be root). See
    // POSIX "capabilities".
    pthread_attr_t attr;
    pthread_attr_init( &attr );
    pthread_attr_setdetachstate( &attr, PTHREAD_CREATE_JOINABLE );
#ifdef SCHED_RR // Undefined with some OSes (e.g. NetBSD 1.6.x with GNU Pthread)
    if ( options && options->flags & RTAUDIO_SCHEDULE_REALTIME ) {
      stream_.callbackInfo.doRealtime = true;
      struct sched_param param;
      int priority = options->priority;
      int min = sched_get_priority_min( SCHED_RR );
      int max = sched_get_priority_max( SCHED_RR );
      if ( priority < min ) priority = min;
      else if ( priority > max ) priority = max;
      param.sched_priority = priority;

      // Set the policy BEFORE the priority. Otherwise it fails.
      pthread_attr_setschedpolicy(&attr, SCHED_RR);
      pthread_attr_setscope (&attr, PTHREAD_SCOPE_SYSTEM);
      // This is definitely required. Otherwise it fails.
      pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
      pthread_attr_setschedparam(&attr, &param);
    }
    else
      pthread_attr_setschedpolicy( &attr, SCHED_OTHER );
#else
    pthread_attr_setschedpolicy( &attr, SCHED_OTHER );
#endif

    stream_.callbackInfo.isRunning = true;
    result = pthread_create( &stream_.callbackInfo.thread, &attr, alsaCallbackHandler, &stream_.callbackInfo );
    pthread_attr_destroy( &attr );
    if ( result ) {
      // Failed. Try instead with default attributes.
      result = pthread_create( &stream_.callbackInfo.thread, NULL, alsaCallbackHandler, &stream_.callbackInfo );
      if ( result ) {
        stream_.callbackInfo.isRunning = false;
        errorText_ = "RtApiAlsa::error creating callback thread!";
        goto error;
      }
    }
  }

  snd_config_update_free_global();
  return SUCCESS;

 error:
  if ( apiInfo ) {
    if ( stream_.callbackInfo.isRunning ) {
      // The callback thread started for the first half of a duplex stream is
      // waiting on runnable_cv: stop and join it before destroying the
      // condition variable (as closeStream does).
      stream_.callbackInfo.isRunning = false;
      MUTEX_LOCK( &stream_.mutex );
      apiInfo->runnable = true;
      pthread_cond_signal( &apiInfo->runnable_cv );
      MUTEX_UNLOCK( &stream_.mutex );
      pthread_join( stream_.callbackInfo.thread, NULL );
    }
    pthread_cond_destroy( &apiInfo->runnable_cv );
    bool pcm_closed = false;
    if ( apiInfo->handles[0] ) {
      snd_pcm_close( apiInfo->handles[0] );
      pcm_closed = true;
    }
    if ( apiInfo->handles[1] ) {
      snd_pcm_close( apiInfo->handles[1] );
      pcm_closed = true;
    }
    if ( pcm_closed ) {
      snd_config_update_free_global();
    }
    delete apiInfo;
    stream_.apiHandle = 0;
  }

  if ( phandle) {
    snd_pcm_close( phandle );
    snd_config_update_free_global();
  } 

  for ( int i=0; i<2; i++ ) {
    if ( stream_.userBuffer[i] ) {
      free( stream_.userBuffer[i] );
      stream_.userBuffer[i] = 0;
    }
  }

  if ( stream_.deviceBuffer ) {
    free( stream_.deviceBuffer );
    stream_.deviceBuffer = 0;
  }

  stream_.state = STREAM_CLOSED;
  return FAILURE;
}

void RtApiAlsa :: closeStream()
{
  if ( guard_->inCallback() ) { // this thread would wait for its own end
    errorText_ = "RtApiAlsa::closeStream(): the stream cannot be closed by its own callback.";
    error( RTAUDIO_WARNING );
    return;
  }

  StreamLock lock( guard_ );
  if ( stream_.state == STREAM_CLOSED ) {
    errorText_ = "RtApiAlsa::closeStream(): no open stream to close!";
    error( RTAUDIO_WARNING );
    return;
  }

  AlsaHandle *apiInfo = (AlsaHandle *) stream_.apiHandle;
  stream_.callbackInfo.isRunning = false;
  MUTEX_LOCK( &stream_.mutex );
  if ( stream_.state == STREAM_STOPPED ) {
    apiInfo->runnable = true;
    pthread_cond_signal( &apiInfo->runnable_cv );
  }
  MUTEX_UNLOCK( &stream_.mutex );
  pthread_join( stream_.callbackInfo.thread, NULL );

  if ( stream_.state == STREAM_RUNNING ) {
    stream_.state = STREAM_STOPPED;
    if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX )
      snd_pcm_drop( apiInfo->handles[0] );
    if ( stream_.mode == INPUT || stream_.mode == DUPLEX )
      snd_pcm_drop( apiInfo->handles[1] );
  }

  if ( apiInfo ) {
    pthread_cond_destroy( &apiInfo->runnable_cv );
    bool pcm_closed = false;
    if ( apiInfo->handles[0] ){
      snd_pcm_close( apiInfo->handles[0] );
      pcm_closed = true;
    }
    if ( apiInfo->handles[1] ){
      snd_pcm_close( apiInfo->handles[1] );
      pcm_closed = true;
    }
    if ( pcm_closed ) {
      snd_config_update_free_global();
    }
    delete apiInfo;
    stream_.apiHandle = 0;
  }

  for ( int i=0; i<2; i++ ) {
    if ( stream_.userBuffer[i] ) {
      free( stream_.userBuffer[i] );
      stream_.userBuffer[i] = 0;
    }
  }

  if ( stream_.deviceBuffer ) {
    free( stream_.deviceBuffer );
    stream_.deviceBuffer = 0;
  }

  clearStreamInfo();
}

RtAudioErrorType RtApiAlsa :: startStream()
{
  // This method calls snd_pcm_prepare if the device isn't already in that state.

  StreamLock lock( guard_ );
  if ( stream_.state != STREAM_STOPPED ) {
    if ( stream_.state == STREAM_RUNNING )
      errorText_ = "RtApiAlsa::startStream(): the stream is already running!";
    else if ( stream_.state == STREAM_STOPPING || stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiAlsa::startStream(): the stream is stopping or closed!";
    return error( RTAUDIO_WARNING );
  }

  MUTEX_LOCK( &stream_.mutex );

  /*
  #if defined( HAVE_GETTIMEOFDAY )
  gettimeofday( &stream_.lastTickTimestamp, NULL );
  #endif
  */
  
  int result = 0;
  snd_pcm_state_t state;
  AlsaHandle *apiInfo = (AlsaHandle *) stream_.apiHandle;
  snd_pcm_t **handle = (snd_pcm_t **) apiInfo->handles;
  if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX ) {
    state = snd_pcm_state( handle[0] );
    if ( state != SND_PCM_STATE_PREPARED ) {
      result = snd_pcm_prepare( handle[0] );
      if ( result < 0 ) {
        errorStream_ << "RtApiAlsa::startStream: error preparing output pcm device, " << snd_strerror( result ) << ".";
        errorText_ = errorStream_.str();
        goto unlock;
      }
    }
  }

  if ( ( stream_.mode == INPUT || stream_.mode == DUPLEX ) && !apiInfo->synchronized ) {
    result = snd_pcm_drop(handle[1]); // fix to remove stale data received since device has been open
    state = snd_pcm_state( handle[1] );
    if ( state != SND_PCM_STATE_PREPARED ) {
      result = snd_pcm_prepare( handle[1] );
      if ( result < 0 ) {
        errorStream_ << "RtApiAlsa::startStream: error preparing input pcm device, " << snd_strerror( result ) << ".";
        errorText_ = errorStream_.str();
        goto unlock;
      }
    }
  }

  // The audio thread reads these without the lock as soon as it sees STREAM_RUNNING.
  apiInfo->inputRead = false;
  apiInfo->ahead = 1;
  apiInfo->reserve = 0;
  apiInfo->checks = 16;
  apiInfo->early = false;
  apiInfo->watch.begin( steadyNanoseconds() );
  guard_->run++;
  stream_.state = STREAM_RUNNING;
  apiInfo->runnable = true;
  pthread_cond_signal( &apiInfo->runnable_cv );

 unlock:
  MUTEX_UNLOCK( &stream_.mutex );

  if ( result < 0 ) return streamFailed( result );
  return RTAUDIO_NO_ERROR;
}

// snd_strerror() translates its text. For that it can take a lock, allocate
// memory and read a file, so the audio thread has the usual texts here.
static SystemErrorText alsaErrorText( int code )
{
  if ( !CallbackThreads::anyIsCurrent() ) return snd_strerror( code );
  switch ( -code ) {
  case EPIPE: return "Broken pipe";
#if defined(ESTRPIPE) && ESTRPIPE != EPIPE
  case ESTRPIPE: return "Streams pipe error";
#endif
  case EIO: return "Input/output error";
  case EAGAIN: return "Resource temporarily unavailable";
#if defined(EBADFD)
  case EBADFD: return "File descriptor in bad state";
#endif
  case EBUSY: return "Device or resource busy";
  case EINVAL: return "Invalid argument";
  case ENODEV: return "No such device";
  case ENOMEM: return "Cannot allocate memory";
  }
  return SystemErrorText( code );
}

RtAudioErrorType RtApiAlsa :: stopStream()
{
  StreamLock lock( guard_ );
  if ( stream_.state != STREAM_RUNNING && stream_.state != STREAM_STOPPING ) {
    if ( stream_.state == STREAM_STOPPED )
      errorText_ = "RtApiAlsa::stopStream(): the stream is already stopped!";
    else if ( stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiAlsa::stopStream(): the stream is closed!";
    return error( RTAUDIO_WARNING );
  }

  stream_.state = STREAM_STOPPED;
  MUTEX_LOCK( &stream_.mutex );

  int result = 0;
  AlsaHandle *apiInfo = (AlsaHandle *) stream_.apiHandle;
  snd_pcm_t **handle = (snd_pcm_t **) apiInfo->handles;
  if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX ) {
    if ( apiInfo->synchronized ) 
      result = snd_pcm_drop( handle[0] );
    else
      result = snd_pcm_drain( handle[0] );
    if ( result < 0 ) {
      errorStream_ << "RtApiAlsa::stopStream: error draining output pcm device, " << alsaErrorText( result ) << ".";
      errorText_ = errorStream_.str();
      goto unlock;
    }
  }

  if ( ( stream_.mode == INPUT || stream_.mode == DUPLEX ) && !apiInfo->synchronized ) {
    result = snd_pcm_drop( handle[1] );
    if ( result < 0 ) {
      errorStream_ << "RtApiAlsa::stopStream: error stopping input pcm device, " << alsaErrorText( result ) << ".";
      errorText_ = errorStream_.str();
      goto unlock;
    }
  }

 unlock:
  apiInfo->runnable = false; // fixes high CPU usage when stopped
  MUTEX_UNLOCK( &stream_.mutex );

  if ( result < 0 ) return streamFailed( result );
  return RTAUDIO_NO_ERROR;
}

RtAudioErrorType RtApiAlsa :: abortStream()
{
  StreamLock lock( guard_ );
  if ( stream_.state != STREAM_RUNNING ) {
    if ( stream_.state == STREAM_STOPPED )
      errorText_ = "RtApiAlsa::abortStream(): the stream is already stopped!";
    else if ( stream_.state == STREAM_STOPPING || stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiAlsa::abortStream(): the stream is stopping or closed!";
    return error( RTAUDIO_WARNING );
  }

  stream_.state = STREAM_STOPPED;
  MUTEX_LOCK( &stream_.mutex );

  int result = 0;
  AlsaHandle *apiInfo = (AlsaHandle *) stream_.apiHandle;
  snd_pcm_t **handle = (snd_pcm_t **) apiInfo->handles;
  if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX ) {
    result = snd_pcm_drop( handle[0] );
    if ( result < 0 ) {
      errorStream_ << "RtApiAlsa::abortStream: error aborting output pcm device, " << alsaErrorText( result ) << ".";
      errorText_ = errorStream_.str();
      goto unlock;
    }
  }

  if ( ( stream_.mode == INPUT || stream_.mode == DUPLEX ) && !apiInfo->synchronized ) {
    result = snd_pcm_drop( handle[1] );
    if ( result < 0 ) {
      errorStream_ << "RtApiAlsa::abortStream: error aborting input pcm device, " << alsaErrorText( result ) << ".";
      errorText_ = errorStream_.str();
      goto unlock;
    }
  }

 unlock:
  apiInfo->runnable = false; // fixes high CPU usage when stopped
  MUTEX_UNLOCK( &stream_.mutex );

  if ( result < 0 ) return streamFailed( result );
  return RTAUDIO_NO_ERROR;
}

// The result of a function that could not control the stream.
RtAudioErrorType RtApiAlsa :: streamFailed( int result )
{
  AlsaHandle *apiInfo = (AlsaHandle *) stream_.apiHandle;
  for ( int i=0; i<2; i++ ) {
    if ( apiInfo->handles[i] && alsaDeviceIsLost( apiInfo->handles[i], result ) ) {
      errorText_.clear();
      reportLostDevice( guard_, guard_->stream );
      return RTAUDIO_DEVICE_DISCONNECT;
    }
  }
  return error( RTAUDIO_SYSTEM_ERROR );
}

// Where a device was at one moment.
struct AlsaPlace {
  unsigned long long time; // or zero, if the system does not say it
  snd_pcm_sframes_t ahead; // frames of the buffer between the device and the application
  snd_pcm_sframes_t extra; // frames between the buffer and the connector, as far as the driver knows them
  snd_pcm_sframes_t buffer;
};

static AlsaPlace alsaPlace( snd_pcm_t *handle )
{
  AlsaPlace place = {};
  snd_pcm_status_t *status;
  snd_pcm_status_alloca( &status );
#if SND_LIB_VERSION >= 0x010100
  // The time is the one of the last change of the pointer. But some drivers,
  // as that of USB cards, count the delay on from there until now, and the
  // time must then be now as well. This makes the kernel do that.
  snd_pcm_audio_tstamp_config_t config = {};
  config.type_requested = SND_PCM_AUDIO_TSTAMP_TYPE_DEFAULT;
  config.report_delay = 1;
  snd_pcm_status_set_audio_htstamp_config( status, &config );
#endif
  if ( snd_pcm_status( handle, status ) < 0 || snd_pcm_status_get_state( status ) != SND_PCM_STATE_RUNNING ) return place;
  snd_pcm_uframes_t buffer = 0, period = 0;
  if ( snd_pcm_get_params( handle, &buffer, &period ) < 0 || buffer == 0 ) return place;
  place.buffer = (snd_pcm_sframes_t) buffer;
  const snd_pcm_sframes_t available = (snd_pcm_sframes_t) snd_pcm_status_get_avail( status );
  place.ahead = snd_pcm_stream( handle ) == SND_PCM_STREAM_PLAYBACK ? place.buffer - available : available;
  place.extra = snd_pcm_status_get_delay( status ) - place.ahead;

  // Some plug-ins give no time, or that of another clock.
  snd_htimestamp_t stamp;
  snd_pcm_status_get_htstamp( status, &stamp );
  const unsigned long long time = (unsigned long long) stamp.tv_sec * 1000000000ull + (unsigned long long) stamp.tv_nsec;
  const unsigned long long now = steadyNanoseconds();
  if ( time <= now && now - time < 1000000000ull ) place.time = time;
  return place;
}

RtAudio::StreamTimestamps RtApiAlsa :: getStreamTimestamps( void ) const
{
  return guard_->readTimes( [this]( RtAudio::StreamTimestamps &times ) {
    const AlsaHandle *apiInfo = (const AlsaHandle *) stream_.apiHandle;
    if ( !apiInfo ) return; // closed by this callback
    const snd_pcm_sframes_t frames = (snd_pcm_sframes_t) stream_.bufferSize;
    AlsaPlace input = {};
    if ( stream_.mode != OUTPUT ) input = alsaPlace( apiInfo->handles[1] );
    if ( stream_.mode != INPUT ) {
      AlsaPlace output = alsaPlace( apiInfo->handles[0] );
      // The device does not stop when it has overtaken the application. The
      // callbacks that catch up overwrite this output before it is played.
      if ( output.ahead < 0 ) output.time = 0;
      setTime( times.hasOutputTime, times.outputTime, output.time, ( output.ahead + output.extra ) * 1e9 / stream_.sampleRate );
    }
    if ( stream_.mode != OUTPUT && apiInfo->inputRead ) {
      // After an overrun, the device had written newer sound over this one.
      if ( input.ahead + frames > input.buffer ) input.time = 0;
      setTime( times.hasInputTime, times.inputTime, input.time, -(double) ( input.ahead + input.extra + frames ) * 1e9 / stream_.sampleRate );
    }
  } );
}

// True if the output has room for so many buffers of silence and the first one.
static bool alsaHolds( snd_pcm_t *handle, unsigned int frames, int silence = 2 )
{
  snd_pcm_uframes_t buffer = 0, period = 0;
  return snd_pcm_get_params( handle, &buffer, &period ) == 0 && buffer >= ( silence + 1 ) * (snd_pcm_uframes_t) frames;
}

// True if hardly any output waits when the next one is ready, and there is room
// for one more. The delay of the device says less, because it can include
// frames that have left the buffer already.
static bool alsaJustInTime( snd_pcm_t *handle, unsigned int frames, unsigned int sampleRate )
{
  snd_pcm_uframes_t buffer = 0, period = 0;
  if ( !alsaHolds( handle, frames ) || snd_pcm_get_params( handle, &buffer, &period ) < 0 ) return false;
  const snd_pcm_sframes_t room = snd_pcm_avail( handle );
  return room >= 0 && (snd_pcm_sframes_t) buffer - room < (snd_pcm_sframes_t) std::min( sampleRate / 1000, frames / 4 );
}

// The frames that the device has passed of the buffer that was just written or
// read, if this is more than zero: the output came too late, or newer input was
// written over the one that was read. The device goes on then, and gives no
// error. If this thread was held up between the transfer and this question, it
// may say so without a gap, but no gap is missed.
static snd_pcm_sframes_t alsaPassed( snd_pcm_t *handle, unsigned int frames )
{
  if ( snd_pcm_type( handle ) == SND_PCM_TYPE_NULL ) return 0; // it has always passed all
  snd_pcm_uframes_t buffer = 0, period = 0;
  if ( snd_pcm_get_params( handle, &buffer, &period ) < 0 || buffer < 2 * (snd_pcm_uframes_t) frames ) return 0;
  const snd_pcm_sframes_t available = snd_pcm_avail( handle );
  return available < 0 ? 0 : available - (snd_pcm_sframes_t) ( buffer - frames );
}

// After a gap in one direction of a duplex stream, both begin again as at the
// start. Otherwise the time from the input to the output would not be the same.
static int alsaBeginAgain( AlsaHandle *apiInfo )
{
  apiInfo->xrun[0] = apiInfo->xrun[1] = true; // what waits in both is lost
  for ( int i=0; i<2; i++ ) snd_pcm_drop( apiInfo->handles[i] );
  int result = 0;
  for ( int i=0; i<2 && result >= 0; i++ ) result = snd_pcm_prepare( apiInfo->handles[i] );
  apiInfo->ahead = std::max( 1, apiInfo->reserve );
  apiInfo->checks = 16;
  apiInfo->watch.begin( steadyNanoseconds() );
  apiInfo->inputRead = false;
  return result;
}

void RtApiAlsa :: callbackEvent()
{
  CallbackScope scope( *guard_ );
  AlsaHandle *apiInfo = (AlsaHandle *) stream_.apiHandle;
  unsigned long run = guard_->run;
  if ( stream_.state == STREAM_STOPPED ) {
    MUTEX_LOCK( &stream_.mutex );
    while ( !apiInfo->runnable )
      pthread_cond_wait( &apiInfo->runnable_cv, &stream_.mutex );

    if ( stream_.state != STREAM_RUNNING ) {
      MUTEX_UNLOCK( &stream_.mutex );
      return;
    }
    run = guard_->run;
    MUTEX_UNLOCK( &stream_.mutex );
  }

  if ( stream_.state == STREAM_CLOSED ) {
    errorText_ = "RtApiAlsa::callbackEvent(): the stream is closed ... this shouldn't happen!";
    error( RTAUDIO_WARNING );
    return;
  }

  RunScope scopeOfRun( *guard_, stream_.state, run );
  if ( !scopeOfRun.runs() ) return;

  // Two devices that are not linked begin at different times. So take the
  // first input before the output begins, and before the first callback.
  const bool inputOnly = stream_.mode == DUPLEX && !apiInfo->synchronized && apiInfo->ahead > 0 && !apiInfo->inputRead;

  int doStopStream = 0;
  if ( !inputOnly ) {
    RtAudioCallback callback = stream_.callbackInfo.callback;
    double streamTime = getStreamTime();
    RtAudioStreamStatus status = 0;
    if ( stream_.mode != INPUT && apiInfo->xrun[0] == true ) {
      status |= RTAUDIO_OUTPUT_UNDERFLOW;
      apiInfo->xrun[0] = false;
    }
    if ( stream_.mode != OUTPUT && apiInfo->xrun[1] == true ) {
      status |= RTAUDIO_INPUT_OVERFLOW;
      apiInfo->xrun[1] = false;
    }
    // The buffer can have the input from before the last stop.
    if ( stream_.mode != OUTPUT && !apiInfo->inputRead )
      memset( stream_.userBuffer[1], 0, (size_t) stream_.bufferSize * stream_.nUserChannels[1] * formatBytes( stream_.userFormat ) );
    {
      TimesScope times( *guard_ );
      doStopStream = callback( stream_.userBuffer[0], stream_.userBuffer[1],
                               stream_.bufferSize, streamTime, status, stream_.callbackInfo.userData );
    }
  }

  if ( doStopStream == 2 ) {
    abortStream();
    return;
  }

  MUTEX_LOCK( &stream_.mutex );

  // The state might change while waiting on a mutex.
  if ( stream_.state == STREAM_STOPPED ) goto unlock;
  if ( run != guard_->run ) { // stopped and started again since the callback began
    MUTEX_UNLOCK( &stream_.mutex );
    return;
  }

  int result;
  char *buffer;
  int channels;
  snd_pcm_t **handle;
  snd_pcm_sframes_t frames;
  RtAudioFormat format;
  handle = (snd_pcm_t **) apiInfo->handles;

  if ( !inputOnly && ( stream_.mode == OUTPUT || stream_.mode == DUPLEX ) ) {

    // Setup parameters and do buffer conversion if necessary.
    if ( stream_.doConvertBuffer[0] ) {
      buffer = stream_.deviceBuffer;
      convertBuffer( buffer, stream_.userBuffer[0], stream_.convertInfo[0] );
      channels = stream_.nDeviceChannels[0];
      format = stream_.deviceFormat[0];
    }
    else {
      buffer = stream_.userBuffer[0];
      channels = stream_.nUserChannels[0];
      format = stream_.userFormat;
    }

    // Do byte swapping if necessary.
    if ( stream_.doByteSwap[0] )
      byteSwapBuffer(buffer, stream_.bufferSize * channels, format);

    // The output of a duplex stream is ready one buffer after its input has
    // begun, and needs some time to get here. So one buffer of silence goes
    // ahead of the first one, and the output is heard two buffers after the
    // input. Linked devices begin together with this, and the first callback
    // has silence as its input.
    // Two devices that are not linked can take their buffers at such times that
    // the output is only just in time. This shows at the start. One more buffer
    // of silence goes after this output then, once, before the device runs empty.
    bool late = false;
    if ( stream_.mode == DUPLEX && apiInfo->reserve == 1 && apiInfo->checks > 0 && apiInfo->ahead == 0 ) {
      apiInfo->checks--;
      late = alsaJustInTime( handle[0], stream_.bufferSize, stream_.sampleRate );
    }

    // Write samples to device in interleaved/non-interleaved format.
    const bool running = snd_pcm_state( handle[0] ) == SND_PCM_STATE_RUNNING;
    for ( bool written = false; ; ) {
      const bool begin = stream_.mode == DUPLEX && apiInfo->ahead > 0;
      char *samples = begin || written ? apiInfo->silence.data() : buffer;
      if ( stream_.deviceInterleaved[0] )
        result = snd_pcm_writei( handle[0], samples, stream_.bufferSize );
      else {
        void **bufs = apiInfo->channelBuffers[0].data();
        size_t offset = stream_.bufferSize * formatBytes( format );
        for ( int i=0; i<channels; i++ )
          bufs[i] = (void *) (samples + (i * offset));
        result = snd_pcm_writen( handle[0], bufs, stream_.bufferSize );
      }
      if ( result < (int) stream_.bufferSize || written ) break;
      if ( begin ) apiInfo->ahead--;
      else {
        written = true;
        if ( !late ) break;
        apiInfo->reserve = 2;
        apiInfo->watch.begin( steadyNanoseconds() );
        apiInfo->xrun[0] = true; // the sound is interrupted
      }
    }

    if ( result < (int) stream_.bufferSize ) {
      if ( alsaDeviceIsLost( handle[0], result ) ) goto lost;
      bool again = false;
      // Either an error or underrun occurred.
      if ( result == -EPIPE ) {
        snd_pcm_state_t state = snd_pcm_state( handle[0] );
        if ( state == SND_PCM_STATE_XRUN ) {
          apiInfo->xrun[0] = true;
          result = stream_.mode == DUPLEX ? alsaBeginAgain( apiInfo ) : snd_pcm_prepare( handle[0] );
          again = stream_.mode == DUPLEX && result >= 0;
          if ( result < 0 ) {
            errorStream_ << "RtApiAlsa::callbackEvent: error preparing device after underrun, " << alsaErrorText( result ) << ".";
            errorText_ = errorStream_.str();
          }
          else
            errorText_ =  "RtApiAlsa::callbackEvent: audio write error, underrun.";
        }
        else {
          errorStream_ << "RtApiAlsa::callbackEvent: error, current state is " << snd_pcm_state_name( state ) << ", " << alsaErrorText( result ) << ".";
          errorText_ = errorStream_.str();
        }
      }
      else if ( result >= 0 )
        errorText_ = "RtApiAlsa::callbackEvent: audio write error, only a part of the buffer was written.";
      else {
        errorStream_ << "RtApiAlsa::callbackEvent: audio write error, " << alsaErrorText( result ) << ".";
        errorText_ = errorStream_.str();
      }
      error( RTAUDIO_WARNING );
      if ( again ) goto unlock;
      goto readInput;
    }

    if ( running && !late ) {
      const snd_pcm_sframes_t passed = alsaPassed( handle[0], stream_.bufferSize );
      if ( passed > 0 ) apiInfo->xrun[0] = true;
      if ( stream_.mode == DUPLEX && doStopStream == 0 && ( frames = snd_pcm_avail( handle[1] ) ) >= 0 ) {
        AlsaHandle::Watch &watch = apiInfo->watch;
        const unsigned long long now = steadyNanoseconds();
        if ( watch.inputTime > 0 && ( now - watch.inputTime ) * 1e-9 * stream_.sampleRate >= stream_.bufferSize ) watch.slow = true;
        watch.add( frames - passed, passed > 0 );
        if ( passed > 0 ) {
          // After a slow callback the input that waits makes up for it. But if
          // the clock of the input is slower, less and less waits in both
          // directions together. Then the output is late also without a slow
          // callback, and would be so for good.
          // Or there is too little silence for the times at which these devices
          // take and give, or at which this thread wakes up. Then a new start
          // helps only with more of it. The same if it was used up sooner than
          // with 2000 ppm, because no clocks differ so much.
          if ( !watch.slow && watch.late == 1 ) watch.addTime( now );
          const bool less = !watch.slow && watch.less( stream_.bufferSize / 8 );
          const int silence = std::max( 1, apiInfo->reserve );
          const bool more = ( less ? ( now - watch.begun ) * 1e-9 * stream_.sampleRate * 0.002 < (double) silence * stream_.bufferSize : watch.often() )
            && alsaHolds( handle[0], stream_.bufferSize, silence + 1 );
          if ( more ) apiInfo->reserve = silence + 1;
          if ( less || more ) goto beginAgain;
        }
        // The next read waits again, so the slow callback is made up for. An
        // output that is late after that has another reason.
        if ( frames < (snd_pcm_sframes_t) stream_.bufferSize ) watch.slow = false;
      }
    }

    // Check stream latency
    result = snd_pcm_delay( handle[0], &frames );
    if ( result == 0 && frames > 0 ) stream_.latency[0] = frames;
    // The sum of a duplex stream is right only if both are of the same moment.
    if ( stream_.mode == DUPLEX && snd_pcm_delay( handle[1], &frames ) == 0 && frames >= 0 ) stream_.latency[1] = frames;
  }

 readInput:

  if ( stream_.mode == INPUT || stream_.mode == DUPLEX ) {

    // Setup parameters.
    if ( stream_.doConvertBuffer[1] ) {
      buffer = stream_.deviceBuffer;
      channels = stream_.nDeviceChannels[1];
      format = stream_.deviceFormat[1];
    }
    else {
      buffer = stream_.userBuffer[1];
      channels = stream_.nUserChannels[1];
      format = stream_.userFormat;
    }

    // Read samples from device in interleaved/non-interleaved format.
    apiInfo->inputRead = false;
    const int full = stream_.bufferSize;
    int wanted = full, seen = 0;
    unsigned long long last = 0;
    for ( int tries=0; ; ) {
      if ( stream_.deviceInterleaved[1] )
        result = snd_pcm_readi( handle[1], buffer, wanted );
      else {
        void **bufs = apiInfo->channelBuffers[1].data();
        size_t offset = stream_.bufferSize * formatBytes( format );
        for ( int i=0; i<channels; i++ )
          bufs[i] = (void *) (buffer + (i * offset));
        result = snd_pcm_readn( handle[1], bufs, wanted );
      }
      if ( !inputOnly || result < wanted ) break;

      // Some plug-ins give nothing for two buffers and then both at once. The
      // output must last for that, so see how the input comes, if that is short.
      const int watch = apiInfo->reserve == 0 && 20 * full <= (int) stream_.sampleRate ? 5 : 1;
      if ( seen < watch ) {
        const unsigned long long now = steadyNanoseconds();
        if ( seen > 0 && ( now - last ) * 1e-9 * stream_.sampleRate > 1.5 * full && alsaHolds( handle[0], full ) ) apiInfo->ahead = 2;
        last = now;
        if ( ++seen < watch ) continue;
      }

      // More can wait already, and would make the way from the input to the
      // output longer for good. So leave it out, and begin with a full buffer
      // that has just come. If the system gives several buffers at once, that
      // is the last one of them.
      if ( wanted < full ) wanted = full;
      else {
        frames = snd_pcm_avail( handle[1] );
        if ( frames < ( full + 1 ) / 2 || ++tries > 8 ) break;
        wanted = (int) std::min( frames, (snd_pcm_sframes_t) full );
      }
    }

    if ( result < wanted ) {
      if ( alsaDeviceIsLost( handle[1], result ) ) goto lost;
      // Either an error or overrun occurred.
      if ( result == -EPIPE ) {
        snd_pcm_state_t state = snd_pcm_state( handle[1] );
        if ( state == SND_PCM_STATE_XRUN ) {
          apiInfo->xrun[1] = true;
          result = stream_.mode == DUPLEX ? alsaBeginAgain( apiInfo ) : snd_pcm_prepare( handle[1] );
          if ( result < 0 ) {
            errorStream_ << "RtApiAlsa::callbackEvent: error preparing device after overrun, " << alsaErrorText( result ) << ".";
            errorText_ = errorStream_.str();
          }
          else
            errorText_ = "RtApiAlsa::callbackEvent: audio read error, overrun.";
        }
        else {
          errorStream_ << "RtApiAlsa::callbackEvent: error, current state is " << snd_pcm_state_name( state ) << ", " << alsaErrorText( result ) << ".";
          errorText_ = errorStream_.str();
        }
      }
      else if ( result >= 0 )
        errorText_ = "RtApiAlsa::callbackEvent: audio read error, only a part of the buffer was read.";
      else {
        errorStream_ << "RtApiAlsa::callbackEvent: audio read error, " << alsaErrorText( result ) << ".";
        errorText_ = errorStream_.str();
      }
      error( RTAUDIO_WARNING );
      goto unlock;
    }

    if ( !inputOnly ) {
      const snd_pcm_sframes_t passed = alsaPassed( handle[1], full );
      if ( passed > 0 ) apiInfo->xrun[1] = true;
      if ( stream_.mode == DUPLEX && doStopStream == 0 ) {
        bool noRoom = passed > 0;
        // If the clock of the input is faster, both buffers get full. Begin
        // again before the last one of the input is, because some plug-ins
        // write over the oldest input a little earlier than they say.
        if ( !noRoom && passed > -full && alsaHolds( handle[0], full ) && alsaHolds( handle[1], full ) ) {
          frames = snd_pcm_avail( handle[0] );
          noRoom = frames >= 0 && frames < full;
        }
        // Not twice at once: if a new start did not help, the next would not.
        const bool early = apiInfo->watch.outputs < 32;
        if ( noRoom && !( early && apiInfo->early ) ) {
          apiInfo->early = early;
          goto beginAgain;
        }
      }
    }
    if ( stream_.mode == DUPLEX ) apiInfo->watch.inputTime = steadyNanoseconds();

    // Do byte swapping if necessary.
    if ( stream_.doByteSwap[1] )
      byteSwapBuffer( buffer, stream_.bufferSize * channels, format );

    // Do buffer conversion if necessary.
    if ( stream_.doConvertBuffer[1] )
      convertBuffer( stream_.userBuffer[1], stream_.deviceBuffer, stream_.convertInfo[1] );

    apiInfo->inputRead = true;
    if ( inputOnly ) apiInfo->reserve = apiInfo->ahead;

    // Check stream latency
    result = snd_pcm_delay( handle[1], &frames );
    if ( stream_.mode == INPUT && result == 0 && frames > 0 ) stream_.latency[1] = frames;
  }

 unlock:
  MUTEX_UNLOCK( &stream_.mutex );

  if ( !inputOnly ) RtApi::tickStreamTime();
  if ( doStopStream == 1 ) this->stopStream();
  return;

 beginAgain:
  result = alsaBeginAgain( apiInfo );
  if ( result >= 0 ) goto unlock;
  if ( !alsaDeviceIsLost( handle[0], result ) && !alsaDeviceIsLost( handle[1], result ) ) {
    errorStream_ << "RtApiAlsa::callbackEvent: error preparing devices after a gap, " << alsaErrorText( result ) << ".";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    goto unlock;
  }

 lost:
  // This thread ends here, and closeStream() joins it.
  stream_.callbackInfo.isRunning = false;
  MUTEX_UNLOCK( &stream_.mutex );
  reportLostDevice( guard_, guard_->stream );
}

static void *alsaCallbackHandler( void *ptr )
{
  CallbackInfo *info = (CallbackInfo *) ptr;
  RtApiAlsa *object = (RtApiAlsa *) info->object;
  RunningFlag *isRunning = &info->isRunning;

#ifdef SCHED_RR // Undefined with some OSes (e.g. NetBSD 1.6.x with GNU Pthread)
  if ( info->doRealtime ) {
    std::cerr << "RtAudio alsa: " << 
             (sched_getscheduler(0) == SCHED_RR ? "" : "_NOT_ ") << 
             "running realtime scheduling" << std::endl;
  }
#endif

  while ( *isRunning == true ) {
    pthread_testcancel();
    object->callbackEvent();
  }

  pthread_exit( NULL );
}

//******************** End of __LINUX_ALSA__ *********************//
#endif

#if defined(__LINUX_PULSE__)

// Code written by Peter Meerwald, pmeerw@pmeerw.net and Tristan Matthews.
// Updated by Gary Scavone, 2021.

#include <pulse/error.h>
#include <cstdio>

// A sink or a source, as the server gives it.
struct PaDevice {
  std::string name;        // what a stream asks for
  std::string description; // two equal sound cards have the same one
  uint32_t card;           // PA_INVALID_INDEX if it belongs to none
  bool monitor;            // gives the sound of a sink
  unsigned int channels;
  unsigned int rate;
};

// A structure needed to pass variables for device probing.
struct PaDeviceProbeInfo {
  pa_mainloop_api *paMainLoopApi;
  std::string defaultSinkName;
  std::string defaultSourceName;
  int defaultRate;
  std::vector< PaDevice > sinks;
  std::vector< PaDevice > sources;
};

static const unsigned int SUPPORTED_SAMPLERATES[] = { 8000, 16000, 22050, 32000,
                                                      44100, 48000, 96000, 192000, 0};

struct rtaudio_pa_format_mapping_t {
  RtAudioFormat rtaudio_format;
  pa_sample_format_t pa_format;
};

static const rtaudio_pa_format_mapping_t supported_sampleformats[] = {
  {RTAUDIO_SINT16, PA_SAMPLE_S16LE},
  {RTAUDIO_SINT24, PA_SAMPLE_S24_32LE},
  {RTAUDIO_SINT32, PA_SAMPLE_S32LE},
  {RTAUDIO_FLOAT32, PA_SAMPLE_FLOAT32LE},
  {0, PA_SAMPLE_INVALID}};

// A stream with a connection of its own, whose functions wait until they are
// done, like those of the simple API of PulseAudio. That API does not say
// which frame its latency belongs to.
class PulseStream {
public:
  // NULL if the server refuses the stream.
  static PulseStream *open( pa_context_flags_t contextFlags, const char *name, pa_stream_direction_t direction, const char *device,
                            const char *streamName, const pa_sample_spec &spec, const pa_buffer_attr *attributes )
  {
    PulseStream *stream = new PulseStream( spec );
    if ( stream->connect( contextFlags, name, direction, device, streamName, attributes ) ) return stream;
    delete stream;
    return NULL;
  }

  ~PulseStream()
  {
    // Nothing else touches the rest once the thread has ended.
    if ( loop_ ) pa_threaded_mainloop_stop( loop_ );
    if ( stream_ ) {
      pa_stream_disconnect( stream_ );
      pa_stream_unref( stream_ );
    }
    if ( context_ ) {
      pa_context_disconnect( context_ );
      pa_context_unref( context_ );
    }
    if ( loop_ ) pa_threaded_mainloop_free( loop_ );
  }

  // The functions return 0, or a negative value and the error.
  int write( const void *data, size_t bytes, int *error )
  {
    Lock lock( loop_ );
    drained_ = false;
    const char *from = (const char *) data;
    while ( bytes > 0 ) {
      size_t space = 0;
      while ( isGood( error ) && ( space = pa_stream_writable_size( stream_ ) ) == 0 ) pa_threaded_mainloop_wait( loop_ );
      if ( !isGood( error ) || space == (size_t) -1 ) return failed( error );
      if ( space > bytes ) space = bytes;
      if ( pa_stream_write( stream_, from, space, NULL, 0, PA_SEEK_RELATIVE ) < 0 ) return failed( error );
      from += space;
      bytes -= space;
      if ( flushed_ && ( filled_ += space ) >= pa_stream_get_buffer_attr( stream_ )->prebuf ) {
        // The answer comes from after the start of the new sound.
        pa_operation *operation = pa_stream_update_timing_info( stream_, restarted, this );
        if ( operation ) pa_operation_unref( operation );
        filled_ = 0;
      }
    }
    return 0;
  }

  // Without a call for a longer time, the oldest sound is lost.
  int read( void *data, size_t bytes, int *error )
  {
    Lock lock( loop_ );
    char *to = (char *) data;
    for ( bool first = true; bytes > 0; first = false ) {
      while ( isGood( error ) && kept_ == 0 ) pa_threaded_mainloop_wait( loop_ );
      if ( !isGood( error ) ) return -1;
      if ( first ) firstByte_ = received_ - (long long) kept_;
      const size_t place = (size_t) ( ( received_ - (long long) kept_ ) % (long long) ring_.size() );
      const size_t count = std::min( bytes, std::min( kept_, ring_.size() - place ) );
      memcpy( to, &ring_[place], count );
      to += count;
      bytes -= count;
      kept_ -= count;
    }
    return 0;
  }

  // True once after each gap: some input was lost, or the output came too late.
  bool gap( void )
  {
    Lock lock( loop_ );
    const bool result = gap_;
    gap_ = false;
    return result;
  }

  int drain( int *error )
  {
    {
      Lock lock( loop_ );
      drained_ = true;
      begun_ = false;
      const pa_timing_info *info = pa_stream_get_timing_info( stream_ );
      if ( info && !info->write_index_corrupt ) end_ = info->write_index;
    }
    return finish( pa_stream_drain, error );
  }
  int flush( int *error )
  {
    {
      Lock lock( loop_ );
      flushed_ = true;
    }
    const int result = finish( pa_stream_flush, error );
    // The server says for a moment that the stream goes on. But it waits
    // until its buffer is filled again, if it does not get that in time.
    // An earlier question for the time is answered by now.
    Lock lock( loop_ );
    flushed_ = true;
    filled_ = 0;
    return result;
  }

  // The time when the next frame that is written is played, or when the
  // first one of the last read() was recorded, or 0 if the server gives none.
  // The library also has pa_stream_get_latency(), but it makes the values
  // smooth, and that takes seconds after each change. The server says which
  // frame is where at one moment, and the frames between follow from the
  // sample rate.
  unsigned long long time( void )
  {
    Lock lock( loop_ );
    if ( !isGood( NULL ) || pa_stream_is_suspended( stream_ ) == 1 ) return 0;
    const pa_timing_info *info = pa_stream_get_timing_info( stream_ );
    if ( !info || info->read_index_corrupt || info->write_index_corrupt ) return 0;
    // Before the start and after an underrun, nobody knows when it is played.
    if ( direction_ == PA_STREAM_PLAYBACK && ( flushed_ || !informed_ || !info->playing ) ) return 0;

    // The moment is given by the clock of the day, which can be set. The
    // library asks the server at least every 1.5 s.
    struct timeval day;
    unsigned long long before, after;
    int tries = 0;
    do { // again if something else ran in between
      before = steadyNanoseconds();
      gettimeofday( &day, NULL );
      after = steadyNanoseconds();
    } while ( after - before > 20000 && ++tries < 4 );
    const double age = 1e9 * ( (double) day.tv_sec - (double) info->timestamp.tv_sec ) + 1e3 * ( (double) day.tv_usec - (double) info->timestamp.tv_usec );
    if ( age < -1e6 || age > 5e9 ) return 0;

    double nanoseconds = -age;
    const double perByte = 1e9 / (double) pa_bytes_per_second( &spec_ );
    if ( direction_ == PA_STREAM_PLAYBACK )
      nanoseconds += 1e3 * (double) info->sink_usec + (double) ( info->write_index - info->read_index ) * perByte;
    else // the sink is that of a monitor, which gives the sound before it is played
      nanoseconds += 1e3 * ( (double) info->sink_usec - (double) info->source_usec )
        - (double) ( info->write_index - info->read_index + received_ - firstByte_ ) * perByte;
    return before + ( after - before ) / 2 + (unsigned long long) (long long) nanoseconds;
  }

private:
  struct Lock {
    pa_threaded_mainloop *loop;
    explicit Lock( pa_threaded_mainloop *object ) : loop( object ) { pa_threaded_mainloop_lock( loop ); }
    ~Lock() { pa_threaded_mainloop_unlock( loop ); }
  };

  explicit PulseStream( const pa_sample_spec &spec )
    : loop_( NULL ), context_( NULL ), stream_( NULL ), spec_( spec ), direction_( PA_STREAM_NODIRECTION ),
      informed_( false ), flushed_( false ), drained_( false ), begun_( true ), end_( 0 ), gap_( false ), filled_( 0 ), done_( 0 ), kept_( 0 ), received_( 0 ), firstByte_( 0 ) {}
  PulseStream( const PulseStream & );
  PulseStream &operator=( const PulseStream & );

  bool connect( pa_context_flags_t contextFlags, const char *name, pa_stream_direction_t direction, const char *device,
                const char *streamName, const pa_buffer_attr *attributes )
  {
    direction_ = direction;
    if ( !( loop_ = pa_threaded_mainloop_new() ) ) return false;
    if ( !( context_ = pa_context_new( pa_threaded_mainloop_get_api( loop_ ), name ) ) ) return false;
    pa_context_set_state_callback( context_, contextChanged, this );
    if ( pa_context_connect( context_, NULL, contextFlags, NULL ) < 0 ) return false;

    Lock lock( loop_ );
    if ( pa_threaded_mainloop_start( loop_ ) < 0 ) return false;
    while ( pa_context_get_state( context_ ) != PA_CONTEXT_READY ) {
      if ( !PA_CONTEXT_IS_GOOD( pa_context_get_state( context_ ) ) ) return false;
      pa_threaded_mainloop_wait( loop_ );
    }

    if ( !( stream_ = pa_stream_new( context_, streamName, &spec_, NULL ) ) ) return false;
    pa_stream_set_state_callback( stream_, streamChanged, this );
    pa_stream_set_write_callback( stream_, ready, this );
    pa_stream_set_underflow_callback( stream_, stopped, this );
    pa_stream_set_started_callback( stream_, started, this );
    pa_stream_set_latency_update_callback( stream_, informed, this );
    const pa_stream_flags_t flags = (pa_stream_flags_t) ( PA_STREAM_ADJUST_LATENCY | PA_STREAM_AUTO_TIMING_UPDATE );
    if ( ( direction == PA_STREAM_PLAYBACK ? pa_stream_connect_playback( stream_, device, attributes, flags, NULL, NULL )
                                           : pa_stream_connect_record( stream_, device, attributes, flags ) ) < 0 ) return false;
    while ( pa_stream_get_state( stream_ ) != PA_STREAM_READY ) {
      if ( !PA_STREAM_IS_GOOD( pa_stream_get_state( stream_ ) ) ) return false;
      pa_threaded_mainloop_wait( loop_ );
    }
    if ( direction == PA_STREAM_RECORD ) {
      // The server can send larger blocks than it was asked for.
      const size_t frame = pa_frame_size( &spec_ );
      const size_t bytes = std::max( (size_t) attributes->maxlength, 2 * (size_t) pa_stream_get_buffer_attr( stream_ )->fragsize );
      ring_.resize( ( bytes / frame + 1 ) * frame );
      pa_stream_set_read_callback( stream_, arrived, this );
      take(); // what came until now
    }
    return true;
  }

  bool isGood( int *error )
  {
    const pa_context_state_t context = pa_context_get_state( context_ );
    const pa_stream_state_t stream = pa_stream_get_state( stream_ );
    if ( PA_CONTEXT_IS_GOOD( context ) && PA_STREAM_IS_GOOD( stream ) ) return true;
    if ( error ) *error = context == PA_CONTEXT_FAILED || stream == PA_STREAM_FAILED ? pa_context_errno( context_ ) : (int) PA_ERR_BADSTATE;
    return false;
  }

  int failed( int *error )
  {
    if ( isGood( error ) && error ) *error = pa_context_errno( context_ );
    return -1;
  }

  // On the thread of the library. It takes each block at once, because the
  // library throws away what does not fit into its own queue, and does not
  // say so. The time of all that follows would then be wrong.
  void take( void )
  {
    const void *data;
    size_t length;
    while ( pa_stream_peek( stream_, &data, &length ) == 0 && length > 0 ) {
      const char *from = (const char *) data; // NULL for a hole
      for ( size_t done = 0; done < length; ) {
        const size_t place = (size_t) ( received_ % (long long) ring_.size() );
        const size_t count = std::min( length - done, ring_.size() - place );
        if ( from ) memcpy( &ring_[place], from + done, count );
        else memset( &ring_[place], 0, count );
        done += count;
        received_ += (long long) count;
        if ( kept_ + count > ring_.size() ) gap_ = true;
        kept_ = std::min( kept_ + count, ring_.size() );
      }
      pa_stream_drop( stream_ );
    }
    signal();
  }

  int finish( pa_operation *( *function )( pa_stream *, pa_stream_success_cb_t, void * ), int *error )
  {
    Lock lock( loop_ );
    done_ = 0;
    pa_operation *operation = isGood( error ) ? function( stream_, succeeded, this ) : NULL;
    if ( !operation ) return failed( error );
    while ( pa_operation_get_state( operation ) == PA_OPERATION_RUNNING && isGood( error ) ) pa_threaded_mainloop_wait( loop_ );
    pa_operation_unref( operation );
    return isGood( error ) && done_ ? 0 : failed( error );
  }

  void signal( void ) { pa_threaded_mainloop_signal( loop_, 0 ); }
  static void contextChanged( pa_context *, void *self ) { static_cast<PulseStream *>( self )->signal(); }
  static void streamChanged( pa_stream *, void *self ) { static_cast<PulseStream *>( self )->signal(); }
  static void ready( pa_stream *, size_t, void *self ) { static_cast<PulseStream *>( self )->signal(); }
  static void arrived( pa_stream *, size_t, void *self ) { static_cast<PulseStream *>( self )->take(); }
  static void stopped( pa_stream *, void *self )
  {
    PulseStream *stream = static_cast<PulseStream *>( self );
    stream->informed_ = false;
    // The end of the sound before the last stop is not a gap. PipeWire tells it
    // a little after that, perhaps when the next sound is written already, and
    // counts up to one of its blocks more than there was. It says when the next
    // sound begins, but only if it was empty before.
    if ( stream->flushed_ || stream->drained_ ) return;
    const pa_buffer_attr *attributes = pa_stream_get_buffer_attr( stream->stream_ );
    if ( stream->begun_ || !attributes || pa_stream_get_underflow_index( stream->stream_ ) > stream->end_ + (int64_t) attributes->tlength ) stream->gap_ = true;
  }
  static void started( pa_stream *, void *self ) { static_cast<PulseStream *>( self )->begun_ = true; }
  static void informed( pa_stream *, void *self ) { static_cast<PulseStream *>( self )->informed_ = true; }
  static void restarted( pa_stream *, int success, void *self )
  {
    if ( success ) static_cast<PulseStream *>( self )->flushed_ = false;
  }
  static void succeeded( pa_stream *, int success, void *self )
  {
    static_cast<PulseStream *>( self )->done_ = success;
    static_cast<PulseStream *>( self )->informed_ = false; // the server does not always say that the stream has run empty
    static_cast<PulseStream *>( self )->signal();
  }

  pa_threaded_mainloop *loop_;
  pa_context *context_;
  pa_stream *stream_;
  pa_sample_spec spec_;
  pa_stream_direction_t direction_;
  bool informed_;          // the timing info is newer than the last stop
  bool flushed_;           // it may be from before the start that follows a flush
  bool drained_;           // nothing was written since then
  bool begun_;             // the server has said that it plays, since then
  int64_t end_;            // place of the last byte before that, as the server counts
  bool gap_;               // since the last call of gap()
  size_t filled_;          // bytes written since the flush
  int done_;
  std::vector<char> ring_; // the input that read() has not given yet
  size_t kept_;            // its bytes
  long long received_;     // bytes from the server so far, also those that were lost
  long long firstByte_;    // number of the first byte of the last read()
};

struct PulseAudioHandle {
  PulseStream *s_play;
  PulseStream *s_rec;
  bool inputRead; // the user buffer has the input of the last read
  pthread_t thread;
  pthread_cond_t runnable_cv;
  bool runnable;
  PulseAudioHandle() : s_play(0), s_rec(0), inputRead(false), runnable(false) { }
};

// The following 3 functions are called by the device probing
// system. This first one gets overall system information.
static void rt_pa_set_server_info( pa_context *context, const pa_server_info *info, void *userdata )
{
  (void)context;
  pa_sample_spec ss;

  PaDeviceProbeInfo *paProbeInfo = static_cast<PaDeviceProbeInfo *>( userdata );
  if (!info) {
    paProbeInfo->paMainLoopApi->quit( paProbeInfo->paMainLoopApi, 1 );
    return;
  }

  ss = info->sample_spec;
  paProbeInfo->defaultRate = ss.rate;
  // The server gives none when it has no device.
  if ( info->default_sink_name ) paProbeInfo->defaultSinkName = info->default_sink_name;
  if ( info->default_source_name ) paProbeInfo->defaultSourceName = info->default_source_name;
}

// Takes what a sink and a source have in common.
template <typename Info> static PaDevice rt_pa_device( const Info *i, bool monitor )
{
  // The server does not have to give a description.  The property of the same
  // name can be the one of the whole card with PipeWire.
  const PaDevice device = { i->name, i->description ? i->description : i->name, i->card, monitor, i->sample_spec.channels, i->sample_spec.rate };
  return device;
}

// A stream asks for a name. With PipeWire two of them can have the same one,
// and only the first can be reached.
static void rt_pa_add( std::vector<PaDevice> &devices, const PaDevice &device )
{
  for ( size_t n=0; n<devices.size(); n++ )
    if ( devices[n].name == device.name ) return;
  devices.push_back( device );
}

// Used to get output device information.
static void rt_pa_set_sink_info( pa_context * /*c*/, const pa_sink_info *i,
                                 int eol, void *userdata )
{
  PaDeviceProbeInfo *paProbeInfo = static_cast<PaDeviceProbeInfo *>( userdata );
  if ( eol < 0 ) paProbeInfo->paMainLoopApi->quit( paProbeInfo->paMainLoopApi, 1 ); // the list is not complete
  if ( eol ) return;
  rt_pa_add( paProbeInfo->sinks, rt_pa_device( i, false ) );
}

// Used to get input device information.
static void rt_pa_set_source_info_and_quit( pa_context * /*c*/, const pa_source_info *i,
                                            int eol, void *userdata )
{
  PaDeviceProbeInfo *paProbeInfo = static_cast<PaDeviceProbeInfo *>( userdata );
  if ( eol ) {
    paProbeInfo->paMainLoopApi->quit( paProbeInfo->paMainLoopApi, eol < 0 ? 1 : 0 );
    return;
  }
  rt_pa_add( paProbeInfo->sources, rt_pa_device( i, i->monitor_of_sink != PA_INVALID_INDEX ) );
}

static bool rt_pa_is_same_device( const PaDevice &sink, const PaDevice &source )
{
  return !source.monitor && sink.description == source.description && sink.card == source.card;
}

// Finds the sink that is one device with a source: they have the same
// description, and belong to the same card. If more than one fits, nobody knows
// which of them it is. Returns the number of sinks if there is none.
static size_t rt_pa_find_sink( const std::vector<PaDevice> &sinks, const std::vector<PaDevice> &sources, const PaDevice &source )
{
  size_t found = sinks.size(), fits = 0;
  for ( size_t n=0; n<sinks.size(); n++ ) {
    if ( !rt_pa_is_same_device( sinks[n], source ) ) continue;
    found = n;
    fits++;
  }
  if ( fits != 1 ) return sinks.size();
  for ( size_t n=0; n<sources.size(); n++ )
    if ( rt_pa_is_same_device( sinks[found], sources[n] ) ) fits++;
  return fits == 2 ? found : sinks.size();
}

// The context keeps an operation until it is done. We do not need it. Returns
// false if there is none, because the connection has just ended.
static bool rt_pa_release( pa_operation *operation )
{
  if ( operation ) pa_operation_unref( operation );
  return operation != NULL;
}

// This is the initial function that is called when the callback is
// set. This one then calls the functions above.
static void rt_pa_context_state_callback( pa_context *context, void *userdata )
{
  PaDeviceProbeInfo *paProbeInfo = static_cast<PaDeviceProbeInfo *>( userdata );
  auto state = pa_context_get_state(context);
  switch (state) {
    case PA_CONTEXT_CONNECTING:
    case PA_CONTEXT_AUTHORIZING:
    case PA_CONTEXT_SETTING_NAME:
      break;

    case PA_CONTEXT_READY:
      if ( !rt_pa_release( pa_context_get_server_info( context, rt_pa_set_server_info, userdata ) ) || // server info
           !rt_pa_release( pa_context_get_sink_info_list( context, rt_pa_set_sink_info, userdata ) ) || // output info ... needs to be before input
           !rt_pa_release( pa_context_get_source_info_list( context, rt_pa_set_source_info_and_quit, userdata ) ) ) // input info
        paProbeInfo->paMainLoopApi->quit( paProbeInfo->paMainLoopApi, 1 );
      break;

    case PA_CONTEXT_TERMINATED:
      paProbeInfo->paMainLoopApi->quit( paProbeInfo->paMainLoopApi, 0 );
      break;

    case PA_CONTEXT_FAILED:
    default:
      paProbeInfo->paMainLoopApi->quit( paProbeInfo->paMainLoopApi, 1 );
  }
}

// The server moves the stream of a device that is gone to another device
// and tells that stream nothing.  This connection of its own gets the
// notice that the device was removed.  Its functions run on the thread of
// its main loop, which closeStream() stops.
struct RtApiPulse::DeviceWatch {
  pa_threaded_mainloop *loop;
  pa_context *context;
  bool ready;
  std::string name[2];   // of the sink and of the source; empty if not used
  uint32_t index[2];     // PA_INVALID_INDEX until the server has given it
  std::shared_ptr<StreamGuard> guard;
  unsigned long stream;

  DeviceWatch() : loop( 0 ), context( 0 ), ready( false ), stream( 0 )
  {
    index[0] = index[1] = PA_INVALID_INDEX;
  }

  void lost( void ) { RtApi::reportLostDevice( guard, stream ); }

  void query( int mode )
  {
    if ( name[mode].empty() ) return;
    pa_operation *operation = mode == OUTPUT ?
      pa_context_get_sink_info_by_name( context, name[mode].c_str(), sinkInfo, this ) :
      pa_context_get_source_info_by_name( context, name[mode].c_str(), sourceInfo, this );
    if ( operation ) pa_operation_unref( operation );
  }

  void setIndex( int mode, bool found, uint32_t value, int eol )
  {
    if ( found ) index[mode] = value;
    // The stream was opened on it, so it was there a moment ago.
    else if ( eol < 0 && pa_context_errno( context ) == PA_ERR_NOENTITY ) lost();
  }

  static void sinkInfo( pa_context *, const pa_sink_info *info, int eol, void *data )
  {
    static_cast<DeviceWatch *>( data )->setIndex( OUTPUT, info != 0, info ? info->index : 0, eol );
  }

  static void sourceInfo( pa_context *, const pa_source_info *info, int eol, void *data )
  {
    static_cast<DeviceWatch *>( data )->setIndex( INPUT, info != 0, info ? info->index : 0, eol );
  }

  static void changed( pa_context *, pa_subscription_event_type_t event, uint32_t which, void *data )
  {
    if ( ( event & PA_SUBSCRIPTION_EVENT_TYPE_MASK ) != PA_SUBSCRIPTION_EVENT_REMOVE ) return;
    DeviceWatch *watch = static_cast<DeviceWatch *>( data );
    const unsigned int facility = event & PA_SUBSCRIPTION_EVENT_FACILITY_MASK;
    if ( ( facility == PA_SUBSCRIPTION_EVENT_SINK && which == watch->index[OUTPUT] ) ||
         ( facility == PA_SUBSCRIPTION_EVENT_SOURCE && which == watch->index[INPUT] ) )
      watch->lost();
  }

  static void stateChanged( pa_context *context, void *data )
  {
    DeviceWatch *watch = static_cast<DeviceWatch *>( data );
    const pa_context_state_t state = pa_context_get_state( context );
    if ( state == PA_CONTEXT_READY ) {
      watch->ready = true;
      // Subscribe first, so that no removal can fall between the two.
      pa_context_set_subscribe_callback( context, changed, watch );
      pa_operation *operation = pa_context_subscribe( context,
        (pa_subscription_mask_t) ( PA_SUBSCRIPTION_MASK_SINK | PA_SUBSCRIPTION_MASK_SOURCE ), NULL, NULL );
      if ( operation ) pa_operation_unref( operation );
      watch->query( OUTPUT );
      watch->query( INPUT );
    }
    else if ( watch->ready && !PA_CONTEXT_IS_GOOD( state ) )
      watch->lost(); // the server is gone, and the stream with it
  }
};

void RtApiPulse::watchDevice( StreamMode mode, const char *name )
{
  if ( !name ) return;
  if ( !watch_ ) {
    watch_ = new DeviceWatch;
    watch_->guard = guard_;
    watch_->stream = guard_->stream;
    watch_->name[mode] = name;
    watch_->loop = pa_threaded_mainloop_new();
    if ( watch_->loop )
      watch_->context = pa_context_new( pa_threaded_mainloop_get_api( watch_->loop ), "RtAudio" );
    if ( watch_->context ) {
      pa_context_set_state_callback( watch_->context, DeviceWatch::stateChanged, watch_ );
      if ( pa_context_connect( watch_->context, NULL, PA_CONTEXT_NOAUTOSPAWN, NULL ) >= 0 &&
           pa_threaded_mainloop_start( watch_->loop ) >= 0 )
        return;
    }
    stopWatching();
    errorText_ = "RtApiPulse::probeDeviceOpen: unable to watch the device, its removal may not be reported.";
    error( RTAUDIO_WARNING );
    return;
  }

  pa_threaded_mainloop_lock( watch_->loop );
  watch_->name[mode] = name;
  if ( watch_->ready && PA_CONTEXT_IS_GOOD( pa_context_get_state( watch_->context ) ) ) watch_->query( mode );
  pa_threaded_mainloop_unlock( watch_->loop );
}

void RtApiPulse::stopWatching( void )
{
  if ( !watch_ ) return;
  // Nothing else touches the context once the thread has ended.
  if ( watch_->loop ) pa_threaded_mainloop_stop( watch_->loop );
  if ( watch_->context ) {
    pa_context_set_state_callback( watch_->context, NULL, NULL );
    pa_context_set_subscribe_callback( watch_->context, NULL, NULL );
    pa_context_disconnect( watch_->context );
    pa_context_unref( watch_->context );
  }
  if ( watch_->loop ) pa_threaded_mainloop_free( watch_->loop );
  delete watch_;
  watch_ = nullptr;
}

// True if the stream was killed, because its device is gone and there is
// no other one to move it to, or if the server is gone.
static bool pulseStreamIsLost( int paError )
{
  return paError == PA_ERR_KILLED || paError == PA_ERR_CONNECTIONTERMINATED;
}

RtApiPulse::~RtApiPulse()
{
  detachGuard();
  if ( stream_.state != STREAM_CLOSED )
    closeStream();
}

// Makes the list from what the server has given. A device that was there
// before keeps its ID.
void RtApiPulse :: updateDevices( const PaDeviceProbeInfo &probed )
{
  std::vector< PaDeviceInfo > paDevices;
  std::vector< RtAudio::DeviceInfo > devices;
  RtAudio::DeviceInfo common;
  for ( const unsigned int *sr = SUPPORTED_SAMPLERATES; *sr; ++sr )
    common.sampleRates.push_back( *sr );
  for ( const rtaudio_pa_format_mapping_t *fm = supported_sampleformats; fm->rtaudio_format; ++fm )
    common.nativeFormats |= fm->rtaudio_format;

  for ( const PaDevice &sink : probed.sinks ) {
    RtAudio::DeviceInfo info = common;
    info.name = sink.description;
    info.uid = sink.name;
    info.outputChannels = sink.channels;
    info.preferredSampleRate = sink.rate;
    info.isDefaultOutput = probed.defaultSinkName == sink.name;
    devices.push_back( info );
    PaDeviceInfo painfo;
    painfo.sinkName = sink.name;
    paDevices.push_back( painfo );
  }

  for ( const PaDevice &source : probed.sources ) {
    size_t n = rt_pa_find_sink( probed.sinks, probed.sources, source );
    if ( n == probed.sinks.size() ) { // a device without output
      n = devices.size();
      devices.push_back( common );
      devices[n].name = source.description;
      devices[n].uid = source.name;
      devices[n].preferredSampleRate = source.rate;
      paDevices.push_back( PaDeviceInfo() );
    }
    RtAudio::DeviceInfo &info = devices[n];
    info.inputChannels = source.channels;
    info.duplexChannels = std::min( info.inputChannels, info.outputChannels );
    info.isDefaultInput = probed.defaultSourceName == source.name;
    paDevices[n].sourceName = source.name;
  }

  // Look for the outputs first: a device can get or lose one of its directions.
  std::vector<bool> used( deviceList_.size(), false );
  std::string PaDeviceInfo::*const names[] = { &PaDeviceInfo::sinkName, &PaDeviceInfo::sourceName };
  for ( std::string PaDeviceInfo::*name : names ) {
    for ( size_t n=0; n<devices.size(); n++ ) {
      for ( size_t m=0; m<deviceList_.size() && devices[n].ID == 0; m++ ) {
        if ( used[m] || ( paDevices[n].*name ).empty() || paDeviceList_[m].*name != paDevices[n].*name ) continue;
        devices[n].ID = deviceList_[m].ID;
        used[m] = true;
      }
    }
  }
  for ( RtAudio::DeviceInfo &info : devices )
    if ( info.ID == 0 ) info.ID = currentDeviceId_++;

  deviceList_.swap( devices );
  paDeviceList_.swap( paDevices );
}

void RtApiPulse :: probeDevices( void )
{
  // See list of required functionality in RtApi::probeDevices().
  
  pa_mainloop *ml = NULL;
  pa_context *context = NULL;
  char *server = NULL;
  int ret = 1;
  PaDeviceProbeInfo paProbeInfo;
  // Without a server there are no devices, also not those from before.
  const auto failed = [this]() {
    deviceList_.clear();
    paDeviceList_.clear();
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
  };

  if (!(ml = pa_mainloop_new())) {
    errorStream_ << "RtApiPulse::probeDevices: pa_mainloop_new() failed.";
    failed();
    goto quit;
  }

  paProbeInfo.paMainLoopApi = pa_mainloop_get_api( ml );

  if (!(context = pa_context_new_with_proplist( paProbeInfo.paMainLoopApi, NULL, NULL ))) {
    errorStream_ << "RtApiPulse::probeDevices: pa_context_new() failed.";
    failed();
    goto quit;
  }

  pa_context_set_state_callback( context, rt_pa_context_state_callback, &paProbeInfo );
  
  if (pa_context_connect( context, server, connectFlags_, NULL ) < 0) {
    errorStream_ << "RtApiPulse::probeDevices: pa_context_connect() failed: "
      << pa_strerror(pa_context_errno(context));
    failed();
    goto quit;
  }

  if (pa_mainloop_run( ml, &ret ) < 0) {
    errorStream_ << "RtApiPulse::probeDevices: pa_mainloop_run() failed.";
    failed();
    goto quit;
  }

  if (ret != 0) {
    errorStream_ << "RtApiPulse::probeDevices: could not get server info.";
    failed();
    goto quit;
  }

  updateDevices( paProbeInfo );

quit:
  if (context)
    pa_context_unref(context);

  if (ml)
    pa_mainloop_free(ml);

  pa_xfree(server);
}

static void *pulseaudio_callback( void * user )
{
  CallbackInfo *cbi = static_cast<CallbackInfo *>( user );
  RtApiPulse *context = static_cast<RtApiPulse *>( cbi->object );
  RunningFlag *isRunning = &cbi->isRunning;
  
#ifdef SCHED_RR // Undefined with some OSes (e.g. NetBSD 1.6.x with GNU Pthread)
  if (cbi->doRealtime) {
    std::cerr << "RtAudio pulse: " << 
             (sched_getscheduler(0) == SCHED_RR ? "" : "_NOT_ ") << 
             "running realtime scheduling" << std::endl;
  }
#endif
  
  while ( *isRunning ) {
    pthread_testcancel();
    context->callbackEvent();
  }

  pthread_exit( NULL );
}

bool RtApiPulse::probeDeviceOpen( unsigned int deviceId, StreamMode mode,
                                  unsigned int channels, unsigned int firstChannel,
                                  unsigned int sampleRate, RtAudioFormat format,
                                  unsigned int *bufferSize, RtAudio::StreamOptions *options )
{
  PulseAudioHandle *pah = static_cast<PulseAudioHandle *>( stream_.apiHandle ); // of the first half of a duplex stream
  unsigned long bufferBytes = 0;
  pa_sample_spec ss;

  int deviceIdx = -1;
  for ( unsigned int m=0; m<deviceList_.size(); m++ ) {
    if ( deviceList_[m].ID == deviceId ) {
      deviceIdx = m;
      break;
    }
  }

  if ( deviceIdx < 0 ) return false;

  if ( firstChannel != 0 ) {
    errorText_ = "PulseAudio does not support channel offset mapping.";
    return false;
  }

  // These may be NULL for default devices but we already have the names.
  const char *dev_input = NULL;
  const char *dev_output = NULL;
  if ( !paDeviceList_[deviceIdx].sourceName.empty() )
    dev_input = paDeviceList_[deviceIdx].sourceName.c_str();
  if ( !paDeviceList_[deviceIdx].sinkName.empty() )
    dev_output = paDeviceList_[deviceIdx].sinkName.c_str();

  if ( mode==INPUT && deviceList_[deviceIdx].inputChannels < channels ) {
    errorText_ = "PulseAudio device does not support requested input channel count.";
    return false;
  }
  if ( mode==OUTPUT && deviceList_[deviceIdx].outputChannels < channels ) {
    errorText_ = "PulseAudio device does not support requested output channel count.";
    return false;
  }

  ss.channels = channels;

  bool sr_found = false;
  for ( const unsigned int *sr = SUPPORTED_SAMPLERATES; *sr; ++sr ) {
    if ( sampleRate == *sr ) {
      sr_found = true;
      stream_.sampleRate = sampleRate;
      ss.rate = sampleRate;
      break;
    }
  }
  if ( !sr_found ) {
    stream_.sampleRate = sampleRate;
    ss.rate = sampleRate;
  }

  bool sf_found = 0;
  for ( const rtaudio_pa_format_mapping_t *sf = supported_sampleformats;
        sf->rtaudio_format && sf->pa_format != PA_SAMPLE_INVALID; ++sf ) {
    if ( format == sf->rtaudio_format ) {
      sf_found = true;
      stream_.userFormat = sf->rtaudio_format;
      stream_.deviceFormat[mode] = stream_.userFormat;
      ss.format = sf->pa_format;
      break;
    }
  }
  if ( !sf_found ) { // Use internal data format conversion.
    stream_.userFormat = format;
    stream_.deviceFormat[mode] = RTAUDIO_FLOAT32;
    ss.format = PA_SAMPLE_FLOAT32LE;
  }

  // Set other stream parameters.
  if ( options && options->flags & RTAUDIO_NONINTERLEAVED ) stream_.userInterleaved = false;
  else stream_.userInterleaved = true;
  stream_.deviceInterleaved[mode] = true;
  stream_.nBuffers = options ? options->numberOfBuffers : 1;
  stream_.doByteSwap[mode] = false;
  stream_.nUserChannels[mode] = channels;
  stream_.nDeviceChannels[mode] = channels + firstChannel;
  stream_.channelOffset[mode] = 0;
  std::string streamName = "RtAudio";

  // Set flags for buffer conversion.
  stream_.doConvertBuffer[mode] = false;
  if ( stream_.userFormat != stream_.deviceFormat[mode] )
    stream_.doConvertBuffer[mode] = true;
  if ( stream_.nUserChannels[mode] < stream_.nDeviceChannels[mode] )
    stream_.doConvertBuffer[mode] = true;
  if ( stream_.userInterleaved != stream_.deviceInterleaved[mode] )
    stream_.doConvertBuffer[mode] = true;

  // Allocate necessary internal buffers.
  bufferBytes = stream_.nUserChannels[mode] * *bufferSize * formatBytes( stream_.userFormat );
  stream_.userBuffer[mode] = (char *) calloc( bufferBytes, 1 );
  if ( stream_.userBuffer[mode] == NULL ) {
    errorText_ = "RtApiPulse::probeDeviceOpen: error allocating user buffer memory.";
    goto error;
  }
  stream_.bufferSize = *bufferSize;

  if ( stream_.doConvertBuffer[mode] ) {

    bool makeBuffer = true;
    bufferBytes = stream_.nDeviceChannels[mode] * formatBytes( stream_.deviceFormat[mode] );
    if ( mode == INPUT ) {
      if ( stream_.mode == OUTPUT && stream_.deviceBuffer ) {
        unsigned long bytesOut = stream_.nDeviceChannels[0] * formatBytes( stream_.deviceFormat[0] );
        if ( bufferBytes <= bytesOut ) makeBuffer = false;
      }
    }

    if ( makeBuffer ) {
      bufferBytes *= *bufferSize;
      if ( stream_.deviceBuffer ) free( stream_.deviceBuffer );
      stream_.deviceBuffer = (char *) calloc( bufferBytes, 1 );
      if ( stream_.deviceBuffer == NULL ) {
        errorText_ = "RtApiPulse::probeDeviceOpen: error allocating device buffer memory.";
        goto error;
      }
    }
  }

  stream_.deviceId[mode] = deviceIdx;

  // Setup the buffer conversion information structure.
  if ( stream_.doConvertBuffer[mode] ) setConvertInfo( mode, firstChannel );

  if ( !stream_.apiHandle ) {
    PulseAudioHandle *pah2 = new PulseAudioHandle;
    if ( pthread_cond_init( &pah2->runnable_cv, NULL ) != 0 ) {
      delete pah2;
      errorText_ = "RtApiPulse::probeDeviceOpen: error creating condition variable.";
      goto error;
    }
    stream_.apiHandle = pah2;
  }
  pah = static_cast<PulseAudioHandle *>( stream_.apiHandle );

  if ( options && !options->streamName.empty() ) streamName = options->streamName;
  switch ( mode ) {
    pa_buffer_attr buffer_attr;
  case INPUT:
    buffer_attr.fragsize = bufferBytes;
    if ( options && options->numberOfBuffers > 0 )
      buffer_attr.maxlength = bufferBytes * (options->numberOfBuffers + 1);
    else
      buffer_attr.maxlength = bufferBytes * 4;

    pah->s_rec = PulseStream::open( connectFlags_, streamName.c_str(), PA_STREAM_RECORD, dev_input, "Record", ss, &buffer_attr );
    if ( !pah->s_rec ) {
      errorText_ = "RtApiPulse::probeDeviceOpen: error connecting input to PulseAudio server.";
      goto error;
    }
    watchDevice( INPUT, dev_input );
    break;
  case OUTPUT: {
    pa_buffer_attr * attr_ptr;

    if ( options && options->numberOfBuffers > 0 ) {
      // pa_buffer_attr::fragsize is recording-only.
      // Hopefully PortAudio won't access uninitialized fields.
      buffer_attr.maxlength = bufferBytes * options->numberOfBuffers;
      buffer_attr.minreq = -1;
      buffer_attr.prebuf = -1;
      buffer_attr.tlength = -1;
      attr_ptr = &buffer_attr;
    } else {
      attr_ptr = nullptr;
    }

    pah->s_play = PulseStream::open( connectFlags_, streamName.c_str(), PA_STREAM_PLAYBACK, dev_output, "Playback", ss, attr_ptr );
    if ( !pah->s_play ) {
      errorText_ = "RtApiPulse::probeDeviceOpen: error connecting output to PulseAudio server.";
      goto error;
    }
    watchDevice( OUTPUT, dev_output );
    break;
  }
  case DUPLEX:
    /* Note: We could add DUPLEX by synchronizing multiple streams,
       with functions of the library that PulseStream does not use yet:
       https://freedesktop.org/software/pulseaudio/doxygen/streams.html#sync_streams */
    errorText_ = "RtApiPulse::probeDeviceOpen: duplex not supported for PulseAudio.";
    goto error;
  default:
    goto error;
  }

  if ( stream_.mode == UNINITIALIZED )
    stream_.mode = mode;
  else if ( stream_.mode == mode )
    goto error;
  else
    stream_.mode = DUPLEX;

  if ( !stream_.callbackInfo.isRunning ) {
    stream_.callbackInfo.object = this;
    
    stream_.state = STREAM_STOPPED;
    // Set the thread attributes for joinable and realtime scheduling
    // priority (optional).  The higher priority will only take affect
    // if the program is run as root or suid. Note, under Linux
    // processes with CAP_SYS_NICE privilege, a user can change
    // scheduling policy and priority (thus need not be root). See
    // POSIX "capabilities".
    pthread_attr_t attr;
    pthread_attr_init( &attr );
    pthread_attr_setdetachstate( &attr, PTHREAD_CREATE_JOINABLE );
#ifdef SCHED_RR // Undefined with some OSes (e.g. NetBSD 1.6.x with GNU Pthread)
    if ( options && options->flags & RTAUDIO_SCHEDULE_REALTIME ) {
      stream_.callbackInfo.doRealtime = true;
      struct sched_param param;
      int priority = options->priority;
      int min = sched_get_priority_min( SCHED_RR );
      int max = sched_get_priority_max( SCHED_RR );
      if ( priority < min ) priority = min;
      else if ( priority > max ) priority = max;
      param.sched_priority = priority;
      
      // Set the policy BEFORE the priority. Otherwise it fails.
      pthread_attr_setschedpolicy(&attr, SCHED_RR);
      pthread_attr_setscope (&attr, PTHREAD_SCOPE_SYSTEM);
      // This is definitely required. Otherwise it fails.
      pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
      pthread_attr_setschedparam(&attr, &param);
    }
    else
      pthread_attr_setschedpolicy( &attr, SCHED_OTHER );
#else
    pthread_attr_setschedpolicy( &attr, SCHED_OTHER );
#endif

    stream_.callbackInfo.isRunning = true;
    int result = pthread_create( &pah->thread, &attr, pulseaudio_callback, (void *)&stream_.callbackInfo);
    pthread_attr_destroy(&attr);
    if(result != 0) {
      // Failed. Try instead with default attributes.
      result = pthread_create( &pah->thread, NULL, pulseaudio_callback, (void *)&stream_.callbackInfo);
      if(result != 0) {
        stream_.callbackInfo.isRunning = false;
        errorText_ = "RtApiPulse::probeDeviceOpen: error creating thread.";
        goto error;
      }
    }
  }

  return SUCCESS;
 
 error:
  stopWatching();
  if ( pah ) {
    // The callback thread started for the first half of a duplex stream is
    // waiting on runnable_cv: stop and join it before destroying the
    // condition variable (as closeStream does), then free the open streams.
    if ( stream_.callbackInfo.isRunning ) {
      stream_.callbackInfo.isRunning = false;
      MUTEX_LOCK( &stream_.mutex );
      pah->runnable = true;
      pthread_cond_signal( &pah->runnable_cv );
      MUTEX_UNLOCK( &stream_.mutex );
      pthread_join( pah->thread, 0 );
    }
    if ( pah->s_play ) delete pah->s_play;
    if ( pah->s_rec ) delete pah->s_rec;
    pthread_cond_destroy( &pah->runnable_cv );
    delete pah;
    stream_.apiHandle = 0;
  }

  for ( int i=0; i<2; i++ ) {
    if ( stream_.userBuffer[i] ) {
      free( stream_.userBuffer[i] );
      stream_.userBuffer[i] = 0;
    }
  }

  if ( stream_.deviceBuffer ) {
    free( stream_.deviceBuffer );
    stream_.deviceBuffer = 0;
  }

  stream_.state = STREAM_CLOSED;
  return FAILURE;
}

void RtApiPulse::closeStream( void )
{
  if ( guard_->inCallback() ) { // this thread would wait for its own end
    errorText_ = "RtApiPulse::closeStream(): the stream cannot be closed by its own callback.";
    error( RTAUDIO_WARNING );
    return;
  }

  StreamLock lock( guard_ );
  stopWatching();
  PulseAudioHandle *pah = static_cast<PulseAudioHandle *>( stream_.apiHandle );

  stream_.callbackInfo.isRunning = false;
  if ( pah ) {
    MUTEX_LOCK( &stream_.mutex );
    if ( stream_.state == STREAM_STOPPED ) {
      pah->runnable = true;
      pthread_cond_signal( &pah->runnable_cv );
    }
    MUTEX_UNLOCK( &stream_.mutex );

    pthread_join( pah->thread, 0 );
    if ( pah->s_play ) {
      pah->s_play->flush( NULL );
      delete pah->s_play;
    }
    if ( pah->s_rec )
      delete pah->s_rec;

    pthread_cond_destroy( &pah->runnable_cv );
    delete pah;
    stream_.apiHandle = 0;
  }

  if ( stream_.userBuffer[0] ) {
    free( stream_.userBuffer[0] );
    stream_.userBuffer[0] = 0;
  }
  if ( stream_.userBuffer[1] ) {
    free( stream_.userBuffer[1] );
    stream_.userBuffer[1] = 0;
  }

  if ( stream_.deviceBuffer ) {
    free( stream_.deviceBuffer );
    stream_.deviceBuffer = 0;
  }

  clearStreamInfo();
}

// The result of a function that could not control the stream.
RtAudioErrorType RtApiPulse::streamFailed( int paError )
{
  if ( !pulseStreamIsLost( paError ) ) return error( RTAUDIO_SYSTEM_ERROR );
  errorText_.clear();
  reportLostDevice( guard_, guard_->stream );
  return RTAUDIO_DEVICE_DISCONNECT;
}

RtAudio::StreamTimestamps RtApiPulse::getStreamTimestamps( void ) const
{
  return guard_->readTimes( [this]( RtAudio::StreamTimestamps &times ) {
    const PulseAudioHandle *pah = static_cast<const PulseAudioHandle *>( stream_.apiHandle );
    if ( !pah ) return; // closed by this callback
    if ( pah->s_play ) setTime( times.hasOutputTime, times.outputTime, pah->s_play->time(), 0 );
    if ( pah->s_rec && pah->inputRead ) setTime( times.hasInputTime, times.inputTime, pah->s_rec->time(), 0 );
  } );
}

// pa_strerror() translates its text, as snd_strerror() does.
static SystemErrorText pulseErrorText( int code )
{
  if ( !CallbackThreads::anyIsCurrent() ) return pa_strerror( code );
  switch ( code ) {
  case PA_ERR_CONNECTIONTERMINATED: return "Connection terminated";
  case PA_ERR_KILLED: return "Entity killed";
  case PA_ERR_BADSTATE: return "Bad state";
  case PA_ERR_TIMEOUT: return "Timeout";
  case PA_ERR_PROTOCOL: return "Protocol error";
  case PA_ERR_INTERNAL: return "Internal error";
  case PA_ERR_INVALID: return "Invalid argument";
  case PA_ERR_IO: return "Input/Output error";
  }
  return SystemErrorText( code );
}

void RtApiPulse::callbackEvent( void )
{
  CallbackScope scope( *guard_ );
  PulseAudioHandle *pah = static_cast<PulseAudioHandle *>( stream_.apiHandle );
  unsigned long run = guard_->run;

  if ( stream_.state == STREAM_STOPPED ) {
    MUTEX_LOCK( &stream_.mutex );
    while ( !pah->runnable )
      pthread_cond_wait( &pah->runnable_cv, &stream_.mutex );

    if ( stream_.state != STREAM_RUNNING ) {
      MUTEX_UNLOCK( &stream_.mutex );
      return;
    }
    run = guard_->run;
    MUTEX_UNLOCK( &stream_.mutex );
  }

  if ( stream_.state == STREAM_CLOSED ) {
    errorText_ = "RtApiPulse::callbackEvent(): the stream is closed ... "
      "this shouldn't happen!";
    error( RTAUDIO_WARNING );
    return;
  }

  RunScope scopeOfRun( *guard_, stream_.state, run );
  if ( !scopeOfRun.runs() ) return;

  RtAudioCallback callback = stream_.callbackInfo.callback;
  double streamTime = getStreamTime();
  RtAudioStreamStatus status = 0;
  if ( pah->s_play && pah->s_play->gap() ) status |= RTAUDIO_OUTPUT_UNDERFLOW;
  if ( pah->s_rec && pah->s_rec->gap() && pah->inputRead ) status |= RTAUDIO_INPUT_OVERFLOW;
  int doStopStream;
  {
    TimesScope times( *guard_ );
    doStopStream = callback( stream_.userBuffer[OUTPUT], stream_.userBuffer[INPUT],
                             stream_.bufferSize, streamTime, status,
                             stream_.callbackInfo.userData );
  }

  if ( doStopStream == 2 ) {
    abortStream();
    return;
  }

  MUTEX_LOCK( &stream_.mutex );
  void *pulse_in = stream_.doConvertBuffer[INPUT] ? stream_.deviceBuffer : stream_.userBuffer[INPUT];
  void *pulse_out = stream_.doConvertBuffer[OUTPUT] ? stream_.deviceBuffer : stream_.userBuffer[OUTPUT];

  if ( stream_.state != STREAM_RUNNING )
    goto unlock;

  int pa_error;
  size_t bytes;
  if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX ) {
    if ( stream_.doConvertBuffer[OUTPUT] ) {
        convertBuffer( stream_.deviceBuffer,
                       stream_.userBuffer[OUTPUT],
                       stream_.convertInfo[OUTPUT] );
        bytes = stream_.nDeviceChannels[OUTPUT] * stream_.bufferSize *
                formatBytes( stream_.deviceFormat[OUTPUT] );
    } else
        bytes = stream_.nUserChannels[OUTPUT] * stream_.bufferSize *
                formatBytes( stream_.userFormat );

    if ( pah->s_play->write( pulse_out, bytes, &pa_error ) < 0 ) {
      if ( pulseStreamIsLost( pa_error ) ) goto lost;
      errorStream_ << "RtApiPulse::callbackEvent: audio write error, " <<
        pulseErrorText( pa_error ) << ".";
      errorText_ = errorStream_.str();
      error( RTAUDIO_WARNING );
    }
  }

  if ( stream_.mode == INPUT || stream_.mode == DUPLEX) {
    if ( stream_.doConvertBuffer[INPUT] )
      bytes = stream_.nDeviceChannels[INPUT] * stream_.bufferSize *
        formatBytes( stream_.deviceFormat[INPUT] );
    else
      bytes = stream_.nUserChannels[INPUT] * stream_.bufferSize *
        formatBytes( stream_.userFormat );
            
    const bool first = !pah->inputRead;
    pah->inputRead = true;
    if ( pah->s_rec->read( pulse_in, bytes, &pa_error ) < 0 ) {
      pah->inputRead = false;
      if ( pulseStreamIsLost( pa_error ) ) goto lost;
      errorStream_ << "RtApiPulse::callbackEvent: audio read error, " <<
        pulseErrorText( pa_error ) << ".";
      errorText_ = errorStream_.str();
      error( RTAUDIO_WARNING );
    }
    if ( stream_.doConvertBuffer[INPUT] ) {
      convertBuffer( stream_.userBuffer[INPUT],
                     stream_.deviceBuffer,
                     stream_.convertInfo[INPUT] );
    }
    if ( first ) pah->s_rec->gap(); // what was lost before the start is no gap
  }

 unlock:
  MUTEX_UNLOCK( &stream_.mutex );
  RtApi::tickStreamTime();

  if ( doStopStream == 1 )
    stopStream();
  return;

 lost:
  // This thread ends here, and closeStream() joins it.
  stream_.callbackInfo.isRunning = false;
  MUTEX_UNLOCK( &stream_.mutex );
  reportLostDevice( guard_, guard_->stream );
}

RtAudioErrorType RtApiPulse::startStream( void )
{
  StreamLock lock( guard_ );
  if ( stream_.state != STREAM_STOPPED ) {
    if ( stream_.state == STREAM_RUNNING )
      errorText_ = "RtApiPulse::startStream(): the stream is already running!";
    else if ( stream_.state == STREAM_STOPPING || stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiPulse::startStream(): the stream is stopping or closed!";
    return error( RTAUDIO_WARNING );
  }
  
  PulseAudioHandle *pah = static_cast<PulseAudioHandle *>( stream_.apiHandle );

  MUTEX_LOCK( &stream_.mutex );

  /*
  #if defined( HAVE_GETTIMEOFDAY )
  gettimeofday( &stream_.lastTickTimestamp, NULL );
  #endif
  */
  
  // The audio thread reads this without the lock as soon as it sees STREAM_RUNNING.
  pah->inputRead = false;
  guard_->run++;
  stream_.state = STREAM_RUNNING;
  pah->runnable = true;
  pthread_cond_signal( &pah->runnable_cv );
  MUTEX_UNLOCK( &stream_.mutex );
  return RTAUDIO_NO_ERROR;
}

RtAudioErrorType RtApiPulse::stopStream( void )
{
  StreamLock lock( guard_ );
  if ( stream_.state != STREAM_RUNNING && stream_.state != STREAM_STOPPING ) {
    if ( stream_.state == STREAM_STOPPED )
      errorText_ = "RtApiPulse::stopStream(): the stream is already stopped!";
    else if ( stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiPulse::stopStream(): the stream is closed!";
    return error( RTAUDIO_WARNING );
  }
    
  PulseAudioHandle *pah = static_cast<PulseAudioHandle *>( stream_.apiHandle );

  stream_.state = STREAM_STOPPED;
  MUTEX_LOCK( &stream_.mutex );

  if ( pah ) {
    pah->runnable = false;
    if ( pah->s_play ) {
      int pa_error;
      if ( pah->s_play->drain( &pa_error ) < 0 ) {
        errorStream_ << "RtApiPulse::stopStream: error draining output device, " <<
          pulseErrorText( pa_error ) << ".";
        errorText_ = errorStream_.str();
        MUTEX_UNLOCK( &stream_.mutex );
        return streamFailed( pa_error );
      }
    }
  }

  stream_.state = STREAM_STOPPED;
  MUTEX_UNLOCK( &stream_.mutex );
  return RTAUDIO_NO_ERROR;
}

RtAudioErrorType RtApiPulse::abortStream( void )
{
  StreamLock lock( guard_ );
  if ( stream_.state != STREAM_RUNNING ) {
    if ( stream_.state == STREAM_STOPPED )
      errorText_ = "RtApiPulse::abortStream(): the stream is already stopped!";
    else if ( stream_.state == STREAM_STOPPING || stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiPulse::abortStream(): the stream is stopping or closed!";
    return error( RTAUDIO_WARNING );
  }
  
  PulseAudioHandle *pah = static_cast<PulseAudioHandle*>( stream_.apiHandle );

  stream_.state = STREAM_STOPPED;
  MUTEX_LOCK( &stream_.mutex );

  if ( pah ) {
    pah->runnable = false;
    if ( pah->s_play ) {
      int pa_error;
      if ( pah->s_play->flush( &pa_error ) < 0 ) {
        errorStream_ << "RtApiPulse::abortStream: error flushing output device, " <<
          pulseErrorText( pa_error ) << ".";
        errorText_ = errorStream_.str();
        MUTEX_UNLOCK( &stream_.mutex );
        return streamFailed( pa_error );
      }
    }
  }

  stream_.state = STREAM_STOPPED;
  MUTEX_UNLOCK( &stream_.mutex );
  return RTAUDIO_NO_ERROR;
}

//******************** End of __LINUX_PULSE__ *********************//
#endif

#if defined(__LINUX_OSS__)

#include <unistd.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <math.h>

static void *ossCallbackHandler(void * ptr);

// A structure to hold various information related to the OSS API
// implementation.
struct OssHandle {
  int id[2];    // device ids
  bool xrun[2];
  bool triggered;
  pthread_cond_t runnable;

  OssHandle()
    :triggered(false) { id[0] = 0; id[1] = 0; xrun[0] = false; xrun[1] = false; }
};

RtApiOss :: RtApiOss()
{
  // Nothing to do here.
}

RtApiOss :: ~RtApiOss()
{
  if ( stream_.state != STREAM_CLOSED ) closeStream();
}

void RtApiOss :: probeDevices( void )
{
  // See list of required functionality in RtApi::probeDevices().
  
  int mixerfd = open( "/dev/mixer", O_RDWR, 0 );
  if ( mixerfd == -1 ) {
    errorText_ = "RtApiOss::probeDevices: error opening '/dev/mixer'.";
    error( RTAUDIO_SYSTEM_ERROR );
    return;
  }

  oss_sysinfo sysinfo;
  if ( ioctl( mixerfd, SNDCTL_SYSINFO, &sysinfo ) == -1 ) {
    close( mixerfd );
    errorText_ = "RtApiOss::probeDevices: error getting sysinfo, OSS version >= 4.0 is required.";
    error( RTAUDIO_SYSTEM_ERROR );
    return;
  }

  unsigned int nDevices = sysinfo.numaudios;
  if ( nDevices == 0 ) {
    close( mixerfd );
    deviceList_.clear();
    return;
  }

  oss_audioinfo ainfo;
  unsigned int m, n;
  std::vector<std::string> deviceNames;
  for ( n=0; n<nDevices; n++ ) {
    ainfo.dev = n;
    if ( ioctl( mixerfd, SNDCTL_AUDIOINFO, &ainfo ) == -1 ) continue;
    deviceNames.push_back( ainfo.name );
    for ( m=0; m<deviceList_.size(); m++ ) {
      if ( deviceList_[m].name == deviceNames.back() )
        break; // We already have this device.
    }
    if ( m == deviceList_.size() ) { // new device
      RtAudio::DeviceInfo info;
      if ( probeDeviceInfo( info, ainfo ) == false ) continue; // ignore if probe fails
      info.ID = currentDeviceId_++;  // arbitrary internal device ID
      deviceList_.push_back( info );
    }
  }
  close( mixerfd );

  // Remove any devices left in the list that are no longer available.
  for ( std::vector<RtAudio::DeviceInfo>::iterator it=deviceList_.begin(); it!=deviceList_.end(); ) {
    for ( m=0; m<deviceNames.size(); m++ ) {
      if ( (*it).name == deviceNames[m] ) {
        ++it;
        break;
      }
    }
    if ( m == deviceNames.size() ) // not found so remove it from our list
      it = deviceList_.erase( it );
  }

  // I don't think the OSS API supports default devices. Our parent
  // class versions of the getDefault functions will return the first
  // one found.
}

bool RtApiOss :: probeDeviceInfo( RtAudio::DeviceInfo &info, oss_audioinfo &ainfo )
{
  // Probe channels
  if ( ainfo.caps & PCM_CAP_OUTPUT ) info.outputChannels = ainfo.max_channels;
  if ( ainfo.caps & PCM_CAP_INPUT ) info.inputChannels = ainfo.max_channels;
  if ( ainfo.caps & PCM_CAP_DUPLEX ) {
    if ( info.outputChannels > 0 && info.inputChannels > 0 && ainfo.caps & PCM_CAP_DUPLEX )
      info.duplexChannels = (info.outputChannels > info.inputChannels) ? info.inputChannels : info.outputChannels;
  }

  // Probe data formats ... do for input
  unsigned long mask = ainfo.iformats;
  if ( mask & AFMT_S16_LE || mask & AFMT_S16_BE )
    info.nativeFormats |= RTAUDIO_SINT16;
  if ( mask & AFMT_S8 )
    info.nativeFormats |= RTAUDIO_SINT8;
  if ( mask & AFMT_S32_LE || mask & AFMT_S32_BE )
    info.nativeFormats |= RTAUDIO_SINT32;
#ifdef AFMT_FLOAT
  if ( mask & AFMT_FLOAT )
    info.nativeFormats |= RTAUDIO_FLOAT32;
#endif
  if ( mask & AFMT_S24_LE || mask & AFMT_S24_BE )
    info.nativeFormats |= RTAUDIO_SINT24;

  // Check that we have at least one supported format
  if ( info.nativeFormats == 0 ) {
    errorStream_ << "RtApiOss::probeDeviceInfo: device (" << ainfo.name << ") data format not supported by RtAudio.";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  // Probe the supported sample rates.
  info.sampleRates.clear();
  if ( ainfo.nrates ) {
    for ( unsigned int i=0; i<ainfo.nrates; i++ ) {
      for ( unsigned int k=0; k<MAX_SAMPLE_RATES; k++ ) {
        if ( ainfo.rates[i] == SAMPLE_RATES[k] ) {
          info.sampleRates.push_back( SAMPLE_RATES[k] );

          if ( !info.preferredSampleRate || ( SAMPLE_RATES[k] <= 48000 && SAMPLE_RATES[k] > info.preferredSampleRate ) )
            info.preferredSampleRate = SAMPLE_RATES[k];

          break;
        }
      }
    }
  }
  else {
    // Check min and max rate values;
    for ( unsigned int k=0; k<MAX_SAMPLE_RATES; k++ ) {
      if ( ainfo.min_rate <= (int) SAMPLE_RATES[k] && ainfo.max_rate >= (int) SAMPLE_RATES[k] ) {
        info.sampleRates.push_back( SAMPLE_RATES[k] );

        if ( !info.preferredSampleRate || ( SAMPLE_RATES[k] <= 48000 && SAMPLE_RATES[k] > info.preferredSampleRate ) )
          info.preferredSampleRate = SAMPLE_RATES[k];
      }
    }
  }

  if ( info.sampleRates.size() == 0 ) {
    errorStream_ << "RtApiOss::probeDeviceInfo: no supported sample rates found for device (" << ainfo.name << ").";
    errorText_ = errorStream_.str();
    error( RTAUDIO_WARNING );
    return false;
  }

  return true;
}


bool RtApiOss :: probeDeviceOpen( unsigned int deviceId, StreamMode mode, unsigned int channels,
                                  unsigned int firstChannel, unsigned int sampleRate,
                                  RtAudioFormat format, unsigned int *bufferSize,
                                  RtAudio::StreamOptions *options )
{
  int mixerfd = open( "/dev/mixer", O_RDWR, 0 );
  if ( mixerfd == -1 ) {
    errorText_ = "RtApiOss::probeDeviceOpen: error opening '/dev/mixer'.";
    return FAILURE;
  }

  oss_sysinfo sysinfo;
  int result = ioctl( mixerfd, SNDCTL_SYSINFO, &sysinfo );
  if ( result == -1 ) {
    close( mixerfd );
    errorText_ = "RtApiOss::probeDeviceOpen: error getting sysinfo, OSS version >= 4.0 is required.";
    return FAILURE;
  }

  unsigned int nDevices = sysinfo.numaudios;
  if ( nDevices == 0 ) {
    // This should not happen because a check is made before this function is called.
    close( mixerfd );
    errorText_ = "RtApiOss::probeDeviceOpen: no devices found!";
    return FAILURE;
  }

  std::string deviceName;
  unsigned int m, device;
  for ( m=0; m<deviceList_.size(); m++ ) {
    if ( deviceList_[m].ID == deviceId ) {
      deviceName = deviceList_[m].name;
      break;
    }
  }

  if ( deviceName.empty() ) {
    errorText_ = "RtApiOss::probeDeviceOpen: device ID is invalid!";
    return FAILURE;
  }

  oss_audioinfo ainfo;
  for ( device=0; device<nDevices; device++ ) {
    ainfo.dev = device;
    result = ioctl( mixerfd, SNDCTL_AUDIOINFO, &ainfo );
    if ( result == -1 ) continue;
    if ( deviceName == std::string( ainfo.name ) ) break;
  }

  close( mixerfd );
  if ( device == nDevices ) {
    errorStream_ << "RtApiOss::probeDeviceOpen: device (" << ainfo.name << ") not found.";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  // Check if device supports input or output
  if ( ( mode == OUTPUT && !( ainfo.caps & PCM_CAP_OUTPUT ) ) ||
       ( mode == INPUT && !( ainfo.caps & PCM_CAP_INPUT ) ) ) {
    if ( mode == OUTPUT )
      errorStream_ << "RtApiOss::probeDeviceOpen: device (" << ainfo.name << ") does not support output.";
    else
      errorStream_ << "RtApiOss::probeDeviceOpen: device (" << ainfo.name << ") does not support input.";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  int flags = 0;
  OssHandle *handle = (OssHandle *) stream_.apiHandle;
  if ( mode == OUTPUT )
    flags |= O_WRONLY;
  else { // mode == INPUT
    if (stream_.mode == OUTPUT && stream_.deviceId[0] == device) {
      // We just set the same device for playback ... close and reopen for duplex (OSS only).
      close( handle->id[0] );
      handle->id[0] = 0;
      if ( !( ainfo.caps & PCM_CAP_DUPLEX ) ) {
        errorStream_ << "RtApiOss::probeDeviceOpen: device (" << ainfo.name << ") does not support duplex mode.";
        errorText_ = errorStream_.str();
        return FAILURE;
      }
      // Check that the number previously set channels is the same.
      if ( stream_.nUserChannels[0] != channels ) {
        errorStream_ << "RtApiOss::probeDeviceOpen: input/output channels must be equal for OSS duplex device (" << ainfo.name << ").";
        errorText_ = errorStream_.str();
        return FAILURE;
      }
      flags |= O_RDWR;
    }
    else
      flags |= O_RDONLY;
  }

  // Set exclusive access if specified.
  if ( options && options->flags & RTAUDIO_HOG_DEVICE ) flags |= O_EXCL;

  // Try to open the device.
  int fd;
  fd = open( ainfo.devnode, flags, 0 );
  if ( fd == -1 ) {
    if ( errno == EBUSY )
      errorStream_ << "RtApiOss::probeDeviceOpen: device (" << ainfo.name << ") is busy.";
    else
      errorStream_ << "RtApiOss::probeDeviceOpen: error opening device (" << ainfo.name << ").";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  // For duplex operation, specifically set this mode (this doesn't seem to work).
  /*
    if ( flags | O_RDWR ) {
    result = ioctl( fd, SNDCTL_DSP_SETDUPLEX, NULL );
    if ( result == -1) {
    errorStream_ << "RtApiOss::probeDeviceOpen: error setting duplex mode for device (" << ainfo.name << ").";
    errorText_ = errorStream_.str();
    return FAILURE;
    }
    }
  */

  // Check the device channel support.
  stream_.nUserChannels[mode] = channels;
  if ( ainfo.max_channels < (int)(channels + firstChannel) ) {
    close( fd );
    errorStream_ << "RtApiOss::probeDeviceOpen: the device (" << ainfo.name << ") does not support requested channel parameters.";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  // Set the number of channels.
  int deviceChannels = channels + firstChannel;
  result = ioctl( fd, SNDCTL_DSP_CHANNELS, &deviceChannels );
  if ( result == -1 || deviceChannels < (int)(channels + firstChannel) ) {
    close( fd );
    errorStream_ << "RtApiOss::probeDeviceOpen: error setting channel parameters on device (" << ainfo.name << ").";
    errorText_ = errorStream_.str();
    return FAILURE;
  }
  stream_.nDeviceChannels[mode] = deviceChannels;

  // Get the data format mask
  int mask;
  result = ioctl( fd, SNDCTL_DSP_GETFMTS, &mask );
  if ( result == -1 ) {
    close( fd );
    errorStream_ << "RtApiOss::probeDeviceOpen: error getting device (" << ainfo.name << ") data formats.";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  // Determine how to set the device format.
  stream_.userFormat = format;
  int deviceFormat = -1;
  stream_.doByteSwap[mode] = false;
  if ( format == RTAUDIO_SINT8 ) {
    if ( mask & AFMT_S8 ) {
      deviceFormat = AFMT_S8;
      stream_.deviceFormat[mode] = RTAUDIO_SINT8;
    }
  }
  else if ( format == RTAUDIO_SINT16 ) {
    if ( mask & AFMT_S16_NE ) {
      deviceFormat = AFMT_S16_NE;
      stream_.deviceFormat[mode] = RTAUDIO_SINT16;
    }
    else if ( mask & AFMT_S16_OE ) {
      deviceFormat = AFMT_S16_OE;
      stream_.deviceFormat[mode] = RTAUDIO_SINT16;
      stream_.doByteSwap[mode] = true;
    }
  }
  else if ( format == RTAUDIO_SINT24 ) {
    if ( mask & AFMT_S24_NE ) {
      deviceFormat = AFMT_S24_NE;
      stream_.deviceFormat[mode] = RTAUDIO_SINT24;
    }
    else if ( mask & AFMT_S24_OE ) {
      deviceFormat = AFMT_S24_OE;
      stream_.deviceFormat[mode] = RTAUDIO_SINT24;
      stream_.doByteSwap[mode] = true;
    }
  }
  else if ( format == RTAUDIO_SINT32 ) {
    if ( mask & AFMT_S32_NE ) {
      deviceFormat = AFMT_S32_NE;
      stream_.deviceFormat[mode] = RTAUDIO_SINT32;
    }
    else if ( mask & AFMT_S32_OE ) {
      deviceFormat = AFMT_S32_OE;
      stream_.deviceFormat[mode] = RTAUDIO_SINT32;
      stream_.doByteSwap[mode] = true;
    }
  }

  if ( deviceFormat == -1 ) {
    // The user requested format is not natively supported by the device.
    if ( mask & AFMT_S16_NE ) {
      deviceFormat = AFMT_S16_NE;
      stream_.deviceFormat[mode] = RTAUDIO_SINT16;
    }
    else if ( mask & AFMT_S32_NE ) {
      deviceFormat = AFMT_S32_NE;
      stream_.deviceFormat[mode] = RTAUDIO_SINT32;
    }
    else if ( mask & AFMT_S24_NE ) {
      deviceFormat = AFMT_S24_NE;
      stream_.deviceFormat[mode] = RTAUDIO_SINT24;
    }
    else if ( mask & AFMT_S16_OE ) {
      deviceFormat = AFMT_S16_OE;
      stream_.deviceFormat[mode] = RTAUDIO_SINT16;
      stream_.doByteSwap[mode] = true;
    }
    else if ( mask & AFMT_S32_OE ) {
      deviceFormat = AFMT_S32_OE;
      stream_.deviceFormat[mode] = RTAUDIO_SINT32;
      stream_.doByteSwap[mode] = true;
    }
    else if ( mask & AFMT_S24_OE ) {
      deviceFormat = AFMT_S24_OE;
      stream_.deviceFormat[mode] = RTAUDIO_SINT24;
      stream_.doByteSwap[mode] = true;
    }
    else if ( mask & AFMT_S8) {
      deviceFormat = AFMT_S8;
      stream_.deviceFormat[mode] = RTAUDIO_SINT8;
    }
  }

  if ( stream_.deviceFormat[mode] == 0 ) {
    // This really shouldn't happen ...
    close( fd );
    errorStream_ << "RtApiOss::probeDeviceOpen: device (" << ainfo.name << ") data format not supported by RtAudio.";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  // Set the data format.
  int temp = deviceFormat;
  result = ioctl( fd, SNDCTL_DSP_SETFMT, &deviceFormat );
  if ( result == -1 || deviceFormat != temp ) {
    close( fd );
    errorStream_ << "RtApiOss::probeDeviceOpen: error setting data format on device (" << ainfo.name << ").";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  // Attempt to set the buffer size.  According to OSS, the minimum
  // number of buffers is two.  The supposed minimum buffer size is 16
  // bytes, so that will be our lower bound.  The argument to this
  // call is in the form 0xMMMMSSSS (hex), where the buffer size (in
  // bytes) is given as 2^SSSS and the number of buffers as 2^MMMM.
  // We'll check the actual value used near the end of the setup
  // procedure.
  int ossBufferBytes = *bufferSize * formatBytes( stream_.deviceFormat[mode] ) * deviceChannels;
  if ( ossBufferBytes < 16 ) ossBufferBytes = 16;
  int buffers = 0;
  if ( options ) buffers = options->numberOfBuffers;
  if ( options && options->flags & RTAUDIO_MINIMIZE_LATENCY ) buffers = 2;
  if ( buffers < 2 ) buffers = 3;
  temp = ((int) buffers << 16) + (int)( log10( (double)ossBufferBytes ) / log10( 2.0 ) );
  result = ioctl( fd, SNDCTL_DSP_SETFRAGMENT, &temp );
  if ( result == -1 ) {
    close( fd );
    errorStream_ << "RtApiOss::probeDeviceOpen: error setting buffer size on device (" << ainfo.name << ").";
    errorText_ = errorStream_.str();
    return FAILURE;
  }
  stream_.nBuffers = buffers;

  // Save buffer size (in sample frames).
  *bufferSize = ossBufferBytes / ( formatBytes(stream_.deviceFormat[mode]) * deviceChannels );
  stream_.bufferSize = *bufferSize;

  // Set the sample rate.
  int srate = sampleRate;
  result = ioctl( fd, SNDCTL_DSP_SPEED, &srate );
  if ( result == -1 ) {
    close( fd );
    errorStream_ << "RtApiOss::probeDeviceOpen: error setting sample rate (" << sampleRate << ") on device (" << ainfo.name << ").";
    errorText_ = errorStream_.str();
    return FAILURE;
  }

  // Verify the sample rate setup worked.
  if ( abs( srate - (int)sampleRate ) > 100 ) {
    close( fd );
    errorStream_ << "RtApiOss::probeDeviceOpen: device (" << ainfo.name << ") does not support sample rate (" << sampleRate << ").";
    errorText_ = errorStream_.str();
    return FAILURE;
  }
  stream_.sampleRate = sampleRate;

  if ( mode == INPUT && stream_.mode == OUTPUT && stream_.deviceId[0] == device) {
    // We're doing duplex setup here.
    stream_.deviceFormat[0] = stream_.deviceFormat[1];
    stream_.nDeviceChannels[0] = deviceChannels;
  }

  // Set interleaving parameters.
  stream_.userInterleaved = true;
  stream_.deviceInterleaved[mode] =  true;
  if ( options && options->flags & RTAUDIO_NONINTERLEAVED )
    stream_.userInterleaved = false;

  // Set flags for buffer conversion
  stream_.doConvertBuffer[mode] = false;
  if ( stream_.userFormat != stream_.deviceFormat[mode] )
    stream_.doConvertBuffer[mode] = true;
  if ( stream_.nUserChannels[mode] < stream_.nDeviceChannels[mode] )
    stream_.doConvertBuffer[mode] = true;
  if ( stream_.userInterleaved != stream_.deviceInterleaved[mode] &&
       stream_.nUserChannels[mode] > 1 )
    stream_.doConvertBuffer[mode] = true;

  // Allocate the stream handles if necessary and then save.
  if ( stream_.apiHandle == 0 ) {
    try {
      handle = new OssHandle;
    }
    catch ( std::bad_alloc& ) {
      errorText_ = "RtApiOss::probeDeviceOpen: error allocating OssHandle memory.";
      goto error;
    }

    if ( pthread_cond_init( &handle->runnable, NULL ) ) {
      errorText_ = "RtApiOss::probeDeviceOpen: error initializing pthread condition variable.";
      goto error;
    }

    stream_.apiHandle = (void *) handle;
  }
  else {
    handle = (OssHandle *) stream_.apiHandle;
  }
  handle->id[mode] = fd;

  // Allocate necessary internal buffers.
  unsigned long bufferBytes;
  bufferBytes = stream_.nUserChannels[mode] * *bufferSize * formatBytes( stream_.userFormat );
  stream_.userBuffer[mode] = (char *) calloc( bufferBytes, 1 );
  if ( stream_.userBuffer[mode] == NULL ) {
    errorText_ = "RtApiOss::probeDeviceOpen: error allocating user buffer memory.";
    goto error;
  }

  if ( stream_.doConvertBuffer[mode] ) {

    bool makeBuffer = true;
    bufferBytes = stream_.nDeviceChannels[mode] * formatBytes( stream_.deviceFormat[mode] );
    if ( mode == INPUT ) {
      if ( stream_.mode == OUTPUT && stream_.deviceBuffer ) {
        unsigned long bytesOut = stream_.nDeviceChannels[0] * formatBytes( stream_.deviceFormat[0] );
        if ( bufferBytes <= bytesOut ) makeBuffer = false;
      }
    }

    if ( makeBuffer ) {
      bufferBytes *= *bufferSize;
      if ( stream_.deviceBuffer ) free( stream_.deviceBuffer );
      stream_.deviceBuffer = (char *) calloc( bufferBytes, 1 );
      if ( stream_.deviceBuffer == NULL ) {
        errorText_ = "RtApiOss::probeDeviceOpen: error allocating device buffer memory.";
        goto error;
      }
    }
  }

  stream_.deviceId[mode] = device;
  stream_.state = STREAM_STOPPED;

  // Setup the buffer conversion information structure.
  if ( stream_.doConvertBuffer[mode] ) setConvertInfo( mode, firstChannel );

  // Setup thread if necessary.
  if ( stream_.mode == OUTPUT && mode == INPUT ) {
    // We had already set up an output stream.
    stream_.mode = DUPLEX;
    if ( stream_.deviceId[0] == device ) handle->id[0] = fd;
  }
  else {
    stream_.mode = mode;

    // Setup callback thread.
    stream_.callbackInfo.object = (void *) this;

    // Set the thread attributes for joinable and realtime scheduling
    // priority.  The higher priority will only take affect if the
    // program is run as root or suid.
    pthread_attr_t attr;
    pthread_attr_init( &attr );
    pthread_attr_setdetachstate( &attr, PTHREAD_CREATE_JOINABLE );
#ifdef SCHED_RR // Undefined with some OSes (e.g. NetBSD 1.6.x with GNU Pthread)
    if ( options && options->flags & RTAUDIO_SCHEDULE_REALTIME ) {
      stream_.callbackInfo.doRealtime = true;
      struct sched_param param;
      int priority = options->priority;
      int min = sched_get_priority_min( SCHED_RR );
      int max = sched_get_priority_max( SCHED_RR );
      if ( priority < min ) priority = min;
      else if ( priority > max ) priority = max;
      param.sched_priority = priority;
      
      // Set the policy BEFORE the priority. Otherwise it fails.
      pthread_attr_setschedpolicy(&attr, SCHED_RR);
      pthread_attr_setscope (&attr, PTHREAD_SCOPE_SYSTEM);
      // This is definitely required. Otherwise it fails.
      pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
      pthread_attr_setschedparam(&attr, &param);
    }
    else
      pthread_attr_setschedpolicy( &attr, SCHED_OTHER );
#else
    pthread_attr_setschedpolicy( &attr, SCHED_OTHER );
#endif

    stream_.callbackInfo.isRunning = true;
    result = pthread_create( &stream_.callbackInfo.thread, &attr, ossCallbackHandler, &stream_.callbackInfo );
    pthread_attr_destroy( &attr );
    if ( result ) {
      // Failed. Try instead with default attributes.
      result = pthread_create( &stream_.callbackInfo.thread, NULL, ossCallbackHandler, &stream_.callbackInfo );
      if ( result ) {
        stream_.callbackInfo.isRunning = false;
        errorText_ = "RtApiOss::error creating callback thread!";
        goto error;
      }
    }
  }

  return SUCCESS;

 error:
  if ( handle ) {
    pthread_cond_destroy( &handle->runnable );
    if ( handle->id[0] ) close( handle->id[0] );
    if ( handle->id[1] ) close( handle->id[1] );
    delete handle;
    stream_.apiHandle = 0;
  }

  for ( int i=0; i<2; i++ ) {
    if ( stream_.userBuffer[i] ) {
      free( stream_.userBuffer[i] );
      stream_.userBuffer[i] = 0;
    }
  }

  if ( stream_.deviceBuffer ) {
    free( stream_.deviceBuffer );
    stream_.deviceBuffer = 0;
  }

  stream_.state = STREAM_CLOSED;
  return FAILURE;
}

void RtApiOss :: closeStream()
{
  if ( stream_.state == STREAM_CLOSED ) {
    errorText_ = "RtApiOss::closeStream(): no open stream to close!";
    error( RTAUDIO_WARNING );
    return;
  }

  OssHandle *handle = (OssHandle *) stream_.apiHandle;
  stream_.callbackInfo.isRunning = false;
  MUTEX_LOCK( &stream_.mutex );
  if ( stream_.state == STREAM_STOPPED )
    pthread_cond_signal( &handle->runnable );
  MUTEX_UNLOCK( &stream_.mutex );
  pthread_join( stream_.callbackInfo.thread, NULL );

  if ( stream_.state == STREAM_RUNNING ) {
    if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX )
      ioctl( handle->id[0], SNDCTL_DSP_HALT, 0 );
    else
      ioctl( handle->id[1], SNDCTL_DSP_HALT, 0 );
    stream_.state = STREAM_STOPPED;
  }

  if ( handle ) {
    pthread_cond_destroy( &handle->runnable );
    if ( handle->id[0] ) close( handle->id[0] );
    if ( handle->id[1] ) close( handle->id[1] );
    delete handle;
    stream_.apiHandle = 0;
  }

  for ( int i=0; i<2; i++ ) {
    if ( stream_.userBuffer[i] ) {
      free( stream_.userBuffer[i] );
      stream_.userBuffer[i] = 0;
    }
  }

  if ( stream_.deviceBuffer ) {
    free( stream_.deviceBuffer );
    stream_.deviceBuffer = 0;
  }

  clearStreamInfo();
  //stream_.mode = UNINITIALIZED;
  //stream_.state = STREAM_CLOSED;
}

RtAudioErrorType RtApiOss :: startStream()
{
  if ( stream_.state != STREAM_STOPPED ) {
    if ( stream_.state == STREAM_RUNNING )
      errorText_ = "RtApiOss::startStream(): the stream is already running!";
    else if ( stream_.state == STREAM_STOPPING || stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiOss::startStream(): the stream is stopping or closed!";
    return error( RTAUDIO_WARNING );
  }

  MUTEX_LOCK( &stream_.mutex );

  /*
  #if defined( HAVE_GETTIMEOFDAY )
  gettimeofday( &stream_.lastTickTimestamp, NULL );
  #endif
  */

  guard_->run++;
  stream_.state = STREAM_RUNNING;

  // No need to do anything else here ... OSS automatically starts
  // when fed samples.

  MUTEX_UNLOCK( &stream_.mutex );

  OssHandle *handle = (OssHandle *) stream_.apiHandle;
  pthread_cond_signal( &handle->runnable );
  return RTAUDIO_NO_ERROR;
}

RtAudioErrorType RtApiOss :: stopStream()
{
  if ( stream_.state != STREAM_RUNNING && stream_.state != STREAM_STOPPING ) {
    if ( stream_.state == STREAM_STOPPED )
      errorText_ = "RtApiOss::stopStream(): the stream is already stopped!";
    else if ( stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiOss::stopStream(): the stream is closed!";
    return error( RTAUDIO_WARNING );
  }

  MUTEX_LOCK( &stream_.mutex );

  // The state might change while waiting on a mutex.
  if ( stream_.state == STREAM_STOPPED ) {
    MUTEX_UNLOCK( &stream_.mutex );
    return RTAUDIO_NO_ERROR;
  }

  int result = 0;
  OssHandle *handle = (OssHandle *) stream_.apiHandle;
  if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX ) {

    // Flush the output with zeros a few times.
    char *buffer;
    int samples;
    RtAudioFormat format;

    if ( stream_.doConvertBuffer[0] ) {
      buffer = stream_.deviceBuffer;
      samples = stream_.bufferSize * stream_.nDeviceChannels[0];
      format = stream_.deviceFormat[0];
    }
    else {
      buffer = stream_.userBuffer[0];
      samples = stream_.bufferSize * stream_.nUserChannels[0];
      format = stream_.userFormat;
    }

    memset( buffer, 0, samples * formatBytes(format) );
    for ( unsigned int i=0; i<stream_.nBuffers+1; i++ ) {
      result = write( handle->id[0], buffer, samples * formatBytes(format) );
      if ( result == -1 ) {
        errorText_ = "RtApiOss::stopStream: audio write error.";
        error( RTAUDIO_WARNING );
      }
    }

    result = ioctl( handle->id[0], SNDCTL_DSP_HALT, 0 );
    if ( result == -1 ) {
      errorStream_ << "RtApiOss::stopStream: system error stopping callback procedure on the device.";
      errorText_ = errorStream_.str();
      goto unlock;
    }
    handle->triggered = false;
  }

  if ( stream_.mode == INPUT || ( stream_.mode == DUPLEX && handle->id[0] != handle->id[1] ) ) {
    result = ioctl( handle->id[1], SNDCTL_DSP_HALT, 0 );
    if ( result == -1 ) {
      errorStream_ << "RtApiOss::stopStream: system error stopping input callback procedure on the device.";
      errorText_ = errorStream_.str();
      goto unlock;
    }
  }

 unlock:
  stream_.state = STREAM_STOPPED;
  MUTEX_UNLOCK( &stream_.mutex );

  if ( result != -1 ) return RTAUDIO_NO_ERROR;
  return error( RTAUDIO_SYSTEM_ERROR );
}

RtAudioErrorType RtApiOss :: abortStream()
{
  if ( stream_.state != STREAM_RUNNING ) {
    if ( stream_.state == STREAM_STOPPED )
      errorText_ = "RtApiOss::abortStream(): the stream is already stopped!";
    else if ( stream_.state == STREAM_STOPPING || stream_.state == STREAM_CLOSED )
      errorText_ = "RtApiOss::abortStream(): the stream is stopping or closed!";
    return error( RTAUDIO_WARNING );
  }

  MUTEX_LOCK( &stream_.mutex );

  // The state might change while waiting on a mutex.
  if ( stream_.state == STREAM_STOPPED ) {
    MUTEX_UNLOCK( &stream_.mutex );
    return RTAUDIO_NO_ERROR;
  }

  int result = 0;
  OssHandle *handle = (OssHandle *) stream_.apiHandle;
  if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX ) {
    result = ioctl( handle->id[0], SNDCTL_DSP_HALT, 0 );
    if ( result == -1 ) {
      errorStream_ << "RtApiOss::abortStream: system error stopping callback procedure on the device.";
      errorText_ = errorStream_.str();
      goto unlock;
    }
    handle->triggered = false;
  }

  if ( stream_.mode == INPUT || ( stream_.mode == DUPLEX && handle->id[0] != handle->id[1] ) ) {
    result = ioctl( handle->id[1], SNDCTL_DSP_HALT, 0 );
    if ( result == -1 ) {
      errorStream_ << "RtApiOss::abortStream: system error stopping input callback procedure on the device.";
      errorText_ = errorStream_.str();
      goto unlock;
    }
  }

 unlock:
  stream_.state = STREAM_STOPPED;
  MUTEX_UNLOCK( &stream_.mutex );

  if ( result != -1 ) return RTAUDIO_SYSTEM_ERROR;
  return error( RTAUDIO_SYSTEM_ERROR );
}

void RtApiOss :: callbackEvent()
{
  OssHandle *handle = (OssHandle *) stream_.apiHandle;
  unsigned long run = guard_->run;
  if ( stream_.state == STREAM_STOPPED ) {
    MUTEX_LOCK( &stream_.mutex );
    // The start or the close can have come before this thread sleeps.
    while ( stream_.state == STREAM_STOPPED && stream_.callbackInfo.isRunning == true )
      pthread_cond_wait( &handle->runnable, &stream_.mutex );
    if ( stream_.state != STREAM_RUNNING ) {
      MUTEX_UNLOCK( &stream_.mutex );
      return;
    }
    run = guard_->run;
    MUTEX_UNLOCK( &stream_.mutex );
  }

  if ( stream_.state == STREAM_CLOSED ) {
    errorText_ = "RtApiOss::callbackEvent(): the stream is closed ... this shouldn't happen!";
    error( RTAUDIO_WARNING );
    return;
  }

  RunScope scopeOfRun( *guard_, stream_.state, run );
  if ( !scopeOfRun.runs() ) return;

  // Invoke user callback to get fresh output data.
  int doStopStream = 0;
  RtAudioCallback callback = stream_.callbackInfo.callback;
  double streamTime = getStreamTime();
  RtAudioStreamStatus status = 0;
  if ( stream_.mode != INPUT && handle->xrun[0] == true ) {
    status |= RTAUDIO_OUTPUT_UNDERFLOW;
    handle->xrun[0] = false;
  }
  if ( stream_.mode != OUTPUT && handle->xrun[1] == true ) {
    status |= RTAUDIO_INPUT_OVERFLOW;
    handle->xrun[1] = false;
  }
  doStopStream = callback( stream_.userBuffer[0], stream_.userBuffer[1],
                           stream_.bufferSize, streamTime, status, stream_.callbackInfo.userData );
  if ( doStopStream == 2 ) {
    this->abortStream();
    return;
  }

  MUTEX_LOCK( &stream_.mutex );

  // The state might change while waiting on a mutex.
  if ( stream_.state == STREAM_STOPPED ) goto unlock;

  int result;
  char *buffer;
  int samples;
  RtAudioFormat format;

  if ( stream_.mode == OUTPUT || stream_.mode == DUPLEX ) {

    // Setup parameters and do buffer conversion if necessary.
    if ( stream_.doConvertBuffer[0] ) {
      buffer = stream_.deviceBuffer;
      convertBuffer( buffer, stream_.userBuffer[0], stream_.convertInfo[0] );
      samples = stream_.bufferSize * stream_.nDeviceChannels[0];
      format = stream_.deviceFormat[0];
    }
    else {
      buffer = stream_.userBuffer[0];
      samples = stream_.bufferSize * stream_.nUserChannels[0];
      format = stream_.userFormat;
    }

    // Do byte swapping if necessary.
    if ( stream_.doByteSwap[0] )
      byteSwapBuffer( buffer, samples, format );

    if ( stream_.mode == DUPLEX && handle->triggered == false ) {
      int trig = 0;
      ioctl( handle->id[0], SNDCTL_DSP_SETTRIGGER, &trig );
      result = write( handle->id[0], buffer, samples * formatBytes(format) );
      trig = PCM_ENABLE_INPUT|PCM_ENABLE_OUTPUT;
      ioctl( handle->id[0], SNDCTL_DSP_SETTRIGGER, &trig );
      handle->triggered = true;
    }
    else
      // Write samples to device.
      result = write( handle->id[0], buffer, samples * formatBytes(format) );

    if ( result == -1 ) {
      // We'll assume this is an underrun, though there isn't a
      // specific means for determining that.
      handle->xrun[0] = true;
      errorText_ = "RtApiOss::callbackEvent: audio write error.";
      error( RTAUDIO_WARNING );
      // Continue on to input section.
    }
  }

  if ( stream_.mode == INPUT || stream_.mode == DUPLEX ) {

    // Setup parameters.
    if ( stream_.doConvertBuffer[1] ) {
      buffer = stream_.deviceBuffer;
      samples = stream_.bufferSize * stream_.nDeviceChannels[1];
      format = stream_.deviceFormat[1];
    }
    else {
      buffer = stream_.userBuffer[1];
      samples = stream_.bufferSize * stream_.nUserChannels[1];
      format = stream_.userFormat;
    }

    // Read samples from device.
    result = read( handle->id[1], buffer, samples * formatBytes(format) );

    if ( result == -1 ) {
      // We'll assume this is an overrun, though there isn't a
      // specific means for determining that.
      handle->xrun[1] = true;
      errorText_ = "RtApiOss::callbackEvent: audio read error.";
      error( RTAUDIO_WARNING );
      goto unlock;
    }

    // Do byte swapping if necessary.
    if ( stream_.doByteSwap[1] )
      byteSwapBuffer( buffer, samples, format );

    // Do buffer conversion if necessary.
    if ( stream_.doConvertBuffer[1] )
      convertBuffer( stream_.userBuffer[1], stream_.deviceBuffer, stream_.convertInfo[1] );
  }

 unlock:
  MUTEX_UNLOCK( &stream_.mutex );

  RtApi::tickStreamTime();
  if ( doStopStream == 1 ) this->stopStream();
}

static void *ossCallbackHandler( void *ptr )
{
  CallbackInfo *info = (CallbackInfo *) ptr;
  RtApiOss *object = (RtApiOss *) info->object;
  RunningFlag *isRunning = &info->isRunning;

#ifdef SCHED_RR // Undefined with some OSes (e.g. NetBSD 1.6.x with GNU Pthread)
  if (info->doRealtime) {
    std::cerr << "RtAudio oss: " << 
             (sched_getscheduler(0) == SCHED_RR ? "" : "_NOT_ ") << 
             "running realtime scheduling" << std::endl;
  }
#endif

  while ( *isRunning == true ) {
    pthread_testcancel();
    object->callbackEvent();
  }

  pthread_exit( NULL );
}

//******************** End of __LINUX_OSS__ *********************//
#endif

#if defined(__LINUX_PIPE__)

// base class for callback user data objects. in addition to any data needed
// within the callback, each object keeps track of the internal PipeWire object
// associated with the callback, as well as a hook that needs to stay allocated
// until the callback will no longer be called by PipeWire.
struct CallbackData
{
  virtual ~CallbackData() {};
};

// holds data that is shared between all event callbacks. also keeps track of 
// all the allocated event callback data objects so that they can be freed
// once all the callbacks have been executed.
struct EventData
{
  ~EventData()
  {
    clear();
  }

  void sync()
  {
    seq = pw_core_sync( core, PW_ID_CORE, seq );
  }

  void clear()
  {
    for ( const CallbackData *data : datas )
    {
      delete data;
    }

    datas.clear();
  }

  pw_main_loop *loop;
  pw_core *core;
  pw_registry *registry;

  pw_node_events nodeEvents = { 0 };
  pw_metadata_events metaEvents = { 0 };

  std::string defaultOutput;
  std::string defaultInput;

  // a sink, a source, or both.
  struct Node
  {
    uint32_t id;                  // SPA_ID_INVALID if it has gone in the meantime
    std::string uid;
    std::string name;
    bool output;
    bool input;
    unsigned int channels;        // that it has, 0 if the server does not say it
    unsigned int formatChannels;  // the most of all its formats
    unsigned int rate;
  };

  std::list<Node> nodes; // each one stays at its place

  int seq = 0;
  bool lost = false; // the server has gone away

  std::vector<CallbackData *> datas;
};

// holds information about a node. allows the node callbacks to access
// information about the associated node.
struct NodeData : CallbackData
{
  NodeData( EventData *eventData, EventData::Node *info, pw_node *node ) :
    eventData(eventData), info(info), node(node) {}

  ~NodeData() override
  {
    spa_hook_remove( &listener );
    pw_proxy_destroy( (pw_proxy *)node );
  }

  EventData *eventData;

  EventData::Node *info;

  pw_node *node;

  bool asked = false; // for the formats

  spa_hook listener = {};
};

// no actual information is stored here, just the necessary internal objects
// described above.
struct MetaData : CallbackData
{
  MetaData( EventData *eventData, pw_metadata *meta ) :
    eventData(eventData), meta(meta) {}

  ~MetaData() override
  {
    spa_hook_remove( &listener );
    pw_proxy_destroy( (pw_proxy *)meta );
  }

  EventData *eventData;

  pw_metadata *meta;

  spa_hook listener = {};
};

// this callback runs after all the other callbacks have been executed,
// signaling the main loop function to return. only runs when probing devices.
void coreEvent( void *data, uint32_t id, int seq )
{
  EventData *eventData = (EventData *)data;

  if ( id == PW_ID_CORE && seq == eventData->seq )
  {
    pw_main_loop_quit( eventData->loop );
  }
}

// this callback runs if the server ends or the connection to it breaks. no
// answer comes any more then. only runs when probing devices.
void coreLost( void *data, uint32_t id, int /*seq*/, int /*result*/, const char * /*message*/ )
{
  EventData *eventData = (EventData *)data;

  // an error of another object is one that was removed in the meantime.
  if ( id == PW_ID_CORE )
  {
    eventData->lost = true;

    pw_main_loop_quit( eventData->loop );
  }
}

// this callback runs if something has gone away while the list is made. only
// runs when probing devices.
void registryGone( void *data, uint32_t id )
{
  EventData *eventData = (EventData *)data;

  // the server gives this number to another one after that.
  for ( EventData::Node &node : eventData->nodes )
  {
    if ( node.id == id )
    {
      node.id = SPA_ID_INVALID;
    }
  }
}

// this callback runs first when connecting to the PipeWire server,
// orchestrating the other necessary callbacks. only runs when probing devices.
void registryEvent( void *data, uint32_t id, uint32_t /*permissions*/,
                    const char *type, uint32_t /*version*/, const spa_dict *props )
{
  EventData *eventData = (EventData *)data;

  if ( !strcmp( type, PW_TYPE_INTERFACE_Node ) )
  {
    const char *name = props ? spa_dict_lookup( props, PW_KEY_NODE_NAME ) : nullptr;
    const char *media = props ? spa_dict_lookup( props, PW_KEY_MEDIA_CLASS ) : nullptr;
    const std::string kind = media ? media : "";

    const bool output = kind.find( "Audio/Sink" ) == 0 || kind == "Audio/Duplex";
    const bool input = kind.find( "Audio/Source" ) == 0 || kind == "Audio/Duplex";

    // "Audio/Source/Internal" is behind another node of the same device, which
    // is better. a stream can only ask for a node that has a name.
    if ( !name || !*name || ( !output && !input ) || kind.find( "/Internal" ) != std::string::npos )
    {
      return;
    }

    pw_node *node = (pw_node *)pw_registry_bind( eventData->registry, id, type, PW_VERSION_NODE, 0 );

    if ( !node )
    {
      return;
    }

    const char *description = spa_dict_lookup( props, PW_KEY_NODE_DESCRIPTION );
    const char *nick = spa_dict_lookup( props, PW_KEY_NODE_NICK );

    eventData->nodes.push_back( { id, name, description ? description : nick ? nick : name, output, input, 0, 0, 0 } );

    NodeData *nodeData = new NodeData( eventData, &eventData->nodes.back(), node );

    pw_node_add_listener( node, &nodeData->listener, &eventData->nodeEvents, nodeData );

    eventData->datas.push_back( nodeData );
    eventData->sync();
  }

  else if ( !strcmp( type, PW_TYPE_INTERFACE_Metadata ) )
  {
    pw_metadata *meta = (pw_metadata *)pw_registry_bind( eventData->registry, id, type, PW_VERSION_METADATA, 0 );

    if ( !meta )
    {
      return;
    }

    MetaData *metaData = new MetaData( eventData, meta );

    pw_metadata_add_listener( meta, &metaData->listener, &eventData->metaEvents, metaData );

    eventData->datas.push_back( metaData );
    eventData->sync();
  }
}

// helper for extracting the default input/output node names, which are
// reported as JSON by PipeWire. only uses what PipeWire 1.0 has as well.
std::string jsonGetName( const char *json )
{
  if ( !json )
  {
    return "";
  }

  spa_json iter, sub;

  spa_json_init( &iter, json, strlen( json ) );

  if ( spa_json_enter_object( &iter, &sub ) <= 0 )
  {
    return "";
  }

  char key[256];

  while ( spa_json_get_string( &sub, key, sizeof( key ) ) > 0 )
  {
    if ( !strcmp( key, "name" ) )
    {
      char name[1024];

      return spa_json_get_string( &sub, name, sizeof( name ) ) > 0 ? name : "";
    }

    const char *value;

    if ( spa_json_next( &sub, &value ) <= 0 )
    {
      break;
    }
  }

  return "";
}

// this callback is used to identify the default input and output devices,
// which are not reported during the device or node info callbacks. only runs
// when probing devices.
int metaProperty( void *data, uint32_t /*subject*/, const char *key,
                  const char * /*type*/, const char *value )
{
  MetaData *metaData = (MetaData *)data;

  // no key means that all of them were removed.
  if ( !key )
  {
    return 0;
  }

  if ( !strcmp( key, "default.audio.source" ) )
  {
    metaData->eventData->defaultInput = jsonGetName( value );
  }

  else if ( !strcmp( key, "default.audio.sink" ) )
  {
    metaData->eventData->defaultOutput = jsonGetName( value );
  }

  return 0;
}

// this callback runs for each sink and source once it is identified, and again
// if something about it changes. it requests the formats. only runs when
// probing devices.
void nodeInfo( void *data, const pw_node_info *info )
{
  NodeData *nodeData = (NodeData *)data;

  // only what has changed is there.
  uint32_t channels = 0;

  if ( info->props && spa_atou32( spa_dict_lookup( info->props, PW_KEY_AUDIO_CHANNELS ), &channels, 10 ) )
  {
    nodeData->info->channels = channels;
  }

  if ( !nodeData->asked )
  {
    nodeData->asked = true;

    pw_node_enum_params( nodeData->node, nodeData->eventData->seq,
                         SPA_PARAM_EnumFormat, 0, -1, nullptr );

    nodeData->eventData->sync();
  }
}

// this callback runs for each format of a node. only runs when probing devices.
void nodeParam( void *data, int /*seq*/, uint32_t id, uint32_t /*index*/, uint32_t /*next*/,
                const spa_pod *param )
{
  NodeData *nodeData = (NodeData *)data;

  uint32_t type = SPA_MEDIA_TYPE_unknown, subtype = SPA_MEDIA_SUBTYPE_unknown;

  if ( id != SPA_PARAM_EnumFormat || !param || spa_format_parse( param, &type, &subtype ) < 0 ||
       type != SPA_MEDIA_TYPE_audio || subtype != SPA_MEDIA_SUBTYPE_raw )
  {
    return;
  }

  // one number, or a list or a range of them.
  if ( const spa_pod_prop *prop = spa_pod_find_prop( param, nullptr, SPA_FORMAT_AUDIO_channels ) )
  {
    uint32_t count = 0, choice = SPA_CHOICE_None;

    const spa_pod *values = spa_pod_get_values( &prop->value, &count, &choice );

    if ( SPA_POD_TYPE( values ) == SPA_TYPE_Int && SPA_POD_BODY_SIZE( values ) == sizeof( int32_t ) )
    {
      const int32_t *channels = (const int32_t *)SPA_POD_BODY_CONST( values );

      for ( uint32_t i = 0; i < count; i++ )
      {
        nodeData->info->formatChannels = std::max( nodeData->info->formatChannels, (unsigned int)std::max( channels[i], 0 ) );
      }
    }
  }

  int32_t rate = 0;

  // the server may leave the choice of the rate open, so there is none.
  if ( spa_pod_parse_object( param, SPA_TYPE_OBJECT_Format, nullptr, SPA_FORMAT_AUDIO_rate, SPA_POD_Int( &rate ) ) >= 0 && rate > 0 )
  {
    nodeData->info->rate = rate;
  }
}

RtApiPipe :: RtApiPipe()
{
  usesWorker_ = true;

  inputEvents.version = PW_VERSION_STREAM_EVENTS;
  inputEvents.process = processInput;
  inputEvents.add_buffer = inputAddBuffer;
  inputEvents.state_changed = stateChanged;
  
  outputEvents.version = PW_VERSION_STREAM_EVENTS;
  outputEvents.process = processOutput;
  outputEvents.add_buffer = outputAddBuffer;
  outputEvents.state_changed = stateChanged;

  registryEvents.version = PW_VERSION_REGISTRY_EVENTS;
  registryEvents.global = globalFound;
  registryEvents.global_remove = globalRemoved;

  linkEvents.version = PW_VERSION_LINK_EVENTS;
  linkEvents.info = linkInfo;

  coreEvents.version = PW_VERSION_CORE_EVENTS;
  coreEvents.done = registryDone;
  coreEvents.error = coreError;

  pw_init( nullptr, nullptr );
}

RtApiPipe :: ~RtApiPipe()
{
  detachGuard();

  if ( stream_.state == STREAM_RUNNING )
  {
    stopStream();
  }

  if ( stream_.state != STREAM_CLOSED )
  {
    closeStream();
  }

  pw_deinit();
}

void RtApiPipe :: deviceIsLost()
{
  lost = true;

  reportLostDevice( guard_, guard_->stream );
}

// these run on the thread of the main loop, which closeStream() stops. the
// streams of a removed device are not of use any more, and the session manager
// was asked not to link them to another one. a device can also lose only its
// sink or its source, for example when it gets another profile.
void RtApiPipe :: globalFound( void *data, uint32_t id, uint32_t /*permissions*/,
                               const char *type, uint32_t /*version*/, const spa_dict *props )
{
  RtApiPipe *api = (RtApiPipe *)data;

  if ( !strcmp( type, PW_TYPE_INTERFACE_Link ) )
  {
    const char *from = props ? spa_dict_lookup( props, PW_KEY_LINK_OUTPUT_NODE ) : nullptr;
    const char *to = props ? spa_dict_lookup( props, PW_KEY_LINK_INPUT_NODE ) : nullptr;

    for ( int i = 0; from && to && i < 2; i++ )
    {
      const uint32_t own = strtoul( i ? to : from, nullptr, 10 ), other = strtoul( i ? from : to, nullptr, 10 );
      pw_stream *stream = i ? api->input : api->output;

      if ( !stream || own != pw_stream_get_node_id( stream ) )
      {
        continue;
      }

      if ( pw_proxy *proxy = (pw_proxy *)pw_registry_bind( api->registry, id, type, PW_VERSION_LINK, 0 ) )
      {
        Link &link = api->links[id];

        link = { api, i, other, false, proxy, {} };
        pw_link_add_listener( (pw_link *)proxy, &link.listener, &api->linkEvents, &link );
      }

      // the session manager can put a filter in front of the device, which is a
      // sink or a source itself. a program that only listens is none.
      if ( other == api->nodeId[i] || ( api->home[i] == SPA_ID_INVALID && api->devices[i].count( other ) ) )
      {
        api->home[i] = other;
      }

      break;
    }

    api->checkLinks();

    return;
  }

  if ( strcmp( type, PW_TYPE_INTERFACE_Node ) )
  {
    return;
  }

  const char *name = props ? spa_dict_lookup( props, PW_KEY_NODE_NAME ) : nullptr;
  const char *media = props ? spa_dict_lookup( props, PW_KEY_MEDIA_CLASS ) : nullptr;
  const std::string kind = media ? media : "";

  if ( kind.find( "Audio/Sink" ) == 0 || kind == "Audio/Duplex" )
  {
    api->devices[0].insert( id );
  }

  if ( kind.find( "Audio/Source" ) == 0 || kind == "Audio/Duplex" )
  {
    api->devices[1].insert( id );
  }

  for ( int i = 0; i < 2; i++ )
  {
    // a sink and a source can have the same name.
    if ( ( i ? api->input : api->output ) && api->nodeId[i] == SPA_ID_INVALID &&
         name && api->openedNode[i] == name && api->devices[i].count( id ) )
    {
      api->nodeId[i] = id;
    }
  }
}

// the server answers only when the main loop runs, from the first start on. a
// device that was removed between the last list of the devices and that start is
// not in its list, and there is no notice for it.
void RtApiPipe :: registryDone( void *data, uint32_t id, int seq )
{
  RtApiPipe *api = (RtApiPipe *)data;

  if ( id == PW_ID_CORE && seq == api->registrySync &&
       ( ( api->output && api->nodeId[0] == SPA_ID_INVALID ) || ( api->input && api->nodeId[1] == SPA_ID_INVALID ) ) )
  {
    api->deviceIsLost();
  }
}

void RtApiPipe :: globalRemoved( void *data, uint32_t id )
{
  RtApiPipe *api = (RtApiPipe *)data;

  api->devices[0].erase( id );
  api->devices[1].erase( id );

  const auto link = api->links.find( id );

  if ( ( api->output && id == api->nodeId[0] ) || ( api->input && id == api->nodeId[1] ) )
  {
    api->deviceIsLost();
  }

  else if ( link != api->links.end() )
  {
    api->removeLink( link );
    api->checkLinks();
  }
}

void RtApiPipe :: coreError( void *data, uint32_t id, int /*seq*/, int result, const char * /*message*/ )
{
  RtApiPipe *api = (RtApiPipe *)data;

  // the connection to the server is gone, and the streams with it.
  if ( id == PW_ID_CORE && result == -EPIPE )
  {
    api->deviceIsLost();
  }
}

void RtApiPipe :: removeLink( std::map<uint32_t, Link>::iterator link )
{
  spa_hook_remove( &link->second.listener );
  pw_proxy_destroy( link->second.proxy );
  links.erase( link );
}

void RtApiPipe :: linkInfo( void *data, const pw_link_info *info )
{
  Link *link = (Link *)data;

  link->broken = info->state == PW_LINK_STATE_ERROR;
  link->api->checkLinks();
}

// true if a direction was connected and is not any more, or could not be. one
// channel is enough, because another program may take away the others.
bool RtApiPipe :: isAway() const
{
  for ( int i = 0; i < 2; i++ )
  {
    bool there = !( i ? input : output ) || ( home[i] == SPA_ID_INVALID && !failed );

    for ( const auto &link : links )
    {
      there = there || ( link.second.direction == i && link.second.node == home[i] && !link.second.broken );
    }

    if ( !there )
    {
      return true;
    }
  }

  return false;
}

// a stream without its connection is silent, or plays somewhere else, and the
// session manager does not always connect it again. when the session manager
// itself starts again, that takes a moment, which is no loss as long as the
// sink or source stays. those of a sound card go with it, and that is one.
// a stream that is stopped needs no connection: the time begins with its start.
void RtApiPipe :: checkLinks( bool again )
{
  const bool away = isAway();

  if ( away == waiting && !again )
  {
    return;
  }

  if ( !away )
  {
    failed = false;
  }

  timespec time = {}; // zero stops it
  time.tv_sec = away ? 3 : 0;
  waiting = away;

  pw_loop_update_timer( pw_thread_loop_get_loop( loop ), timer, &time, nullptr, false );
}

void RtApiPipe :: awayTooLong( void *data, uint64_t /*expirations*/ )
{
  RtApiPipe *api = (RtApiPipe *)data;

  if ( api->stream_.state == STREAM_RUNNING && api->isAway() )
  {
    api->deviceIsLost();
  }
}

// the session manager removes a stream that it cannot connect to the device
// that the stream has asked for. an error can pass.
void RtApiPipe :: stateChanged( void *data, pw_stream_state /*old*/, pw_stream_state state, const char * /*error*/ )
{
  RtApiPipe *api = (RtApiPipe *)data;

  if ( state == PW_STREAM_STATE_UNCONNECTED )
  {
    api->deviceIsLost();
  }

  else if ( state == PW_STREAM_STATE_ERROR )
  {
    api->failed = true;
    api->checkLinks();
  }
}

void RtApiPipe :: closeStream( void )
{
  if ( guard_->inCallback() ) // this thread would wait for its own end
  {
    errorText_ = "RtApiPipe::closeStream(): the stream cannot be closed by its own callback.";

    error( RTAUDIO_WARNING );

    return;
  }

  StreamLock lock( guard_ );

  if ( stream_.state == STREAM_CLOSED )
  {
    errorText_ = "RtApiPipe::closeStream(): no open stream to close!";

    error( RTAUDIO_WARNING );

    return;
  }

  // the main loop thread must not run any more, and must not be locked while
  // it is stopped. a stream that failed to open has only some of these.
  pw_thread_loop_stop( loop );

  // this changes the state of the streams, which is no loss.
  if ( input )
  {
    spa_hook_remove( &inputListener );
    pw_stream_destroy( input );
  }

  if ( output )
  {
    spa_hook_remove( &outputListener );
    pw_stream_destroy( output );
  }

  while ( !links.empty() )
  {
    removeLink( links.begin() );
  }

  if ( timer )
  {
    pw_loop_destroy_source( pw_thread_loop_get_loop( loop ), timer );
  }

  if ( registry )
  {
    spa_hook_remove( &registryListener );
    pw_proxy_destroy( (pw_proxy *)registry );
  }

  if ( core )
  {
    spa_hook_remove( &coreListener );
    pw_core_disconnect( core );
  }

  if ( context )
  {
    pw_context_destroy( context );
  }

  pw_thread_loop_destroy( loop );

  staging[0].clear();
  staging[1].clear();
  fifo.setup( 0, 0, 0, 0, false, 0, 0 );

  input = nullptr;
  output = nullptr;
  timer = nullptr;
  registry = nullptr;
  core = nullptr;
  context = nullptr;
  loop = nullptr;

  clearStreamInfo();
}

RtAudioErrorType RtApiPipe :: startStream( void )
{
  StreamLock lock( guard_ );

  // The callback asked for a stop, and the thread for it did not run yet.
  if ( stream_.state == STREAM_STOPPING ) stopStream();

  if ( stream_.state != STREAM_STOPPED )
  {
    if ( stream_.state == STREAM_RUNNING )
    {
      errorText_ = "RtApiPipe::startStream: the stream is already running!";
    }

    else if ( stream_.state == STREAM_STOPPING || stream_.state == STREAM_CLOSED )
    {
      errorText_ = "RtApiPipe::startStream: the stream is stopping or closed!";
    }

    return error( RTAUDIO_WARNING );
  }

  pw_thread_loop_lock( loop );

  if ( lost ) // the thread that closes the stream tells it
  {
    pw_thread_loop_unlock( loop );

    errorText_ = "RtApiPipe::startStream: the device is gone.";
    errorText_.clear(); // it stays for getErrorText()

    return RTAUDIO_DEVICE_DISCONNECT;
  }

  int result = 0;

  fifo.clear(); // the audio threads leave it alone until the stream runs
  stream_.latency[0] = stream_.latency[1] = 0;

  checkLinks( true );

  if ( input && ( result = pw_stream_set_active( input, true ) ) )
  {
    errorText_ = "RtApiPipe::startStream: failed to activate input stream: " + std::string( spa_strerror( result ) );
  }

  else if ( output && ( result = pw_stream_set_active( output, true ) ) )
  {
    errorText_ = "RtApiPipe::startStream: failed to activate output stream: " + std::string( spa_strerror( result ) );
  }

  else
  {
    finishing = -1;
    asked = 0;
    guard_->run++;
    stream_.state = STREAM_RUNNING;
    stream_.callbackInfo.isRunning = true;

    if ( ( result = pw_thread_loop_start( loop ) ) ) // nothing to do after the first time
    {
      stream_.state = STREAM_STOPPED;
      stream_.callbackInfo.isRunning = false;

      errorText_ = "RtApiPipe::startStream: failed to start main loop: " + std::string( spa_strerror( result ) );
    }
  }

  pw_thread_loop_unlock( loop );

  return result ? error( RTAUDIO_SYSTEM_ERROR ) : RTAUDIO_NO_ERROR;
}

RtAudioErrorType RtApiPipe :: stopStream( void )
{
  if ( guard_->inCallback() ) // the same as if the callback returned 1
  {
    asked = std::max( asked.load(), 1 );

    return RTAUDIO_NO_ERROR;
  }

  StreamLock lock( guard_ );

  if ( stream_.state != STREAM_RUNNING && stream_.state != STREAM_STOPPING )
  {
    if ( stream_.state == STREAM_STOPPED )
    {
      errorText_ = "RtApiPipe::stopStream(): the stream is already stopped!";
    }

    else if ( stream_.state == STREAM_CLOSED )
    {
      errorText_ = "RtApiPipe::stopStream(): the stream is closed!";
    }

    return error( RTAUDIO_WARNING );
  }

  return deactivate( true );
}

RtAudioErrorType RtApiPipe :: abortStream( void )
{
  if ( guard_->inCallback() ) // the same as if the callback returned 2
  {
    asked = std::max( asked.load(), 2 );

    return RTAUDIO_NO_ERROR;
  }

  StreamLock lock( guard_ );

  if ( stream_.state != STREAM_RUNNING )
  {
    if ( stream_.state == STREAM_STOPPED )
    {
      errorText_ = "RtApiPipe::abortStream(): the stream is already stopped!";
    }
    
    else if ( stream_.state == STREAM_STOPPING || stream_.state == STREAM_CLOSED )
    {
      errorText_ = "RtApiPipe::abortStream(): the stream is stopping or closed!";
    }

    return error( RTAUDIO_WARNING );
  }

  return deactivate( false );
}

// stops the streams. the main loop runs on until the stream is closed: the
// server waits for its answers, and until then nobody else can use the device.
RtAudioErrorType RtApiPipe :: deactivate( bool flush )
{
  stream_.state = STREAM_STOPPING;

  pw_thread_loop_lock( loop );

  int result = 0;

  for ( pw_stream *stream : { input, output } )
  {
    const std::string name = stream == input ? "input" : "output";

    if ( !stream || result )
    {
      continue;
    }

    if ( ( result = pw_stream_set_active( stream, false ) ) )
    {
      errorText_ = "RtApiPipe::stopStream: failed to deactivate " + name + " stream: " + std::string( spa_strerror( result ) );
    }

    else if ( flush && ( result = pw_stream_flush( stream, false ) ) )
    {
      errorText_ = "RtApiPipe::stopStream: failed to flush " + name + " stream: " + std::string( spa_strerror( result ) );
    }
  }

  pw_thread_loop_unlock( loop );

  if ( result )
  {
    errorText_.clear();

    return RTAUDIO_SYSTEM_ERROR;
  }

  // the server can ask for a few more cycles, but no callback begins in them.
  while ( guard_->calling[0] || guard_->calling[1] )
  {
    std::this_thread::sleep_for( std::chrono::milliseconds( 1 ) );
  }

  stream_.state = STREAM_STOPPED;
  stream_.callbackInfo.isRunning = false;

  return RTAUDIO_NO_ERROR;
}

void RtApiPipe :: Staging :: reserve( size_t size )
{
  if ( size <= capacity )
  {
    return;
  }

  char *larger = (char *)calloc( size, 1 );

  if ( !larger )
  {
    return;
  }

  if ( data )
  {
    // the audio callback may still use it.
    old.push_back( data );
  }

  data = larger;
  capacity = size;
}

void RtApiPipe :: Staging :: clear()
{
  for ( char *buffer : old )
  {
    free( buffer );
  }

  free( data );

  old.clear();
  data = nullptr;
  capacity = 0;
}

// these callbacks run when an internal buffer is allocated for a stream. our
// own buffers cannot be allocated when the stream is created, because PipeWire
// may request a larger buffer size than expected as the program runs.
void RtApiPipe :: inputAddBuffer( void *data, pw_buffer *buffer )
{
  RtApiPipe *api = (RtApiPipe *)data;

  if ( !api->output && !api->stream_.deviceInterleaved[1] )
  {
    api->staging[1].reserve( (size_t)buffer->buffer->datas[0].maxsize * buffer->buffer->n_datas );
  }
}

void RtApiPipe :: outputAddBuffer( void *data, pw_buffer *buffer )
{
  RtApiPipe *api = (RtApiPipe *)data;

  if ( !api->stream_.deviceInterleaved[0] )
  {
    api->staging[0].reserve( (size_t)buffer->buffer->datas[0].maxsize * buffer->buffer->n_datas );
  }
}

// true if the user's callback must not be called any more.
bool RtApiPipe :: finished()
{
  if ( stream_.state != STREAM_RUNNING )
  {
    return true;
  }

  if ( finishing > 0 && --finishing == 0 )
  {
    stopFromCallback();
  }

  return finishing >= 0;
}

// the stream cannot be stopped from here, because that waits for this thread.
void RtApiPipe :: handleResult( int result )
{
  result = std::max( result, asked.exchange( 0 ) );

  if ( result == 1 )
  {
    finishing = output ? 2 : 0;
  }

  if ( result == 2 || ( result == 1 && !output ) )
  {
    finishing = 0;

    stopFromCallback();
  }
}

// the nanoseconds between the clock of the graph and the first frame that the
// stream takes or gives: the way to the device, what waits in the resampler,
// and what waits in the queue of the stream.
static double pipeDelay( const pw_time &time, unsigned int sampleRate )
{
  return ( time.rate.denom ? (double) time.delay * time.rate.num * 1e9 / time.rate.denom : 0 ) +
         (double) ( time.buffered + time.queued ) * 1e9 / sampleRate;
}

RtAudio::StreamTimestamps RtApiPipe :: getStreamTimestamps( void ) const
{
  return guard_->readTimes( [this]( RtAudio::StreamTimestamps &times )
  {
    pw_time time = {};

    if ( output && pw_stream_get_time_n( output, &time, sizeof( time ) ) == 0 && time.now > 0 )
    {
      setTime( times.hasOutputTime, times.outputTime, time.now, pipeDelay( time, stream_.sampleRate ) );
    }

    // the input of a duplex stream was taken before this callback.
    if ( input && output )
    {
      setTime( times.hasInputTime, times.inputTime, inputMark.time, inputMark.offset );
    }

    else if ( input && pw_stream_get_time_n( input, &time, sizeof( time ) ) == 0 && time.now > 0 )
    {
      setTime( times.hasInputTime, times.inputTime, time.now, -pipeDelay( time, stream_.sampleRate ) );
    }
  } );
}

// not while the callbacks run.
void RtApiPipe :: Fifo :: setup( size_t frames, RtAudioFormat sampleFormat, size_t sampleSize, size_t count, bool noninterleaved, unsigned int sampleRate, size_t wanted )
{
  rate = sampleRate;
  asked = wanted;
  capacity = frames;
  format = sampleFormat;
  size = sampleSize;
  channels = count;
  planar = noninterleaved;
  data.assign( frames * size * channels, 0 );
  block.assign( frames * size * channels, 0 );
  heard.assign( channels, 0 );
  held.assign( channels, 0 );
  fade = sampleRate / 200;
  clear();
}

void RtApiPipe :: Fifo :: clear()
{
  written = read = last = marked = 0;
  usual = turns = filled = given = 0;
  full = resampled = begun = false;
  quiet = true;
  reserve = limit = silent = 0;
  fading = faded = 0;
  std::fill( heard.begin(), heard.end(), 0 );
  latency = 0;
}

void RtApiPipe :: Fifo :: copy( char *to, size_t toFrames, size_t toPlace, const char *from, size_t fromFrames, size_t fromPlace, size_t frames )
{
  const size_t step = planar ? size : size * channels;

  for ( size_t i = 0; frames && i < ( planar ? channels : 1 ); i++ )
  {
    memcpy( to + ( i * toFrames + toPlace ) * step, from + ( i * fromFrames + fromPlace ) * step, frames * step );
  }
}

// of a sample in a buffer with room for so many frames, in bytes.
size_t RtApiPipe :: Fifo :: place( size_t frame, size_t channel, size_t frames ) const
{
  return ( planar ? channel * frames + frame : frame * channels + channel ) * size;
}

double RtApiPipe :: Fifo :: sample( const char *from ) const
{
  switch ( format )
  {
    case RTAUDIO_SINT8: return *(const signed char *)from;
    case RTAUDIO_SINT16: return *(const Int16 *)from;
    case RTAUDIO_SINT24: return ( *(S24 *)from ).asInt();
    case RTAUDIO_SINT32: return *(const Int32 *)from;
    case RTAUDIO_FLOAT32: return *(const Float32 *)from;
    default: return *(const Float64 *)from;
  }
}

// so much of this sample, and the rest of the other one.
void RtApiPipe :: Fifo :: blend( char *to, double other, double part ) const
{
  const double value = sample( to ) * part + other * ( 1 - part );

  switch ( format )
  {
    case RTAUDIO_SINT8: *(signed char *)to = (signed char)std::lround( value ); break;
    case RTAUDIO_SINT16: *(Int16 *)to = (Int16)std::lround( value ); break;
    case RTAUDIO_SINT24: *(S24 *)to = (int)std::lround( value ); break;
    case RTAUDIO_SINT32: *(Int32 *)to = (Int32)std::llround( value ); break;
    case RTAUDIO_FLOAT32: *(Float32 *)to = (Float32)value; break;
    default: *(Float64 *)to = value;
  }
}

// what has no room is lost. that can only be when nobody has taken any for
// long, and pull() leaves out all that waits then.
void RtApiPipe :: Fifo :: push( const spa_buffer &source, size_t frames, const pw_time &time, double offset )
{
  const size_t begin = written;

  if ( frames > capacity - ( begin - read ) )
  {
    full = true;

    return;
  }

  if ( !frames )
  {
    return;
  }

  // the clock of the graph has the rate of the graph.
  resampled = time.rate.denom != (uint64_t)time.rate.num * rate;

  const size_t place = begin % capacity, first = std::min( frames, capacity - place );
  const size_t step = planar ? size : size * channels;

  for ( size_t i = 0; i < ( planar ? channels : 1 ); i++ )
  {
    char *target = data.data() + i * capacity * step;

    if ( i < source.n_datas && source.datas[i].data )
    {
      const char *samples = (const char *)source.datas[i].data;

      memcpy( target + place * step, samples, first * step );
      memcpy( target, samples + first * step, ( frames - first ) * step );
    }

    else
    {
      memset( target + place * step, 0, first * step );
      memset( target, 0, ( frames - first ) * step );
    }
  }

  const size_t count = marked;

  marks[count % 256] = { begin, time.now, offset };
  marked = count + 1;
  last = frames;
  written = begin + frames;
}

// the server makes cycles of the next lower power of two for the size asked for,
// as long as its settings do not say something else. it counts the frames in its
// own rate: 480 frames at 44100 Hz are 522 at 48000 Hz, so the cycle has 512, or
// 471 of the stream.
static size_t pipeCycle( size_t asked, unsigned int rate, const pw_time &time )
{
  const double server = time.rate.num && time.rate.denom ? (double) time.rate.denom / time.rate.num : rate;

  double cycle = 1;

  while ( 2 * cycle <= asked * server / rate )
  {
    cycle *= 2;
  }

  return (size_t) std::ceil( cycle * rate / server );
}

// goes over from the last frame before silence, or in it, to this part of the block.
void RtApiPipe :: Fifo :: soften( size_t frames, size_t done, size_t part )
{
  for ( size_t i = 0; i < part && faded < fading; i++ )
  {
    faded++;

    for ( size_t c = 0; c < channels; c++ )
    {
      blend( block.data() + place( done + i, c, frames ), held[c], (double)faded / fading );
    }
  }
}

// puts the next frames into the block, and returns the time of the first one.
// "time" is that of the output in this cycle.
//
// what waits after both directions have run should be enough for the next
// cycle, because its output can come before its input. silence goes ahead for
// that at the start. another program can make the cycles shorter than the
// stream has asked for, and they get longer when it ends, so the reserve is
// never less than that. when the cycles get shorter, it stays as it is: leaving
// something out would be a gap.
//
// later, silence goes in only where input is lost, as much as is lost, when fewer
// frames wait than this cycle takes, or to fill the reserve again while the sound
// is silent anyway. frames are left out only when more than two cycles too much
// wait, each not shorter than the stream has asked for.
//
// - an input that is only late changes nothing.
// - the input of a cycle is lost: the output ran in a cycle for which there is no
//   input with its time. what it took there is what is lost. both directions get
//   the same time in a cycle, so this needs no guess. but an input can be late,
//   by one cycle, and has the time of the next one then. so the last cycle
//   without an input only counts when two more inputs have come after the one
//   behind the hole, and the cycle of the second one is over. if one of them has
//   the time of the one before it, that one was late, and nothing more is lost.
//   if this is known when the sound gets to the hole, silence takes the place
//   of what is lost, and the latency stays. that takes a reserve of four cycles,
//   and no more than 200, as only so many times are looked at. otherwise the
//   sound goes on without silence, which would be another gap later. less waits
//   from then on, until frames are missing, and then the whole reserve goes in.
//   two cases have the same times as a loss. as many late inputs in a row as the
//   reserve holds cycles get silence, too. and when an input is late and the next
//   one is lost, the silence comes before the late one and not after it.
// - the output of a cycle is missed: one cycle more waits from then on.
RtApiPipe::Fifo::Mark RtApiPipe :: Fifo :: pull( size_t frames, const pw_time &time )
{
  Mark result = { 0, 0, 0 };

  if ( !frames )
  {
    return result;
  }

  const long long now = time.now;

  if ( time.rate.denom || !usual )
  {
    usual = pipeCycle( asked, rate, time );
  }

  size_t begin = read;

  // the output stood still, and all that waits is old.
  if ( full.exchange( false ) )
  {
    begin = written;
    begun = false;
    silent = 0;
  }

  const size_t end = written;

  // the time of the newest frames says if they are those of this cycle. the other
  // thread can put more in meanwhile, which do not count yet.
  size_t newest = marked;

  while ( newest > 0 && (std::ptrdiff_t)( marks[( newest - 1 ) % 256].frame - end ) >= 0 )
  {
    newest--;
  }

  const bool any = begin != end;
  const bool came = any && ( now == 0 || marks[( newest - 1 ) % 256].time == now );

  // two outputs with one time: the first was late, and is one of the cycle before,
  // and so are those in a row before it.
  long long latest = now;

  for ( size_t k = turns; now && k > 0 && k + 200 > turns; k-- )
  {
    Mark &output = taken[( k - 1 ) % 256];

    if ( output.time <= latest - (long long)( k < turns ? output.frame * 0.25e9 / rate : 1 ) )
    {
      break;
    }

    output.time -= (long long)( output.frame * 1e9 / rate );
    latest = output.time;
  }

  taken[turns++ % 256] = { frames, now, 0 };

  // what the output has taken in the cycles after an input of this length and
  // before a time, without the last ones, and the least that is surely lost then.
  struct Missing { size_t all, sure, cycles; };

  const auto missing = [&]( long long input, size_t length, long long before, size_t late )
  {
    Missing sum = { 0, 0, 0 };

    for ( size_t k = turns; k > 0 && k + 200 > turns; k-- )
    {
      const Mark &output = taken[( k - 1 ) % 256];

      if ( output.time <= input + (long long)( std::max( (double)length - 0.5 * output.frame, 0.25 * length ) * 1e9 / rate ) )
      {
        break;
      }

      // the time of one that was late is not exact.
      if ( output.time + (long long)( output.frame * 0.25e9 / rate ) < before && ++sum.cycles > late )
      {
        sum.all += output.frame;
        sum.sure += sum.cycles > 1 ? output.frame : 0;
      }
    }

    return sum;
  };

  size_t count = 0, late = 0; // holes, and inputs that came late
  size_t proven = 0, lost = 0; // frames of the silence that is still to come, and of all the input that seems lost
  size_t room = 0; // what the reserve lacks

  // from the newest input back to the first one that still waits.
  for ( size_t i = newest; i > 1 && i + 200 > newest; i-- )
  {
    const Mark &mark = marks[( i - 1 ) % 256], &before = marks[( i - 2 ) % 256];

    if ( (std::ptrdiff_t)( mark.frame - begin ) < 0 )
    {
      break;
    }

    if ( !mark.time || !before.time )
    {
      continue;
    }

    if ( mark.time == before.time )
    {
      late++; // this one is on time, so one before it was not
      continue;
    }

    const size_t length = mark.frame - before.frame;
    const double jump = (double)( mark.time - before.time ) * rate / 1e9 - (double)length;

    if ( jump < 4 )
    {
      continue; // as it should be. no cycle is as short as that
    }

    const Missing none = missing( before.time, length, mark.time, 0 );

    // the output did not run either, or each direction has a clock of its own.
    if ( !none.all || 2 * jump < (double)none.all )
    {
      continue;
    }

    const Missing here = missing( before.time, length, mark.time, late );
    const bool sure = i + 2 <= newest && marks[( i + 1 ) % 256].time < now;
    const size_t had = mark.frame + 1 == filled ? given : 0, gap = sure ? here.all : here.sure;

    late -= std::min( late, none.cycles );
    lost += here.all - std::min( here.all, had );

    if ( gap > had )
    {
      holes[count++] = { mark.frame, gap - had };
      proven += gap - had;
    }
  }

  // also when no input has come after the hole yet.
  if ( newest && marks[( newest - 1 ) % 256].time )
  {
    lost += missing( marks[( newest - 1 ) % 256].time, last, now, 0 ).all;
  }

  if ( begun || any )
  {
    const size_t cycle = std::max( usual, std::max<size_t>( frames, last ) ), wanted = cycle + ( resampled ? 8 : 0 );
    const size_t waiting = end - begin + silent;

    // what will wait when both directions have run. less than nothing if the input is late.
    std::ptrdiff_t left = (std::ptrdiff_t)waiting - (std::ptrdiff_t)( came ? frames : 0 );
    size_t excess = 0;

    // what is lost gets silence later in this block, or in one after it.
    const size_t coming = std::min( proven, limit - std::min( limit, (size_t)std::max<std::ptrdiff_t>( left, 0 ) ) );

    // in the place of lost input, no more silence goes in than what is lost.
    const bool refill = quiet && begin + 1 != filled && left + (std::ptrdiff_t)lost < (std::ptrdiff_t)wanted;

    if ( !begun || waiting + coming < frames || refill )
    {
      if ( left < (std::ptrdiff_t)wanted )
      {
        silent += wanted - left;
        left = wanted;
      }

      excess = left - wanted; // only before the first sound
      limit = reserve = wanted;
      begun = true;
    }

    else
    {
      // longer cycles only need a larger reserve if as much waits already. there
      // was no silence for them otherwise, and the reserve is as it was.
      limit = std::max( limit, std::min( wanted, (size_t)std::max<std::ptrdiff_t>( left, 0 ) ) );

      if ( left > (std::ptrdiff_t)( limit + 2 * cycle ) )
      {
        excess = left - wanted;
        limit = reserve = wanted;
      }
    }

    if ( excess )
    {
      const size_t unheard = std::min( excess, silent ), out = std::min( excess - unheard, end - begin );

      silent -= unheard;
      begin += out;
      left -= unheard + out;
    }

    // an input that is late is not a change.
    left = std::max<std::ptrdiff_t>( left, 0 );

    // no more silence than the reserve lacks.
    room = limit - std::min( limit, (size_t)left );

    // the frames before a hole are heard as late as ever.
    left += std::min( lost, room );
    latency = (double)std::max( (size_t)left, reserve );
    reserve = left;
  }

  const size_t step = planar ? size : size * channels;
  bool found = false;

  for ( size_t done = 0, part; done < frames; done += part )
  {
    // holes in frames that were left out are gone.
    while ( count && (std::ptrdiff_t)( holes[count - 1].frame - begin ) < 0 )
    {
      count--;
    }

    if ( count && begin == holes[count - 1].frame )
    {
      const size_t gap = std::min( holes[--count].gap, room );

      if ( gap )
      {
        given = gap + ( filled == begin + 1 ? given : 0 );
        filled = begin + 1;
        silent += gap;
        room -= gap;
      }
    }

    const bool silence = silent || begin == end;

    if ( silence != quiet )
    {
      for ( size_t c = 0; c < channels; c++ )
      {
        held[c] = done ? sample( block.data() + place( done - 1, c, frames ) ) : heard[c];
      }

      fading = std::min( fade, frames );
      faded = 0;
      quiet = silence;
    }

    if ( quiet )
    {
      part = silent ? std::min( silent, frames - done ) : frames - done;
      silent -= std::min( silent, part );

      for ( size_t i = 0; i < ( planar ? channels : 1 ); i++ )
      {
        memset( block.data() + ( i * frames + done ) * step, 0, part * step );
      }

      soften( frames, done, part );

      continue;
    }

    part = std::min( std::min( ( count ? holes[count - 1].frame : end ) - begin, frames - done ), capacity - begin % capacity );
    copy( block.data(), frames, done, data.data(), capacity, begin % capacity, part );

    soften( frames, done, part );

    // the last one that is not after these frames. an old one can be written
    // over, but not one of frames that still wait. an input that is late already
    // gets the time of the next cycle, but its frames came before those of the
    // next input.
    double late = 0;

    for ( size_t i = newest; !found && i > 0 && i + 200 > newest; i-- )
    {
      const Mark &mark = marks[( i - 1 ) % 256], &next = marks[i % 256];

      if ( i < newest && mark.time )
      {
        const double length = (double)( next.frame - mark.frame ) * 1e9 / rate;

        late += (double)( mark.time - next.time ) + length;
        late = late > length / 2 ? late : 0;
      }

      if ( (std::ptrdiff_t)( begin - mark.frame ) >= 0 )
      {
        result = mark;
        result.offset += ( (double)( begin - mark.frame ) - (double)done ) * 1e9 / rate - late;
        found = true;
      }
    }

    found = true;
    begin += part;
  }

  for ( size_t c = 0; c < channels; c++ )
  {
    heard[c] = sample( block.data() + place( frames - 1, c, frames ) );
  }

  if ( any )
  {
    latency -= marks[( newest - 1 ) % 256].offset * rate / 1e9; // the way from the device
  }

  read = begin;

  return result;
}

// this is the audio callback for input streams. if an output stream exists,
// this callback writes the input data into a separate buffer that will be read
// by the upcoming output callback. otherwise, it calls the user's audio
// callback with the input data.
void RtApiPipe :: processInput( void *data )
{
  RtApiPipe *api = (RtApiPipe *)data;

  CallbackScope scope( *api->guard_, 1 ); // perhaps not the thread of the output
  RunScope scopeOfRun( *api->guard_, api->stream_.state, api->guard_->run, 1 );
  const bool runs = scopeOfRun.runs(); // or this cycle comes after a stop

  pw_buffer *input = pw_stream_dequeue_buffer( api->input );

  if ( !input )
  {
    return;
  }

  if ( !runs )
  {
    pw_stream_queue_buffer( api->input, input );

    return;
  }

  const spa_buffer &source = *input->buffer;
  Staging &staging = api->staging[1];

  const size_t size = api->formatBytes( api->stream_.deviceFormat[1] );
  const size_t stride = size * api->stream_.nDeviceChannels[1];
  const bool planar = !api->stream_.deviceInterleaved[1];

  size_t frames = source.datas[0].data ? source.datas[0].chunk->size / ( planar ? size : stride ) : 0;
  void *samples = source.datas[0].data;

  if ( !api->output && planar )
  {
    // in this order: a larger buffer can come at any moment.
    frames = std::min( frames, staging.capacity / stride );
    char *target = staging.data;
    samples = target;

    const size_t channels = std::min<size_t>( source.n_datas, api->stream_.nDeviceChannels[1] );

    for ( size_t i = 0; frames && i < channels; i++ )
    {
      memcpy( target + i * frames * size, source.datas[i].data, frames * size );
    }
  }

  int result = 0;

  if ( api->output )
  {
    pw_time time = {};

    if ( pw_stream_get_time_n( api->input, &time, sizeof( time ) ) != 0 )
    {
      time = {};
    }

    api->fifo.push( source, frames, time, -pipeDelay( time, api->stream_.sampleRate ) );
  }

  else if ( frames && !api->finished() )
  {
    CallbackInfo &info = api->stream_.callbackInfo;

    TimesScope times( *api->guard_ );

    result = info.callback( nullptr, samples, frames,
                            api->getStreamTime(), 0,
                            info.userData );

    // the server decides about the number of frames.
    api->stream_.streamTime += (double)frames / api->stream_.sampleRate;
  }

  pw_stream_queue_buffer( api->input, input );

  // the output callback does this for a duplex stream.
  if ( !api->output )
  {
    api->handleResult( result );
  }
}

// this is the audio callback for output streams. since it runs second for
// duplex streams, it always calls the user's audio callback regardless of
// whether or not an input stream exists; the contents of the input buffer are
// either null or were put into the fifo by the input stream callback. note that
// "runs second" is just a conceptual ordering enforced by this API; both
// callbacks run once in each cycle, but in any order, and perhaps on two threads.
void RtApiPipe :: processOutput( void *data )
{
  RtApiPipe *api = (RtApiPipe *)data;

  CallbackScope scope( *api->guard_ );
  RunScope scopeOfRun( *api->guard_, api->stream_.state, api->guard_->run );
  const bool runs = scopeOfRun.runs(); // or this cycle comes after a stop

  pw_buffer *output = pw_stream_dequeue_buffer( api->output );

  if ( !output )
  {
    return;
  }

  spa_buffer &target = *output->buffer;

  const size_t size = api->formatBytes( api->stream_.deviceFormat[0] );
  const size_t channels = api->stream_.nDeviceChannels[0];
  const bool planar = !api->stream_.deviceInterleaved[0];
  const size_t step = planar ? size : size * channels;

  // the server asks for a number of frames, or for none in particular.
  size_t frames = output->requested ? output->requested : api->stream_.bufferSize;

  frames = target.datas[0].data ? std::min<size_t>( frames, target.datas[0].maxsize / step ) : 0;

  char *samples = (char *)target.datas[0].data;

  if ( planar && runs )
  {
    frames = std::min( frames, api->staging[0].capacity / ( size * channels ) );
    samples = api->staging[0].data;
  }

  if ( api->input && runs )
  {
    pw_time time = {};

    if ( pw_stream_get_time_n( api->output, &time, sizeof( time ) ) != 0 )
    {
      time = {};
    }

    frames = std::min( frames, api->fifo.capacity / 4 );

    api->inputMark = api->fifo.pull( frames, time );
    api->stream_.latency[0] = (unsigned long)std::max( 0.0, pipeDelay( time, api->stream_.sampleRate ) * api->stream_.sampleRate / 1e9 + 0.5 );
    api->stream_.latency[1] = (unsigned long)std::max( 0.0, api->fifo.latency + 0.5 );
  }

  int result = 0;

  if ( runs && frames && api->finished() )
  {
    memset( samples, 0, frames * size * channels );
  }

  else if ( runs && frames )
  {
    CallbackInfo &info = api->stream_.callbackInfo;

    TimesScope times( *api->guard_ );

    result = info.callback( samples, api->input ? api->fifo.block.data() : nullptr, frames,
                            api->getStreamTime(), 0,
                            info.userData );

    // the server decides about the number of frames.
    api->stream_.streamTime += (double)frames / api->stream_.sampleRate;

    // the callback has aborted the stream, and has perhaps given nothing.
    if ( result == 2 || api->asked == 2 )
    {
      memset( samples, 0, frames * size * channels );
    }
  }

  for ( size_t i = 0; i < target.n_datas; i++ )
  {
    if ( !runs && target.datas[i].data )
    {
      memset( target.datas[i].data, 0, std::min<size_t>( frames * step, target.datas[i].maxsize ) );
    }

    else if ( planar && frames && i < channels && target.datas[i].data )
    {
      memcpy( target.datas[i].data, samples + i * frames * size, frames * size );
    }

    target.datas[i].chunk->offset = 0;
    target.datas[i].chunk->stride = step;
    target.datas[i].chunk->size = frames * step;
  }

  output->size = frames; // for pw_time::queued

  pw_stream_queue_buffer( api->output, output );

  if ( runs )
  {
    api->handleResult( result );
  }
}

void RtApiPipe :: probeDevices( void )
{
  // without a server there are no devices, also not those from before.
  std::vector<RtAudio::DeviceInfo> before;

  before.swap( deviceList_ );
  duplexNodes.clear();

  pw_main_loop *loop = pw_main_loop_new( nullptr );

  if ( !loop )
  {
    errorText_ = "RtApiPipe::probeDevices: failed to create main loop.";

    error( RTAUDIO_SYSTEM_ERROR );

    return;
  }

  pw_context *context = pw_context_new( pw_main_loop_get_loop( loop ), nullptr, 0 );

  if ( !context )
  {
    pw_main_loop_destroy( loop );

    errorText_ = "RtApiPipe::probeDevices: failed to create context.";

    error( RTAUDIO_SYSTEM_ERROR );

    return;
  }

  pw_core *core = pw_context_connect( context, nullptr, 0 );

  if ( !core )
  {
    pw_context_destroy( context );
    pw_main_loop_destroy( loop );

    errorText_ = "RtApiPipe::probeDevices: failed to connect to context.";

    error( RTAUDIO_SYSTEM_ERROR );

    return;
  }

  pw_registry *registry = pw_core_get_registry( core, PW_VERSION_REGISTRY, 0 );

  if ( !registry )
  {
    pw_core_disconnect( core );
    pw_context_destroy( context );
    pw_main_loop_destroy( loop );

    errorText_ = "RtApiPipe::probeDevices: failed to get registry.";

    error( RTAUDIO_SYSTEM_ERROR );

    return;
  }

  spa_hook coreListener = { 0 };

  pw_core_events coreEvents = { 0 };

  coreEvents.version = PW_VERSION_CORE_EVENTS;
  coreEvents.done = coreEvent;
  coreEvents.error = coreLost;

  EventData eventData;

  eventData.loop = loop;
  eventData.core = core;
  eventData.registry = registry;

  pw_core_add_listener( core, &coreListener, &coreEvents, &eventData );

  spa_hook registryListener = { 0 };

  pw_registry_events registryEvents = { 0 };

  registryEvents.version = PW_VERSION_REGISTRY_EVENTS;
  registryEvents.global = registryEvent;
  registryEvents.global_remove = registryGone;

  pw_registry_add_listener( registry, &registryListener, &registryEvents, &eventData );

  eventData.metaEvents.version = PW_VERSION_METADATA_EVENTS;
  eventData.metaEvents.property = metaProperty;

  eventData.nodeEvents.version = PW_VERSION_NODE_EVENTS;
  eventData.nodeEvents.info = nodeInfo;
  eventData.nodeEvents.param = nodeParam;

  eventData.sync();

  // PipeWire 1.0 gives the number of events, and later versions 0.
  const bool ran = pw_main_loop_run( loop ) >= 0;

  eventData.clear();

  spa_hook_remove( &registryListener );
  spa_hook_remove( &coreListener );

  pw_proxy_destroy( (pw_proxy *)registry );
  pw_core_disconnect( core );
  pw_context_destroy( context );
  pw_main_loop_destroy( loop );

  if ( !ran || eventData.lost )
  {
    // what has come until then is not the whole list, and of no use without the server.
    errorText_ = ran ? "RtApiPipe::probeDevices: the server has ended." : "RtApiPipe::probeDevices: failed to run main loop.";

    error( RTAUDIO_SYSTEM_ERROR );

    return;
  }

  std::vector<RtAudio::DeviceInfo> infos;

  for ( const EventData::Node &node : eventData.nodes )
  {
    // the server makes this many ports. without that number, a stream can use
    // what the formats have.
    const unsigned int channels = std::min<unsigned int>( node.channels ? node.channels : node.formatChannels, SPA_AUDIO_MAX_CHANNELS );

    // a device that does not say what it has cannot be used.
    if ( channels == 0 || node.id == SPA_ID_INVALID )
    {
      continue;
    }

    // a stream asks for a name and a direction. so a sink and a source with the
    // same name are one device, and of two sinks only the first can be reached.
    auto info = std::find_if( infos.begin(), infos.end(),
                              [&node]( const RtAudio::DeviceInfo &other ) { return other.uid == node.uid; } );

    if ( info == infos.end() )
    {
      info = infos.insert( infos.end(), RtAudio::DeviceInfo() );

      info->uid = node.uid;
      info->name = node.name;

      // all streams in PipeWire run at 48000 Hz; input at other sample rates is
      // resampled as it is received.
      info->preferredSampleRate = 48000;
      info->sampleRates.assign( SAMPLE_RATES, SAMPLE_RATES + MAX_SAMPLE_RATES );

      // PipeWire streams are virtual, so they accept any format, regardless of
      // what the device claims to support.
      info->nativeFormats = RTAUDIO_SINT8 | RTAUDIO_SINT16 | RTAUDIO_SINT24 |
                            RTAUDIO_SINT32 | RTAUDIO_FLOAT32 | RTAUDIO_FLOAT64;

      // the server gives the number of a removed device to another one, so the
      // number here is an own one, and belongs to the name.
      for ( const RtAudio::DeviceInfo &old : before )
      {
        if ( old.uid == node.uid )
        {
          info->ID = old.ID;
        }
      }

      if ( info->ID == 0 )
      {
        info->ID = currentDeviceId_++;
      }
    }

    if ( node.output && info->outputChannels == 0 )
    {
      info->outputChannels = channels;
      info->isDefaultOutput = node.uid == eventData.defaultOutput;
    }

    if ( node.input && info->inputChannels == 0 )
    {
      info->inputChannels = channels;
      info->isDefaultInput = node.uid == eventData.defaultInput;

      if ( node.output )
      {
        duplexNodes.insert( node.uid );
      }
    }

    info->duplexChannels = std::min( info->outputChannels, info->inputChannels );

    if ( node.rate )
    {
      info->currentSampleRate = node.rate;
    }
  }

  deviceList_.swap( infos );
}

bool RtApiPipe :: probeDeviceOpen( unsigned int deviceId, StreamMode mode, unsigned int channels,
                                   unsigned int firstChannel, unsigned int sampleRate,
                                   RtAudioFormat format, unsigned int *bufferSize,
                                   RtAudio::StreamOptions *options )
{
  if ( !loop )
  {
    loop = pw_thread_loop_new( "rtaudio", nullptr );

    if ( !loop )
    {
      errorText_ = "RtApiPipe::probeDeviceOpen: failed to create main loop.";

      return FAILURE;
    }

    // from here on there is something to close if a later step fails.
    stream_.state = STREAM_STOPPED;

    context = pw_context_new( pw_thread_loop_get_loop( loop ), nullptr, 0 );

    if ( !context )
    {
      errorText_ = "RtApiPipe::probeDeviceOpen: failed to create context.";

      return FAILURE;
    }

    core = pw_context_connect( context, nullptr, 0 );

    if ( !core )
    {
      errorText_ = "RtApiPipe::probeDeviceOpen: failed to connect to context.";

      return FAILURE;
    }

    pw_core_add_listener( core, &coreListener, &coreEvents, this );

    timer = pw_loop_add_timer( pw_thread_loop_get_loop( loop ), awayTooLong, this );

    if ( !timer )
    {
      errorText_ = "RtApiPipe::probeDeviceOpen: failed to create timer.";

      return FAILURE;
    }

    registry = pw_core_get_registry( core, PW_VERSION_REGISTRY, 0 );

    if ( !registry )
    {
      errorText_ = "RtApiPipe::probeDeviceOpen: failed to get registry.";

      return FAILURE;
    }

    pw_registry_add_listener( registry, &registryListener, &registryEvents, this );

    nodeId[0] = nodeId[1] = home[0] = home[1] = SPA_ID_INVALID;
    devices[0].clear();
    devices[1].clear();
    failed = waiting = lost = false;
    registrySync = pw_core_sync( core, PW_ID_CORE, 0 );
  }

  char latencyStr[13];

  // this latency is mostly a suggestion to PipeWire, and does not necessarily
  // indicate the actual buffer size that will be used when the stream is
  // running. due to PipeWire's flexible and virtual nature, streams can
  // interact with each other and affect latencies and buffer sizes as the
  // program runs, so there's no way to ensure a fixed buffer size in all
  // cases.
  snprintf( latencyStr, 13, "%d/%d", *bufferSize, sampleRate );

  const bool interleaved = !options || ( options->flags & RTAUDIO_NONINTERLEAVED ) != RTAUDIO_NONINTERLEAVED;

  // the session manager must not connect the stream to another device than the
  // one that the application has chosen, now or later.
  unsigned int flags = PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                       PW_STREAM_FLAG_RT_PROCESS | PW_STREAM_FLAG_DONT_RECONNECT;

  if ( options && ( options->flags & RTAUDIO_HOG_DEVICE ) == RTAUDIO_HOG_DEVICE )
  {
    flags |= PW_STREAM_FLAG_EXCLUSIVE;
  }

  uint8_t buffer[1024];

  spa_pod_builder builder = SPA_POD_BUILDER_INIT( buffer, sizeof(buffer) );

  // not const, for PipeWire 1.0.
  spa_audio_info_raw info = SPA_AUDIO_INFO_RAW_INIT
  (
    .format = interleaved ? iFormats.at(format) : pFormats.at(format),
    .rate = sampleRate,
    .channels = channels
  );

  const spa_pod *streamParams[1] =
  {
    spa_format_audio_raw_build( &builder, SPA_PARAM_EnumFormat, &info )
  };

  const auto device = std::find_if( deviceList_.begin(), deviceList_.end(),
                                    [deviceId]( const RtAudio::DeviceInfo &info ) { return info.ID == deviceId; } );

  if ( device == deviceList_.end() || ( mode == INPUT ? device->inputChannels : device->outputChannels ) == 0 )
  {
    // the session manager would take another device.
    errorText_ = std::string( "RtApiPipe::probeDeviceOpen: the device has no " ) + ( mode == INPUT ? "input." : "output." );

    return FAILURE;
  }

  const std::string &target = openedNode[mode] = device->uid;

  // PW_STREAM_FLAG_DONT_RECONNECT keeps a stream where it is. WirePlumber 0.5
  // needs more to not take the default device when it finds no other one: with
  // "linger" it waits, and the registry tells if the device is gone. version
  // 0.4 does not know that. it removes the stream then, also if another program
  // uses the device alone, or this stream wants to and cannot.
  const auto pin = [&]( pw_properties *props )
  {
    pw_properties_set( props, PW_KEY_TARGET_OBJECT, target.c_str() );
    pw_properties_set( props, "node.dont-fallback", "true" );
    pw_properties_set( props, "node.dont-move", "true" );
    pw_properties_set( props, "node.linger", "true" );
  };

  // both directions of a duplex stream must run in the same cycles.
  const std::string group = "rtaudio-" + std::to_string( getpid() ) + "-" + std::to_string( (uintptr_t)this );

  if ( mode == INPUT )
  {
    pw_properties *inputProps = pw_properties_new
    (
      PW_KEY_MEDIA_TYPE, "Audio",
      PW_KEY_MEDIA_CATEGORY, "Capture",
      PW_KEY_MEDIA_ROLE, "DSP",
      PW_KEY_NODE_LATENCY, latencyStr,
      nullptr
    );

    if ( options && ( options->flags & RTAUDIO_SCHEDULE_REALTIME ) == RTAUDIO_SCHEDULE_REALTIME )
    {
      char priority[256];

      snprintf(priority, 256, "%d", options->priority);

      spa_dict_item items[1] =
      {
        SPA_DICT_ITEM_INIT(PW_KEY_PRIORITY_DRIVER, priority)
      };

      const spa_dict dict = SPA_DICT_INIT(items, 1);

      pw_properties_add(inputProps, &dict);
    }

    pw_properties_set( inputProps, PW_KEY_NODE_GROUP, group.c_str() );

    pin( inputProps );

    // the session manager counts such a node as a sink, and takes the target of
    // an input from the sinks only with this.
    if ( duplexNodes.count( target ) )
    {
      pw_properties_set( inputProps, PW_KEY_STREAM_CAPTURE_SINK, "true" );
    }

    input = pw_stream_new( core, "rtaudio-input", inputProps );

    if ( !input )
    {
      errorText_ = "RtApiPipe::probeDeviceOpen: failed to create input stream.";

      return FAILURE;
    }

    pw_stream_add_listener( input, &inputListener, &inputEvents, this );
    
    if ( const int result = pw_stream_connect( input, PW_DIRECTION_INPUT, PW_ID_ANY,
                                               (pw_stream_flags)flags, streamParams, 1 ) )
    {
      errorText_ = "RtApiPipe::probeDeviceOpen: error connecting stream.";

      return FAILURE;
    }

    stream_.deviceFormat[1] = format;
    stream_.deviceId[1] = deviceId;
    stream_.deviceInterleaved[1] = interleaved;
    stream_.doByteSwap[1] = false;
    stream_.doConvertBuffer[1] = false;
    stream_.nDeviceChannels[1] = channels;
    stream_.nUserChannels[1] = channels;
  }

  else if ( mode == OUTPUT )
  {
    pw_properties *outputProps = pw_properties_new
    (
      PW_KEY_MEDIA_TYPE, "Audio",
      PW_KEY_MEDIA_CATEGORY, "Playback",
      PW_KEY_MEDIA_ROLE, "DSP",
      PW_KEY_NODE_LATENCY, latencyStr,
      nullptr
    );

    if ( options && ( options->flags & RTAUDIO_SCHEDULE_REALTIME ) == RTAUDIO_SCHEDULE_REALTIME )
    {
      char priority[256];

      snprintf(priority, 256, "%d", options->priority);

      spa_dict_item items[1] =
      {
        SPA_DICT_ITEM_INIT(PW_KEY_PRIORITY_DRIVER, priority)
      };

      const spa_dict dict = SPA_DICT_INIT(items, 1);

      pw_properties_add(outputProps, &dict);
    }

    pw_properties_set( outputProps, PW_KEY_NODE_GROUP, group.c_str() );

    pin( outputProps );

    output = pw_stream_new( core, "rtaudio-output", outputProps );

    if ( !output )
    {
      errorText_ = "RtApiPipe::probeDeviceOpen: failed to create output stream.";

      return FAILURE;
    }

    pw_stream_add_listener( output, &outputListener, &outputEvents, this );
    
    if ( const int result = pw_stream_connect( output, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                                               (pw_stream_flags)flags, streamParams, 1 ) )
    {
      errorText_ = "RtApiPipe::probeDeviceOpen: error connecting stream.";

      return FAILURE;
    }

    stream_.deviceFormat[0] = format;
    stream_.deviceId[0] = deviceId;
    stream_.deviceInterleaved[0] = interleaved;
    stream_.doByteSwap[0] = false;
    stream_.doConvertBuffer[0] = false;
    stream_.nDeviceChannels[0] = channels;
    stream_.nUserChannels[0] = channels;
  }

  if ( stream_.mode == UNINITIALIZED )
  {
    stream_.mode = mode;
    stream_.bufferSize = *bufferSize;
    stream_.nBuffers = 1;
    stream_.sampleRate = sampleRate;
    stream_.userFormat = format;
    stream_.userInterleaved = interleaved;
  }

  else
  {
    try
    {
      // eight times the longest cycle of the server, or of the stream.
      const size_t longest = 8192 * ( ( std::max( sampleRate, 48000u ) + 47999 ) / 48000 );

      fifo.setup( 8 * std::max<size_t>( longest, stream_.bufferSize ), format, formatBytes( format ), stream_.nDeviceChannels[1], !interleaved, sampleRate, stream_.bufferSize );
    }

    catch ( std::bad_alloc & )
    {
      errorText_ = "RtApiPipe::probeDeviceOpen: error allocating buffer memory.";

      return FAILURE;
    }

    stream_.mode = DUPLEX;
  }

  return SUCCESS;
}

//******************** End of __LINUX_PIPE__ ********************//
#endif


// *************************************************** //
//
// Protected common (OS-independent) RtAudio methods.
//
// *************************************************** //

// This method can be modified to control the behavior of error
// message printing.
RtApi::ErrorStream &RtApi::ErrorStream :: operator<<( const char *text )
{
  if ( text ) texts_.add( texts_.get().stream, text, strlen( text ) );
  return *this;
}

RtApi::ErrorStream &RtApi::ErrorStream :: operator<<( const std::string &text )
{
  texts_.add( texts_.get().stream, text.data(), text.size() );
  return *this;
}

RtApi::ErrorStream &RtApi::ErrorStream :: operator<<( long long number )
{
  char digits[24];
  char *begin = digits + sizeof( digits );
  *--begin = 0;
  unsigned long long rest = number < 0 ? 0 - (unsigned long long) number : (unsigned long long) number;
  do *--begin = (char) ( '0' + rest % 10 ); while ( rest /= 10 );
  if ( number < 0 ) *--begin = '-';
  return *this << begin;
}

const std::string &RtApi::ErrorStream :: str() const
{
  const ErrorTexts::Entry *entry = texts_.find();
  return entry ? entry->stream : texts_.none;
}

RtApi::ErrorText &RtApi::ErrorText :: operator=( const char *text )
{
  texts_.set( text, strlen( text ) );
  return *this;
}

RtApi::ErrorText &RtApi::ErrorText :: operator=( const std::string &text )
{
  texts_.set( text.data(), text.size() );
  return *this;
}

RtApi::ErrorText :: operator const std::string &() const
{
  const ErrorTexts::Entry *entry = texts_.find();
  return entry ? entry->text : texts_.none;
}

bool RtApi::ErrorText :: empty() const { return static_cast<const std::string &>( *this ).empty(); }

void RtApi::ErrorText :: clear() { texts_.clear(); }

const std::string &RtApi :: getErrorText( void ) const
{
  std::lock_guard<std::mutex> lock( errorTexts_->mutex );
  const std::string &last = errorTexts_->last;
  for ( const std::unique_ptr<const std::string> &text : errorTexts_->given )
    if ( *text == last ) return *text;
  errorTexts_->given.push_back( std::unique_ptr<const std::string>( new std::string( last.data(), last.size() ) ) );
  return *errorTexts_->given.back();
}

RtAudioErrorType RtApi :: error( RtAudioErrorType type )
{
  // The callback of the application may destroy this object.
  const std::shared_ptr<ErrorTexts> texts = errorTexts_;

  // Don't output warnings if showWarnings_ is false
  if ( type == RTAUDIO_WARNING && showWarnings_ == false ) {
    texts->clear();
    return type;
  }

  const int thread = texts->audioThread();
  if ( thread != CallbackThreads::NONE ) {
    const std::string &text = errorText_;
    texts->reporting[thread]++;
    texts->calls++;
    const RtAudioErrorCallback *callback = texts->callback;
    if ( callback ) ( *callback )( type, text );
    else std::cerr << '\n' << text << "\n\n";
    texts->calls--;
    texts->reporting[thread]--;
    texts->clear();
    return type;
  }

  const std::string text = errorText_;
  texts->clear();
  const std::shared_ptr<const RtAudioErrorCallback> callback = texts->getCallback();
  if ( callback ) ( *callback )( type, text );
  else std::cerr << '\n' << text << "\n\n";
  return type;
}

/*
void RtApi :: verifyStream()
{
  if ( stream_.state == STREAM_CLOSED ) {
    errorText_ = "RtApi:: a stream is not open!";
    error( RtAudioError::INVALID_USE );
  }
}
*/

void RtApi :: clearStreamInfo()
{
  stream_.mode = UNINITIALIZED;
  stream_.state = STREAM_CLOSED;
  stream_.sampleRate = 0;
  stream_.bufferSize = 0;
  stream_.nBuffers = 0;
  stream_.userFormat = 0;
  stream_.userInterleaved = true;
  stream_.streamTime = 0.0;
  stream_.apiHandle = 0;
  stream_.deviceBuffer = 0;
  stream_.callbackInfo.callback = 0;
  stream_.callbackInfo.userData = 0;
  stream_.callbackInfo.isRunning = false;
  stream_.callbackInfo.deviceDisconnected = false;
  for ( int i=0; i<2; i++ ) {
    stream_.deviceId[i] = 11111;
    stream_.doConvertBuffer[i] = false;
    stream_.deviceInterleaved[i] = true;
    stream_.doByteSwap[i] = false;
    stream_.nUserChannels[i] = 0;
    stream_.nDeviceChannels[i] = 0;
    stream_.channelOffset[i] = 0;
    stream_.deviceFormat[i] = 0;
    stream_.latency[i] = 0;
    stream_.userBuffer[i] = 0;
    stream_.convertInfo[i].channels = 0;
    stream_.convertInfo[i].inJump = 0;
    stream_.convertInfo[i].outJump = 0;
    stream_.convertInfo[i].inFormat = 0;
    stream_.convertInfo[i].outFormat = 0;
    stream_.convertInfo[i].inOffset.clear();
    stream_.convertInfo[i].outOffset.clear();
  }
}

unsigned int RtApi :: formatBytes( RtAudioFormat format )
{
  if ( format == RTAUDIO_SINT16 )
    return 2;
  else if ( format == RTAUDIO_SINT32 || format == RTAUDIO_FLOAT32 || format == RTAUDIO_SINT24)
    return 4;
  else if ( format == RTAUDIO_FLOAT64 )
    return 8;
  else if ( format == RTAUDIO_SINT8 )
    return 1;

  errorText_ = "RtApi::formatBytes: undefined format.";
  error( RTAUDIO_WARNING );

  return 0;
}

void RtApi :: setConvertInfo( StreamMode mode, unsigned int firstChannel )
{
  if ( mode == INPUT ) { // convert device to user buffer
    stream_.convertInfo[mode].inJump = stream_.nDeviceChannels[1];
    stream_.convertInfo[mode].outJump = stream_.nUserChannels[1];
    stream_.convertInfo[mode].inFormat = stream_.deviceFormat[1];
    stream_.convertInfo[mode].outFormat = stream_.userFormat;
  }
  else { // convert user to device buffer
    stream_.convertInfo[mode].inJump = stream_.nUserChannels[0];
    stream_.convertInfo[mode].outJump = stream_.nDeviceChannels[0];
    stream_.convertInfo[mode].inFormat = stream_.userFormat;
    stream_.convertInfo[mode].outFormat = stream_.deviceFormat[0];
  }

  if ( stream_.convertInfo[mode].inJump < stream_.convertInfo[mode].outJump )
    stream_.convertInfo[mode].channels = stream_.convertInfo[mode].inJump;
  else
    stream_.convertInfo[mode].channels = stream_.convertInfo[mode].outJump;

  // Set up the interleave/deinterleave offsets.
  if ( stream_.deviceInterleaved[mode] != stream_.userInterleaved ) {
    if ( ( mode == OUTPUT && stream_.deviceInterleaved[mode] ) ||
         ( mode == INPUT && stream_.userInterleaved ) ) {
      for ( int k=0; k<stream_.convertInfo[mode].channels; k++ ) {
        stream_.convertInfo[mode].inOffset.push_back( k * stream_.bufferSize );
        stream_.convertInfo[mode].outOffset.push_back( k );
        stream_.convertInfo[mode].inJump = 1;
      }
    }
    else {
      for ( int k=0; k<stream_.convertInfo[mode].channels; k++ ) {
        stream_.convertInfo[mode].inOffset.push_back( k );
        stream_.convertInfo[mode].outOffset.push_back( k * stream_.bufferSize );
        stream_.convertInfo[mode].outJump = 1;
      }
    }
  }
  else { // no (de)interleaving
    if ( stream_.userInterleaved ) {
      for ( int k=0; k<stream_.convertInfo[mode].channels; k++ ) {
        stream_.convertInfo[mode].inOffset.push_back( k );
        stream_.convertInfo[mode].outOffset.push_back( k );
      }
    }
    else {
      for ( int k=0; k<stream_.convertInfo[mode].channels; k++ ) {
        stream_.convertInfo[mode].inOffset.push_back( k * stream_.bufferSize );
        stream_.convertInfo[mode].outOffset.push_back( k * stream_.bufferSize );
        stream_.convertInfo[mode].inJump = 1;
        stream_.convertInfo[mode].outJump = 1;
      }
    }
  }

  // Add channel offset.
  if ( firstChannel > 0 ) {
    if ( stream_.deviceInterleaved[mode] ) {
      if ( mode == OUTPUT ) {
        for ( int k=0; k<stream_.convertInfo[mode].channels; k++ )
          stream_.convertInfo[mode].outOffset[k] += firstChannel;
      }
      else {
        for ( int k=0; k<stream_.convertInfo[mode].channels; k++ )
          stream_.convertInfo[mode].inOffset[k] += firstChannel;
      }
    }
    else {
      if ( mode == OUTPUT ) {
        for ( int k=0; k<stream_.convertInfo[mode].channels; k++ )
          stream_.convertInfo[mode].outOffset[k] += ( firstChannel * stream_.bufferSize );
      }
      else {
        for ( int k=0; k<stream_.convertInfo[mode].channels; k++ )
          stream_.convertInfo[mode].inOffset[k] += ( firstChannel  * stream_.bufferSize );
      }
    }
  }
}

void RtApi :: convertBuffer( char *outBuffer, char *inBuffer, ConvertInfo &info )
{
  // This function does format conversion, input/output channel compensation, and
  // data interleaving/deinterleaving.  24-bit integers are assumed to occupy
  // the lower three bytes of a 32-bit integer.

  // Clear our duplex device output buffer if there are more device outputs than user outputs
  if ( outBuffer == stream_.deviceBuffer && stream_.mode == DUPLEX && info.outJump > info.inJump )
    memset( outBuffer, 0, stream_.bufferSize * info.outJump * formatBytes( info.outFormat ) );

  int j;
  if (info.outFormat == RTAUDIO_FLOAT64) {
    Float64 *out = (Float64 *)outBuffer;

    if (info.inFormat == RTAUDIO_SINT8) {
      signed char *in = (signed char *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Float64) in[info.inOffset[j]] / 128.0;
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_SINT16) {
      Int16 *in = (Int16 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Float64) in[info.inOffset[j]] / 32768.0;
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_SINT24) {
      Int24 *in = (Int24 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Float64) in[info.inOffset[j]].asInt() / 8388608.0;
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_SINT32) {
      Int32 *in = (Int32 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Float64) in[info.inOffset[j]] / 2147483648.0;
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_FLOAT32) {
      Float32 *in = (Float32 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Float64) in[info.inOffset[j]];
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_FLOAT64) {
      // Channel compensation and/or (de)interleaving only.
      Float64 *in = (Float64 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = in[info.inOffset[j]];
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
  }
  else if (info.outFormat == RTAUDIO_FLOAT32) {
    Float32 *out = (Float32 *)outBuffer;

    if (info.inFormat == RTAUDIO_SINT8) {
      signed char *in = (signed char *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Float32) in[info.inOffset[j]] / 128.f;
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_SINT16) {
      Int16 *in = (Int16 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Float32) in[info.inOffset[j]] / 32768.f;
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_SINT24) {
      Int24 *in = (Int24 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Float32) in[info.inOffset[j]].asInt() / 8388608.f;
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_SINT32) {
      Int32 *in = (Int32 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Float32) in[info.inOffset[j]] / 2147483648.f;
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_FLOAT32) {
      // Channel compensation and/or (de)interleaving only.
      Float32 *in = (Float32 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = in[info.inOffset[j]];
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_FLOAT64) {
      Float64 *in = (Float64 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Float32) in[info.inOffset[j]];
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
  }
  else if (info.outFormat == RTAUDIO_SINT32) {
    Int32 *out = (Int32 *)outBuffer;
    if (info.inFormat == RTAUDIO_SINT8) {
      signed char *in = (signed char *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Int32) in[info.inOffset[j]];
          out[info.outOffset[j]] <<= 24;
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_SINT16) {
      Int16 *in = (Int16 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Int32) in[info.inOffset[j]];
          out[info.outOffset[j]] <<= 16;
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_SINT24) {
      Int24 *in = (Int24 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Int32) in[info.inOffset[j]].asInt();
          out[info.outOffset[j]] <<= 8;
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_SINT32) {
      // Channel compensation and/or (de)interleaving only.
      Int32 *in = (Int32 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = in[info.inOffset[j]];
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_FLOAT32) {
      Float32 *in = (Float32 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          // Use llround() which returns `long long` which is guaranteed to be at least 64 bits.
          out[info.outOffset[j]] = (Int32) std::max(std::min(std::llround(in[info.inOffset[j]] * 2147483648.f), 2147483647LL), -2147483648LL);
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_FLOAT64) {
      Float64 *in = (Float64 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Int32) std::max(std::min(std::llround(in[info.inOffset[j]] * 2147483648.0), 2147483647LL), -2147483648LL);
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
  }
  else if (info.outFormat == RTAUDIO_SINT24) {
    Int24 *out = (Int24 *)outBuffer;
    if (info.inFormat == RTAUDIO_SINT8) {
      signed char *in = (signed char *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Int32) (in[info.inOffset[j]] << 16);
          //out[info.outOffset[j]] <<= 16;
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_SINT16) {
      Int16 *in = (Int16 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Int32) (in[info.inOffset[j]] << 8);
          //out[info.outOffset[j]] <<= 8;
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_SINT24) {
      // Channel compensation and/or (de)interleaving only.
      Int24 *in = (Int24 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = in[info.inOffset[j]];
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_SINT32) {
      Int32 *in = (Int32 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Int32) (in[info.inOffset[j]] >> 8);
          //out[info.outOffset[j]] >>= 8;
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_FLOAT32) {
      Float32 *in = (Float32 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Int32) std::max(std::min(std::llround(in[info.inOffset[j]] * 8388608.f), 8388607LL), -8388608LL);
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_FLOAT64) {
      Float64 *in = (Float64 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Int32) std::max(std::min(std::llround(in[info.inOffset[j]] * 8388608.0), 8388607LL), -8388608LL);
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
  }
  else if (info.outFormat == RTAUDIO_SINT16) {
    Int16 *out = (Int16 *)outBuffer;
    if (info.inFormat == RTAUDIO_SINT8) {
      signed char *in = (signed char *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Int16) in[info.inOffset[j]];
          out[info.outOffset[j]] <<= 8;
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_SINT16) {
      // Channel compensation and/or (de)interleaving only.
      Int16 *in = (Int16 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = in[info.inOffset[j]];
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_SINT24) {
      Int24 *in = (Int24 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Int16) (in[info.inOffset[j]].asInt() >> 8);
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_SINT32) {
      Int32 *in = (Int32 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Int16) ((in[info.inOffset[j]] >> 16) & 0x0000ffff);
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_FLOAT32) {
      Float32 *in = (Float32 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Int16) std::max(std::min(std::llround(in[info.inOffset[j]] * 32768.f), 32767LL), -32768LL);
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_FLOAT64) {
      Float64 *in = (Float64 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (Int16) std::max(std::min(std::llround(in[info.inOffset[j]] * 32768.0), 32767LL), -32768LL);
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
  }
  else if (info.outFormat == RTAUDIO_SINT8) {
    signed char *out = (signed char *)outBuffer;
    if (info.inFormat == RTAUDIO_SINT8) {
      // Channel compensation and/or (de)interleaving only.
      signed char *in = (signed char *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = in[info.inOffset[j]];
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    if (info.inFormat == RTAUDIO_SINT16) {
      Int16 *in = (Int16 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (signed char) ((in[info.inOffset[j]] >> 8) & 0x00ff);
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_SINT24) {
      Int24 *in = (Int24 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (signed char) (in[info.inOffset[j]].asInt() >> 16);
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_SINT32) {
      Int32 *in = (Int32 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (signed char) ((in[info.inOffset[j]] >> 24) & 0x000000ff);
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_FLOAT32) {
      Float32 *in = (Float32 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (signed char) std::max(std::min(std::llround(in[info.inOffset[j]] * 128.f), 127LL), -128LL);
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
    else if (info.inFormat == RTAUDIO_FLOAT64) {
      Float64 *in = (Float64 *)inBuffer;
      for (unsigned int i=0; i<stream_.bufferSize; i++) {
        for (j=0; j<info.channels; j++) {
          out[info.outOffset[j]] = (signed char) std::max(std::min(std::llround(in[info.inOffset[j]] * 128.0), 127LL), -128LL);
        }
        in += info.inJump;
        out += info.outJump;
      }
    }
  }
}

//static inline uint16_t bswap_16(uint16_t x) { return (x>>8) | (x<<8); }
//static inline uint32_t bswap_32(uint32_t x) { return (bswap_16(x&0xffff)<<16) | (bswap_16(x>>16)); }
//static inline uint64_t bswap_64(uint64_t x) { return (((unsigned long long)bswap_32(x&0xffffffffull))<<32) | (bswap_32(x>>32)); }

void RtApi :: byteSwapBuffer( char *buffer, unsigned int samples, RtAudioFormat format )
{
  char val;
  char *ptr;

  ptr = buffer;
  if ( format == RTAUDIO_SINT16 ) {
    for ( unsigned int i=0; i<samples; i++ ) {
      // Swap 1st and 2nd bytes.
      val = *(ptr);
      *(ptr) = *(ptr+1);
      *(ptr+1) = val;

      // Increment 2 bytes.
      ptr += 2;
    }
  }
  else if ( format == RTAUDIO_SINT32 ||
            format == RTAUDIO_FLOAT32 ) {
    for ( unsigned int i=0; i<samples; i++ ) {
      // Swap 1st and 4th bytes.
      val = *(ptr);
      *(ptr) = *(ptr+3);
      *(ptr+3) = val;

      // Swap 2nd and 3rd bytes.
      ptr += 1;
      val = *(ptr);
      *(ptr) = *(ptr+1);
      *(ptr+1) = val;

      // Increment 3 more bytes.
      ptr += 3;
    }
  }
  else if ( format == RTAUDIO_SINT24 ) {
    for ( unsigned int i=0; i<samples; i++ ) {
      // Swap 1st and 3rd bytes.
      val = *(ptr);
      *(ptr) = *(ptr+2);
      *(ptr+2) = val;

      // Increment 2 more bytes.
      ptr += 2;
    }
  }
  else if ( format == RTAUDIO_FLOAT64 ) {
    for ( unsigned int i=0; i<samples; i++ ) {
      // Swap 1st and 8th bytes
      val = *(ptr);
      *(ptr) = *(ptr+7);
      *(ptr+7) = val;

      // Swap 2nd and 7th bytes
      ptr += 1;
      val = *(ptr);
      *(ptr) = *(ptr+5);
      *(ptr+5) = val;

      // Swap 3rd and 6th bytes
      ptr += 1;
      val = *(ptr);
      *(ptr) = *(ptr+3);
      *(ptr+3) = val;

      // Swap 4th and 5th bytes
      ptr += 1;
      val = *(ptr);
      *(ptr) = *(ptr+1);
      *(ptr+1) = val;

      // Increment 5 more bytes.
      ptr += 5;
    }
  }
}

  // Indentation settings for Vim and Emacs
  //
  // Local Variables:
  // c-basic-offset: 2
  // indent-tabs-mode: nil
  // End:
  //
  // vim: et sts=2 sw=2

