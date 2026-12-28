include_directories(..)
if (WIN32)
    include_directories(../include)
endif (WIN32)

# Copy the runtime DLLs next to a test executable so it runs from the build
# tree. Defined on every platform (it is called unconditionally below) and a
# no-op outside Windows.
function(copy_runtime_deps target)
    if (WIN32)
        set(runtime_dlls "$<TARGET_RUNTIME_DLLS:${target}>")
        set(copy_args "copy_if_different;${runtime_dlls};$<TARGET_FILE_DIR:${target}>")
        add_custom_command(
            TARGET ${target}
            POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E
                "$<IF:$<BOOL:${runtime_dlls}>,${copy_args},true>"
            COMMAND_EXPAND_LISTS
            VERBATIM
        )
    endif()
endfunction()

list(GET LIB_TARGETS 0 LIBRTAUDIO)

if(EMSCRIPTEN)
    add_executable(webaudio_api webaudio_api.cpp)
    target_link_libraries(webaudio_api ${LIBRTAUDIO} ${LINKLIBS})
    add_test(NAME webaudio_api COMMAND webaudio_api)

    # Keep every interactive WebAudio example in this list. CI builds the
    # aggregate `webaudio_examples` target so adding an example here makes it
    # part of the WebAssembly build validation automatically.
    set(WEBAUDIO_EXAMPLE_TARGETS)

    # Interactive browser counterpart to playsaw.cpp. Emscripten uses the
    # checked-in HTML file as its shell and produces webaudio_playsaw.html,
    # webaudio_playsaw.js and webaudio_playsaw.wasm in the build directory.
    add_executable(webaudio_playsaw webaudio_playsaw.cpp)
    target_link_libraries(webaudio_playsaw ${LIBRTAUDIO} ${LINKLIBS})
    set_target_properties(webaudio_playsaw PROPERTIES SUFFIX ".html")
    list(APPEND WEBAUDIO_EXAMPLE_TARGETS webaudio_playsaw)

    # The shell calls these functions through Module._*. Make that public JS
    # contract explicit at link time so optimized builds cannot remove or
    # rename the entry points. Keep _main because EXPORTED_FUNCTIONS replaces
    # the default export list. The WebAudio bootstrap is part of the library's
    # JavaScript integration API and is called by Module.RtAudioWeb.initialize().
    set(WEBAUDIO_PLAYSAW_EXPORTS
        _main,
        _rtaudio_web_initialize_context,
        _rtaudio_webaudio_playsaw_start,
        _rtaudio_webaudio_playsaw_stop,
        _rtaudio_webaudio_playsaw_set_frequency,
        _rtaudio_webaudio_playsaw_set_gain,
        _rtaudio_webaudio_playsaw_frequency,
        _rtaudio_webaudio_playsaw_gain,
        _rtaudio_webaudio_playsaw_meter_left,
        _rtaudio_webaudio_playsaw_meter_right,
        _rtaudio_webaudio_playsaw_is_running,
        _rtaudio_webaudio_playsaw_sample_rate,
        _rtaudio_webaudio_playsaw_buffer_frames)
    string(REPLACE ";" "" WEBAUDIO_PLAYSAW_EXPORTS "${WEBAUDIO_PLAYSAW_EXPORTS}")

    target_link_options(webaudio_playsaw PRIVATE
        "SHELL:--shell-file ${CMAKE_CURRENT_SOURCE_DIR}/webaudio_playsaw.html"
        "SHELL:--pre-js ${CMAKE_CURRENT_SOURCE_DIR}/webaudio_playsaw_graph.js"
        "-sEXIT_RUNTIME=0"
        "-sEXPORTED_FUNCTIONS=${WEBAUDIO_PLAYSAW_EXPORTS}"
    )

    add_custom_target(webaudio_examples)
    add_dependencies(webaudio_examples ${WEBAUDIO_EXAMPLE_TARGETS})
    return()
endif()

add_executable(audioprobe audioprobe.cpp)
target_link_libraries(audioprobe ${LIBRTAUDIO} ${LINKLIBS})
copy_runtime_deps(audioprobe) # just one to copy the dll in the tests/ dir

add_executable(playsaw playsaw.cpp)
target_link_libraries(playsaw ${LIBRTAUDIO} ${LINKLIBS})

add_executable(playraw playraw.cpp)
target_link_libraries(playraw ${LIBRTAUDIO} ${LINKLIBS})

add_executable(record record.cpp)
target_link_libraries(record ${LIBRTAUDIO} ${LINKLIBS})

add_executable(duplex duplex.cpp)
target_link_libraries(duplex ${LIBRTAUDIO} ${LINKLIBS})

add_executable(apinames apinames.cpp)
target_link_libraries(apinames ${LIBRTAUDIO} ${LINKLIBS})

add_executable(testall testall.cpp)
target_link_libraries(testall ${LIBRTAUDIO} ${LINKLIBS})

add_executable(teststops teststops.cpp)
target_link_libraries(teststops ${LIBRTAUDIO} ${LINKLIBS})

add_executable(devicelost devicelost.cpp)
target_link_libraries(devicelost ${LIBRTAUDIO} ${LINKLIBS})

add_executable(streamstops streamstops.cpp)
target_link_libraries(streamstops ${LIBRTAUDIO} ${LINKLIBS})

add_executable(streamtimes streamtimes.cpp)
target_link_libraries(streamtimes ${LIBRTAUDIO} ${LINKLIBS} ${CMAKE_DL_LIBS})

add_executable(duplexgaps duplexgaps.cpp)
target_link_libraries(duplexgaps ${LIBRTAUDIO} ${LINKLIBS})

add_executable(streamchain streamchain.cpp)
target_link_libraries(streamchain ${LIBRTAUDIO} ${LINKLIBS})

if (RTAUDIO_API_PIPE)
  add_executable(pipedevices pipedevices.cpp)
  target_link_libraries(pipedevices ${LIBRTAUDIO} ${LINKLIBS})
  add_executable(pipecycles pipecycles.cpp)
  target_link_libraries(pipecycles ${LIBRTAUDIO} ${LINKLIBS})
  add_executable(piperealtime piperealtime.cpp)
  target_link_libraries(piperealtime ${LIBRTAUDIO} ${LINKLIBS})
  # Has the source of the library in it, for a class that is not in the interface.
  add_executable(pipefifo pipefifo.cpp)
  target_compile_definitions(pipefifo PRIVATE __LINUX_PIPE__)
  target_include_directories(pipefifo PRIVATE ${INCDIRS})
  target_link_libraries(pipefifo ${LINKLIBS})
  add_test(NAME pipefifo COMMAND pipefifo)
endif()

if (RTAUDIO_API_ALSA OR RTAUDIO_API_PULSE)
  add_executable(duplexclocks duplexclocks.cpp)
  target_link_libraries(duplexclocks ${LIBRTAUDIO} ${LINKLIBS})
endif()

add_executable(formats formats.cpp)
target_link_libraries(formats ${LIBRTAUDIO} ${LINKLIBS})

add_test(NAME apinames COMMAND apinames)

if (RTAUDIO_API_ALSA)
    add_executable(alsalost alsalost.cpp)
    target_link_libraries(alsalost ${LIBRTAUDIO} ${LINKLIBS} ${CMAKE_DL_LIBS})
    add_test(NAME alsalost COMMAND alsalost)
endif()

# Counts what the audio threads allocate, with RtAudio in the program, in a library
# that is loaded at run time, and in both. They have the source of the library in them.
if (RTAUDIO_API_CORE OR (RTAUDIO_API_ALSA AND CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    if (RTAUDIO_API_CORE)
        set(CALLBACKMEMORY_API __MACOSX_CORE__)
    else()
        set(CALLBACKMEMORY_API __LINUX_ALSA__)
    endif()
    add_library(callbackmemorylib MODULE callbackmemorylib.cpp)
    target_compile_definitions(callbackmemorylib PRIVATE ${CALLBACKMEMORY_API})
    target_link_libraries(callbackmemorylib ${LINKLIBS})
    add_executable(callbackmemory callbackmemory.cpp callbackmemorylib.cpp)
    target_compile_definitions(callbackmemory PRIVATE ${CALLBACKMEMORY_API} CALLBACKMEMORY_INSIDE)
    target_link_libraries(callbackmemory ${LINKLIBS} ${CMAKE_DL_LIBS})
    add_executable(callbackmemoryloader callbackmemory.cpp)
    target_link_libraries(callbackmemoryloader ${LINKLIBS} ${CMAKE_DL_LIBS})
    add_test(NAME callbackmemory COMMAND callbackmemory)
    add_test(NAME callbackmemory_loaded COMMAND callbackmemoryloader $<TARGET_FILE:callbackmemorylib>)
    add_test(NAME callbackmemory_both COMMAND callbackmemory $<TARGET_FILE:callbackmemorylib>)
    set_tests_properties(callbackmemory callbackmemory_loaded callbackmemory_both PROPERTIES SKIP_RETURN_CODE 77)
endif()

# These two stand in front of the functions of the library, which works like this
# with Linux.
if (RTAUDIO_API_JACK AND jack_FOUND AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(jackdevices jackdevices.cpp)
    target_include_directories(jackdevices PRIVATE ${INCDIRS})
    target_link_libraries(jackdevices ${LIBRTAUDIO} ${LINKLIBS})
    add_test(NAME jackdevices COMMAND jackdevices)
endif()

if (RTAUDIO_API_PULSE AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(pulsedevices pulsedevices.cpp)
    target_include_directories(pulsedevices PRIVATE ${INCDIRS})
    target_link_libraries(pulsedevices ${LIBRTAUDIO} ${LINKLIBS})
    add_test(NAME pulsedevices COMMAND pulsedevices)
endif()

# These two have the source of the library in them, and their functions take the
# place of the device or the driver. So they need neither of them.
if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(Threads REQUIRED)
    add_executable(ossstops ossstops.cpp)
    target_compile_definitions(ossstops PRIVATE __LINUX_OSS__)
    target_link_libraries(ossstops Threads::Threads)
    add_test(NAME ossstops COMMAND ossstops)
endif()

# With another compiler for 32 bits, the library has other names for the functions of ASIO.
if (WIN32 AND (MSVC OR CMAKE_SIZEOF_VOID_P EQUAL 8))
    add_executable(asiostops asiostops.cpp)
    target_compile_definitions(asiostops PRIVATE __WINDOWS_ASIO__)
    target_link_libraries(asiostops winmm ole32)
    add_test(NAME asiostops COMMAND asiostops)
endif()

if (RTAUDIO_API_WASAPI)
    # These have the source of the library in them, to reach what is inside of it.
    add_executable(wasapiclock wasapiclock.cpp)
    target_compile_definitions(wasapiclock PRIVATE __WINDOWS_WASAPI__)
    target_link_libraries(wasapiclock ${LINKLIBS})
    add_test(NAME wasapiclock COMMAND wasapiclock)
    add_executable(wasapidevices wasapidevices.cpp)
    target_compile_definitions(wasapidevices PRIVATE __WINDOWS_WASAPI__)
    target_link_libraries(wasapidevices ${LINKLIBS})
    add_test(NAME wasapidevices COMMAND wasapidevices)
    add_executable(wasapinamespace wasapinamespace.cpp)
    target_compile_definitions(wasapinamespace PRIVATE __WINDOWS_WASAPI__)
    target_link_libraries(wasapinamespace ${LINKLIBS})
    add_test(NAME wasapinamespace COMMAND wasapinamespace)
endif()

if (RTAUDIO_API_CORE)
    add_executable(coredevice coredevice.cpp)
    target_link_libraries(coredevice ${LIBRTAUDIO} ${LINKLIBS})
    add_test(NAME coredevice COMMAND coredevice)
    add_test(NAME streamstops COMMAND streamstops core)
    add_test(NAME streamtimes COMMAND streamtimes core)
    set_tests_properties(coredevice streamstops streamtimes PROPERTIES SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)

    # Has the source of the library in it, for a class that is not in the interface.
    add_executable(coreblocks coreblocks.cpp)
    target_compile_definitions(coreblocks PRIVATE __MACOSX_CORE__)
    target_link_libraries(coreblocks ${LINKLIBS})
    add_test(NAME coreblocks COMMAND coreblocks)

    # The same, and its functions take the place of those of the system.
    add_executable(coregaps coregaps.cpp)
    target_compile_definitions(coregaps PRIVATE __MACOSX_CORE__)
    target_link_libraries(coregaps ${LINKLIBS})
    add_test(NAME coregaps COMMAND coregaps)

    add_executable(coreprocess coreprocess.cpp)
    target_compile_definitions(coreprocess PRIVATE __MACOSX_CORE__)
    target_link_libraries(coreprocess ${LINKLIBS})
    add_test(NAME coreprocess COMMAND coreprocess)

    # Only a tool for duplexclocks.sh.
    add_executable(corepipe corepipe.cpp)
    target_link_libraries(corepipe ${LINKLIBS})
endif()
