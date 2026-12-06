cmake_minimum_required(VERSION 3.16)
project(streamio_probe C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(LibtorrentRasterbar REQUIRED)

add_executable(probe main.cpp)
target_link_libraries(probe PRIVATE LibtorrentRasterbar::torrent-rasterbar)

if (PS4)
	# see scripts/build-probe-ps4.sh: replaces the toolchain's link.x
	if (PS4_LINKER_SCRIPT)
		string(REPLACE "$ENV{OPENORBIS}/link.x" "${PS4_LINKER_SCRIPT}" CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS}")
	endif ()
	target_link_libraries(probe PRIVATE SceNetCtl SceSysmodule SceNet)
	# backtrace to /data/streamio-probe/crash.log on a fatal signal
	target_sources(probe PRIVATE crashlog.c)
	# Linux clock ids -> FreeBSD ones (steady_clock was running on CPU time)
	target_sources(probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../ps4/ps4_clock.c)
	target_link_options(probe PRIVATE "LINKER:--wrap=clock_gettime" "LINKER:--wrap=pthread_condattr_setclock"
		"LINKER:--wrap=pthread_create")
	target_sources(probe PRIVATE ps4_mem.c)

	# package layout: icon and the system modules OpenOrbis apps ship with (taken
	# from the toolchain's piglet sample, same files GMCA bundles via borealis)
	set(PKG_DIR ${CMAKE_BINARY_DIR}/pkg)
	set(SAMPLE $ENV{OPENORBIS}/samples/piglet)
	file(COPY ${SAMPLE}/sce_sys/icon0.png DESTINATION ${PKG_DIR}/sce_sys)
	file(COPY ${SAMPLE}/sce_sys/about/right.sprx DESTINATION ${PKG_DIR}/sce_sys/about)
	file(COPY ${SAMPLE}/sce_module/libc.prx ${SAMPLE}/sce_module/libSceFios2.prx
		DESTINATION ${PKG_DIR}/sce_module)

	add_self(probe)
	add_pkg(probe ${PKG_DIR} STRM00001 "streamio torrent probe" 0.1)
endif ()
