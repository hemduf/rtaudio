/******************************************/
/*
  wasapidevices.cpp

  Tests the list of the WASAPI devices while devices
  come and go: one that has left when RtAudio asks for
  its name must not end the program, and must not take
  the others out of the list. No device is used: the
  test plays the part of the system. For this the
  source of the library is included here.
*/
/******************************************/

#define NOMINMAX
#include <windows.h>
#include <objbase.h>
#include <propidl.h>

// The calls of the system that the test looks at or answers.
static HRESULT testCreate( REFCLSID, LPUNKNOWN, DWORD, REFIID, void ** );
static void testUninitialize( void );
static void testInit( PROPVARIANT * );
static HRESULT testClear( PROPVARIANT * );
#define CoCreateInstance testCreate
#define CoUninitialize testUninitialize
#define PropVariantInit testInit
#define PropVariantClear testClear
#include "../RtAudio.cpp"
#undef CoCreateInstance
#undef CoUninitialize
#undef PropVariantInit
#undef PropVariantClear

#include <iostream>
#include <memory>
#include <set>

static int failures = 0;

#define CHECK( condition ) check( ( condition ), #condition, __LINE__ )

static bool check( bool ok, const char *text, int line )
{
  if ( !ok ) {
    failures++;
    std::cout << "FAILED, line " << line << ": " << text << std::endl;
  }
  return ok;
}

// What goes wrong with a device.
enum Fault { NONE, NO_ITEM, NO_ID, GONE, NO_STORE, NO_VALUE, NO_NAME, NO_CLIENT, NO_FORMAT };

static int objects = 0;              // that RtAudio still holds
static int cleared = 0;              // values that were cleared before they were set
static bool late = false;            // an object was given back after COM had ended
static bool ended = false;
static std::set<const void *> values;

static void testInit( PROPVARIANT *value )
{
  memset( value, 0, sizeof( *value ) );
  CHECK( values.insert( value ).second ); // the one before at this place was cleared
}

// The real function would read a value that nobody has set, and free what
// happens to be there.
static HRESULT testClear( PROPVARIANT *value )
{
  if ( values.erase( value ) == 0 ) {
    cleared++;
    return S_OK;
  }
  return PropVariantClear( value );
}

static void testUninitialize( void )
{
  ended = true;
  CoUninitialize();
}

static wchar_t *copy( const std::wstring &text )
{
  const size_t bytes = ( text.size() + 1 ) * sizeof( wchar_t );
  wchar_t *result = (wchar_t *) CoTaskMemAlloc( bytes );
  memcpy( result, text.c_str(), bytes );
  return result;
}

template<class Interface> class Object : public Interface
{
public:
  Object() { objects++; }
  virtual ~Object() { objects--; if ( ended ) late = true; }
  STDMETHODIMP_( ULONG ) AddRef() { return ++count_; }
  STDMETHODIMP_( ULONG ) Release()
  {
    const ULONG count = --count_;
    if ( count == 0 ) delete this;
    return count;
  }
  STDMETHODIMP QueryInterface( REFIID, void **object ) { *object = NULL; return E_NOINTERFACE; }

private:
  ULONG count_ = 1;
};

struct Endpoint
{
  std::wstring id, name;
  bool input;
  Fault fault;
  WORD channels;
};

static std::vector<Endpoint> endpoints;
static std::wstring defaultOutput, defaultInput;

class Store : public Object<IPropertyStore>
{
public:
  Store( const Endpoint &endpoint ) : endpoint_( endpoint ) {}
  STDMETHODIMP GetCount( DWORD *count ) { *count = 1; return S_OK; }
  STDMETHODIMP GetAt( DWORD, PROPERTYKEY * ) { return E_NOTIMPL; }
  STDMETHODIMP GetValue( REFPROPERTYKEY, PROPVARIANT *value )
  {
    if ( endpoint_.fault == NO_VALUE ) return AUDCLNT_E_DEVICE_INVALIDATED;
    if ( endpoint_.fault == NO_NAME ) return S_OK; // the value stays empty
    value->vt = VT_LPWSTR;
    value->pwszVal = copy( endpoint_.name );
    return S_OK;
  }
  STDMETHODIMP SetValue( REFPROPERTYKEY, REFPROPVARIANT ) { return E_NOTIMPL; }
  STDMETHODIMP Commit() { return E_NOTIMPL; }

private:
  Endpoint endpoint_;
};

class Client : public Object<IAudioClient>
{
public:
  Client( const Endpoint &endpoint ) : endpoint_( endpoint ) {}
  STDMETHODIMP Initialize( AUDCLNT_SHAREMODE, DWORD, REFERENCE_TIME, REFERENCE_TIME, const WAVEFORMATEX *, LPCGUID ) { return E_NOTIMPL; }
  STDMETHODIMP GetBufferSize( UINT32 * ) { return E_NOTIMPL; }
  STDMETHODIMP GetStreamLatency( REFERENCE_TIME * ) { return E_NOTIMPL; }
  STDMETHODIMP GetCurrentPadding( UINT32 * ) { return E_NOTIMPL; }
  STDMETHODIMP IsFormatSupported( AUDCLNT_SHAREMODE, const WAVEFORMATEX *, WAVEFORMATEX ** ) { return E_NOTIMPL; }
  STDMETHODIMP GetMixFormat( WAVEFORMATEX **format )
  {
    *format = NULL;
    if ( endpoint_.fault == NO_FORMAT ) return AUDCLNT_E_DEVICE_INVALIDATED;
    *format = (WAVEFORMATEX *) CoTaskMemAlloc( sizeof( WAVEFORMATEX ) );
    memset( *format, 0, sizeof( WAVEFORMATEX ) );
    ( *format )->wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    ( *format )->nChannels = endpoint_.channels;
    ( *format )->nSamplesPerSec = 48000;
    ( *format )->wBitsPerSample = 32;
    return S_OK;
  }
  STDMETHODIMP GetDevicePeriod( REFERENCE_TIME *, REFERENCE_TIME * ) { return E_NOTIMPL; }
  STDMETHODIMP Start() { return E_NOTIMPL; }
  STDMETHODIMP Stop() { return E_NOTIMPL; }
  STDMETHODIMP Reset() { return E_NOTIMPL; }
  STDMETHODIMP SetEventHandle( HANDLE ) { return E_NOTIMPL; }
  STDMETHODIMP GetService( REFIID, void ** ) { return E_NOTIMPL; }

private:
  Endpoint endpoint_;
};

class Device : public Object<IMMDevice>
{
public:
  Device( const Endpoint &endpoint ) : endpoint_( endpoint ) {}
  STDMETHODIMP Activate( REFIID, DWORD, PROPVARIANT *, void **object )
  {
    *object = NULL;
    if ( endpoint_.fault == NO_CLIENT ) return AUDCLNT_E_DEVICE_INVALIDATED;
    *object = static_cast<IAudioClient *>( new Client( endpoint_ ) );
    return S_OK;
  }
  STDMETHODIMP OpenPropertyStore( DWORD, IPropertyStore **store )
  {
    *store = NULL;
    if ( endpoint_.fault == NO_STORE ) return AUDCLNT_E_DEVICE_INVALIDATED;
    *store = new Store( endpoint_ );
    return S_OK;
  }
  STDMETHODIMP GetId( LPWSTR *id )
  {
    *id = NULL;
    if ( endpoint_.fault == NO_ID ) return E_OUTOFMEMORY;
    *id = copy( endpoint_.id );
    return S_OK;
  }
  STDMETHODIMP GetState( DWORD *state ) { *state = DEVICE_STATE_ACTIVE; return S_OK; }

private:
  Endpoint endpoint_;
};

class Collection : public Object<IMMDeviceCollection>
{
public:
  Collection( bool input )
  {
    for ( size_t i=0; i<endpoints.size(); i++ )
      if ( endpoints[i].input == input ) endpoints_.push_back( endpoints[i] );
  }
  STDMETHODIMP GetCount( UINT *count ) { *count = (UINT) endpoints_.size(); return S_OK; }
  STDMETHODIMP Item( UINT n, IMMDevice **device )
  {
    *device = NULL;
    if ( n >= endpoints_.size() ) return E_INVALIDARG;
    if ( endpoints_[n].fault == NO_ITEM ) return E_OUTOFMEMORY;
    *device = new Device( endpoints_[n] );
    return S_OK;
  }

private:
  std::vector<Endpoint> endpoints_;
};

class Enumerator : public Object<IMMDeviceEnumerator>
{
public:
  STDMETHODIMP EnumAudioEndpoints( EDataFlow flow, DWORD, IMMDeviceCollection **devices )
  {
    *devices = new Collection( flow == eCapture );
    return S_OK;
  }
  STDMETHODIMP GetDefaultAudioEndpoint( EDataFlow flow, ERole, IMMDevice **device )
  {
    return find( flow == eCapture ? defaultInput : defaultOutput, device );
  }
  STDMETHODIMP GetDevice( LPCWSTR id, IMMDevice **device ) { return find( id, device ); }
  STDMETHODIMP RegisterEndpointNotificationCallback( IMMNotificationClient * ) { return E_NOTIMPL; }
  STDMETHODIMP UnregisterEndpointNotificationCallback( IMMNotificationClient * ) { return E_NOTIMPL; }

private:
  HRESULT find( const std::wstring &id, IMMDevice **device )
  {
    *device = NULL;
    for ( size_t i=0; i<endpoints.size(); i++ ) {
      if ( endpoints[i].id != id || endpoints[i].fault == GONE ) continue;
      *device = new Device( endpoints[i] );
      return S_OK;
    }
    return HRESULT_FROM_WIN32( ERROR_NOT_FOUND );
  }
};

static HRESULT testCreate( REFCLSID, LPUNKNOWN, DWORD, REFIID, void **object )
{
  *object = static_cast<IMMDeviceEnumerator *>( new Enumerator );
  return S_OK;
}

static int errors = 0, warnings = 0;
static void onError( RtAudioErrorType type, const std::string & )
{
  if ( type == RTAUDIO_WARNING ) warnings++;
  else errors++;
}

static void setEndpoints( void )
{
  endpoints.clear();
  endpoints.push_back( Endpoint { L"{out.a}", L"Speakers", false, NONE, 2 } );
  endpoints.push_back( Endpoint { L"{out.b}", L"Headphones", false, NONE, 2 } );
  endpoints.push_back( Endpoint { L"{in.a}", L"Microphone", true, NONE, 1 } );
  endpoints.push_back( Endpoint { L"{in.b}", L"Line", true, NONE, 2 } );
  defaultOutput = L"{out.b}";
  defaultInput = L"{in.a}";
}

static std::string narrow( const std::wstring &text )
{
  std::string result;
  for ( size_t i=0; i<text.size(); i++ ) result += (char) text[i];
  return result;
}

// The list must have each endpoint without a fault, once, and nothing else.
static void checkList( RtAudio &audio )
{
  const std::vector<unsigned int> ids = audio.getDeviceIds();
  std::vector<RtAudio::DeviceInfo> infos;
  for ( size_t i=0; i<ids.size(); i++ ) infos.push_back( audio.getDeviceInfo( ids[i] ) );
  size_t expected = 0;
  for ( size_t i=0; i<endpoints.size(); i++ ) {
    const Endpoint &endpoint = endpoints[i];
    if ( endpoint.fault != NONE ) continue;
    expected++;
    int found = 0;
    for ( size_t k=0; k<infos.size(); k++ ) {
      const RtAudio::DeviceInfo &info = infos[k];
      if ( info.uid != narrow( endpoint.id ) ) continue;
      found++;
      CHECK( info.name == narrow( endpoint.name ) );
      CHECK( info.inputChannels == ( endpoint.input ? endpoint.channels : 0u ) );
      CHECK( info.outputChannels == ( endpoint.input ? 0u : endpoint.channels ) );
      CHECK( info.isDefaultOutput == ( endpoint.id == defaultOutput ) );
      CHECK( info.isDefaultInput == ( endpoint.id == defaultInput ) );
    }
    CHECK( found == 1 );
  }
  CHECK( infos.size() == expected );
}

int main( void )
{
  const Fault faults[] = { NO_ITEM, NO_ID, GONE, NO_STORE, NO_VALUE, NO_NAME, NO_CLIENT, NO_FORMAT };

  // Everything works.
  setEndpoints();
  {
    RtAudio audio( RtAudio::WINDOWS_WASAPI, onError );
    checkList( audio );
    CHECK( errors == 0 && warnings == 0 );
  }
  CHECK( objects == 0 );
  CHECK( !late );

  // One device fails, at each place of the list. It fails in the first list of
  // an object, or it comes later, and it is there when it works again.
  for ( size_t f=0; f<sizeof( faults ) / sizeof( faults[0] ); f++ ) {
    for ( size_t place=0; place<4; place++ ) {
      const int before = failures;
      setEndpoints();
      // Only a lack of memory can do this to a default device. The list then
      // gives an error, because it cannot say which one is the default.
      if ( faults[f] == NO_ID && ( endpoints[place].id == defaultOutput || endpoints[place].id == defaultInput ) ) continue;
      errors = warnings = 0;
      ended = false;
      {
        RtAudio audio( RtAudio::WINDOWS_WASAPI, onError );
        endpoints[place].fault = faults[f];
        checkList( audio );
        CHECK( errors == 0 );    // the list is good
        CHECK( warnings == 1 );  // and one device is missing in it
        endpoints[place].fault = NONE;
        checkList( audio );

        // The others keep their number when a new one fails.
        const std::vector<unsigned int> ids = audio.getDeviceIds();
        endpoints.push_back( Endpoint { L"{in.new}", L"New", true, faults[f], 2 } );
        checkList( audio );
        CHECK( audio.getDeviceIds() == ids );
        endpoints.back().fault = NONE;
        checkList( audio );
        endpoints.erase( endpoints.begin() + place );
        checkList( audio );
      }
      CHECK( objects == 0 );
      if ( failures > before ) std::cout << "  with fault " << faults[f] << " of device " << place << std::endl;
    }
  }

  CHECK( cleared == 0 );
  CHECK( values.empty() );
  CHECK( !late );

  // No device works, and no device is there.
  setEndpoints();
  for ( size_t i=0; i<endpoints.size(); i++ ) endpoints[i].fault = GONE;
  {
    RtAudio audio( RtAudio::WINDOWS_WASAPI, onError );
    errors = 0;
    CHECK( audio.getDeviceIds().empty() );
    CHECK( errors == 1 ); // this is not a computer without devices
    setEndpoints();
    checkList( audio );
    endpoints.clear();
    CHECK( audio.getDeviceIds().empty() );
  }
  CHECK( objects == 0 );

  std::cout << ( failures ? "wasapidevices: FAILED" : "wasapidevices: passed" ) << std::endl;
  return failures ? 1 : 0;
}
