
noinst_PROGRAMS = audioprobe playsaw playraw record duplex apinames testall teststops devicelost streamstops streamtimes duplexgaps streamchain formats

AM_CXXFLAGS = -Wall -I$(top_srcdir)

audioprobe_SOURCES = audioprobe.cpp
audioprobe_LDADD = $(top_builddir)/librtaudio.la

playsaw_SOURCES = playsaw.cpp
playsaw_LDADD = $(top_builddir)/librtaudio.la

playraw_SOURCES = playraw.cpp
playraw_LDADD = $(top_builddir)/librtaudio.la

record_SOURCES = record.cpp
record_LDADD = $(top_builddir)/librtaudio.la

duplex_SOURCES = duplex.cpp
duplex_LDADD = $(top_builddir)/librtaudio.la

apinames_SOURCES = apinames.cpp
apinames_LDADD = $(top_builddir)/librtaudio.la

testall_SOURCES = testall.cpp
testall_LDADD = $(top_builddir)/librtaudio.la

teststops_SOURCES = teststops.cpp
teststops_LDADD = $(top_builddir)/librtaudio.la

devicelost_SOURCES = devicelost.cpp
devicelost_LDADD = $(top_builddir)/librtaudio.la

streamstops_SOURCES = streamstops.cpp
streamstops_LDADD = $(top_builddir)/librtaudio.la

streamtimes_SOURCES = streamtimes.cpp
streamtimes_LDADD = $(top_builddir)/librtaudio.la $(dl_libs)

duplexgaps_SOURCES = duplexgaps.cpp
duplexgaps_LDADD = $(top_builddir)/librtaudio.la

streamchain_SOURCES = streamchain.cpp
streamchain_LDADD = $(top_builddir)/librtaudio.la

formats_SOURCES = formats.cpp
formats_LDADD = $(top_builddir)/librtaudio.la

EXTRA_DIST = Windows CMakeLists.txt callbackend.h alsalost.cpp ossstops.cpp asiostops.cpp coredevice.cpp coreblocks.cpp coregaps.cpp coreprocess.cpp corepipe.cpp wasapiclock.cpp wasapidevices.cpp wasapinamespace.cpp jackdevices.cpp pulsedevices.cpp jacklost.sh pulselost.sh pipelost.sh pipecycles.cpp piperealtime.cpp pipedevices.cpp pipedevices.sh duplexclocks.cpp duplexclocks.sh streamtimes.sh pipedevice.c jackkill.c callbackmemory.cpp callbackmemorylib.cpp callbackmemory.h pipefifo.cpp

TESTS = apinames
