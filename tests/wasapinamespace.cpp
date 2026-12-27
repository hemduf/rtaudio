/******************************************/
/*
  wasapinamespace.cpp

  Compiles RtAudio with WASAPI inside a namespace, as
  a library does that must not share its names with
  another copy of RtAudio in the same program. The
  headers come first, to stay outside. No device is
  needed.
*/
/******************************************/

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <functional>
#include <iostream>
#include <locale>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#define NOMINMAX
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfplay.h>
#include <mftransform.h>
#include <process.h>
#include <wmcodecdsp.h>
#include <wrl/client.h>

namespace inside {
#include "../RtAudio.cpp"
}

int main( void )
{
  inside::RtAudio audio( inside::RtAudio::WINDOWS_WASAPI );
  std::cout << "wasapinamespace: " << audio.getDeviceIds().size() << " devices" << std::endl;
  return audio.getCurrentApi() == inside::RtAudio::WINDOWS_WASAPI ? 0 : 1;
}
