apinames = executable('apinames', 'apinames.cpp', dependencies: rtaudio_dep)
test('API names', apinames)

audioprobe = executable('audioprobe', 'audioprobe.cpp', dependencies: rtaudio_dep)
duplex = executable('duplex', 'duplex.cpp', dependencies: rtaudio_dep)
playraw = executable('playraw', 'playraw.cpp', dependencies: rtaudio_dep)
playsaw = executable('playsaw', 'playsaw.cpp', dependencies: rtaudio_dep)
record = executable('record', 'record.cpp', dependencies: rtaudio_dep)
testall = executable('testall', 'testall.cpp', dependencies: rtaudio_dep)
teststops = executable('teststops', 'teststops.cpp', dependencies: rtaudio_dep)
devicelost = executable('devicelost', 'devicelost.cpp', dependencies: rtaudio_dep)
streamstops = executable('streamstops', 'streamstops.cpp', dependencies: rtaudio_dep)
streamtimes = executable('streamtimes', 'streamtimes.cpp', dependencies: [rtaudio_dep, compiler.find_library('dl', required: false)])
duplexgaps = executable('duplexgaps', 'duplexgaps.cpp', dependencies: rtaudio_dep)
streamchain = executable('streamchain', 'streamchain.cpp', dependencies: rtaudio_dep)
if pipe_dep.found()
	pipedevices = executable('pipedevices', 'pipedevices.cpp', dependencies: rtaudio_dep)
	pipecycles = executable('pipecycles', 'pipecycles.cpp', dependencies: rtaudio_dep)
	piperealtime = executable('piperealtime', 'piperealtime.cpp', dependencies: rtaudio_dep)
	# Has the source of the library in it, for a class that is not in the interface.
	pipefifo = executable('pipefifo', 'pipefifo.cpp', cpp_args: '-D__LINUX_PIPE__', dependencies: [pipe_dep, dependency('threads')])
	test('PipeWire buffer between input and output', pipefifo)
endif
if alsa_dep.found() or pulse_dep.found()
	duplexclocks = executable('duplexclocks', 'duplexclocks.cpp', dependencies: rtaudio_dep)
endif
formats = executable('formats', 'formats.cpp', dependencies: rtaudio_dep)

if alsa_dep.found()
	alsalost = executable('alsalost', 'alsalost.cpp', dependencies: [rtaudio_dep, alsa_dep, compiler.find_library('dl', required: false)])
	test('ALSA device loss', alsalost, timeout: 400)
endif

# Counts what the audio threads allocate, with RtAudio in the program, in a library
# that is loaded at run time, and in both. They have the source of the library in them.
if core_dep.found() or (alsa_dep.found() and host_machine.system() == 'linux')
	callbackmemory_args = core_dep.found() ? '-D__MACOSX_CORE__' : '-D__LINUX_ALSA__'
	callbackmemory_deps = [core_dep.found() ? core_dep : alsa_dep, dependency('threads'), compiler.find_library('dl', required: false)]
	callbackmemorylib = shared_module('callbackmemorylib', 'callbackmemorylib.cpp', cpp_args: callbackmemory_args, include_directories: '..', dependencies: callbackmemory_deps)
	callbackmemory = executable('callbackmemory', ['callbackmemory.cpp', 'callbackmemorylib.cpp'], cpp_args: [callbackmemory_args, '-DCALLBACKMEMORY_INSIDE'], include_directories: '..', dependencies: callbackmemory_deps)
	test('Memory of the audio threads', callbackmemory)
	callbackmemoryloader = executable('callbackmemoryloader', 'callbackmemory.cpp', dependencies: callbackmemory_deps)
	test('Memory of the audio threads, loaded at run time', callbackmemoryloader, args: callbackmemorylib)
	test('Memory of the audio threads, in the program and loaded', callbackmemory, args: callbackmemorylib)
endif

# These two stand in front of the functions of the library, which works like this
# with Linux.
if jack_dep.found() and host_machine.system() == 'linux'
	jackdevices = executable('jackdevices', 'jackdevices.cpp', dependencies: [rtaudio_dep, jack_dep])
	test('JACK devices', jackdevices)
endif

if pulse_dep.found() and host_machine.system() == 'linux'
	pulsedevices = executable('pulsedevices', 'pulsedevices.cpp', dependencies: [rtaudio_dep, pulse_dep])
	test('PulseAudio devices', pulsedevices)
endif

# These two have the source of the library in them, and their functions take the
# place of the device or the driver. So they need neither of them.
if host_machine.system() == 'linux'
	ossstops = executable('ossstops', 'ossstops.cpp', cpp_args: '-D__LINUX_OSS__', include_directories: '..', dependencies: dependency('threads'))
	test('OSS stops', ossstops, timeout: 90)
endif

# With another compiler for 32 bits, the library has other names for the functions of ASIO.
if host_machine.system() == 'windows' and (compiler.get_id() == 'msvc' or host_machine.cpu_family() == 'x86_64')
	asiostops = executable('asiostops', 'asiostops.cpp', cpp_args: '-D__WINDOWS_ASIO__', include_directories: ['..', '../include'], dependencies: [compiler.find_library('winmm'), compiler.find_library('ole32')])
	test('ASIO stops', asiostops, timeout: 240)
endif

if wasapi_found
	# These have the source of the library in them, to reach what is inside of it.
	wasapiclock = executable('wasapiclock', 'wasapiclock.cpp', cpp_args: '-D__WINDOWS_WASAPI__', include_directories: '../include', dependencies: deps)
	test('WASAPI clock', wasapiclock)
	wasapidevices = executable('wasapidevices', 'wasapidevices.cpp', cpp_args: '-D__WINDOWS_WASAPI__', include_directories: '../include', dependencies: deps)
	test('WASAPI devices', wasapidevices)
	wasapinamespace = executable('wasapinamespace', 'wasapinamespace.cpp', cpp_args: '-D__WINDOWS_WASAPI__', include_directories: '../include', dependencies: deps)
	test('WASAPI in a namespace', wasapinamespace)
endif

if core_dep.found()
	coredevice = executable('coredevice', 'coredevice.cpp', dependencies: [rtaudio_dep, core_dep])
	test('CoreAudio device', coredevice, is_parallel: false, timeout: 90)
	test('CoreAudio stops', streamstops, args: ['core'], is_parallel: false, timeout: 90)
	test('CoreAudio time stamps', streamtimes, args: ['core'], is_parallel: false, timeout: 180)
	# Has the source of the library in it, for a class that is not in the interface.
	coreblocks = executable('coreblocks', 'coreblocks.cpp', cpp_args: '-D__MACOSX_CORE__', dependencies: [core_dep, dependency('threads')])
	test('CoreAudio blocks', coreblocks)
	# The same, and its functions take the place of those of the system.
	coregaps = executable('coregaps', 'coregaps.cpp', cpp_args: '-D__MACOSX_CORE__', dependencies: [core_dep, dependency('threads')])
	test('CoreAudio gaps', coregaps, timeout: 240)

	coreprocess = executable('coreprocess', 'coreprocess.cpp', cpp_args: '-D__MACOSX_CORE__', dependencies: [core_dep, dependency('threads')])
	test('CoreAudio settings of the process', coreprocess)
	# Only a tool for duplexclocks.sh.
	executable('corepipe', 'corepipe.cpp', dependencies: core_dep)
endif
