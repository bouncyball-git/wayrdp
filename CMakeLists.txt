cmake_minimum_required(VERSION 3.16)

# The single source of truth for the version. project() sets PROJECT_VERSION; the
# suffix marks unreleased builds and is compiled into the binary (--version / the
# startup log). packaging/arch/PKGBUILD derives its pkgver from the project() line
# below — an Arch pkgver may not contain '-', so it uses PROJECT_VERSION without the
# suffix. Bump the version here and nowhere else. The suffix defaults to empty, so a
# release/packaged binary reports the plain version; configure.sh sets it to "-dev"
# for the dev modes (debug/asan/lsan).
project(wayrdp VERSION 1.0.5 LANGUAGES C)
set(WAYRDP_VERSION_SUFFIX "" CACHE STRING "Version suffix; configure.sh sets -dev for dev builds (debug/asan/lsan)")
set(WAYRDP_VERSION "${PROJECT_VERSION}${WAYRDP_VERSION_SUFFIX}")

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Debug)
endif()

# Sanitizer: none (default), address (ASan+UBSan), or leak (LeakSanitizer).
# Accepts the legacy ON/TRUE as a synonym for "address".
set(WAYRDP_SANITIZE "none" CACHE STRING "Sanitizer to enable: none, address, or leak")
option(WAYRDP_DIAGNOSTICS "Compile the --capture-test/--input-test/--auth-test diagnostic modes" ON)
option(WAYRDP_FUZZ "Build only the libFuzzer parser harnesses (requires clang)" OFF)

add_compile_options(-Wall -Wextra)

if(WAYRDP_DIAGNOSTICS)
	add_compile_definitions(WAYRDP_DIAGNOSTICS)
endif()

string(TOLOWER "${WAYRDP_SANITIZE}" _wayrdp_san)
if(_wayrdp_san MATCHES "^(on|true|1|address|asan)$")
	add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
	add_link_options(-fsanitize=address,undefined)
elseif(_wayrdp_san MATCHES "^(leak|lsan)$")
	add_compile_options(-fsanitize=leak -fno-omit-frame-pointer -g)
	add_link_options(-fsanitize=leak)
elseif(NOT _wayrdp_san MATCHES "^(off|false|0|none|)$")
	message(FATAL_ERROR "WAYRDP_SANITIZE must be none, address, or leak (got '${WAYRDP_SANITIZE}')")
endif()

# A fuzz build is self-contained: only the harnesses + the (dependency-free)
# parser sources, compiled with clang's libFuzzer. The full server (with its
# FreeRDP/PipeWire deps) is not built here.
if(WAYRDP_FUZZ)
	if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
		message(FATAL_ERROR "WAYRDP_FUZZ requires clang — configure with: CC=clang cmake ...")
	endif()

	foreach(fz config kscreen)
		set(src fuzz/fuzz_${fz}.c)
		if(fz STREQUAL config)
			list(APPEND src src/config.c)
		else()
			list(APPEND src src/input/pointer.c)
		endif()
		list(APPEND src src/log.c) # wlog_* implementation for the parser sources
		add_executable(fuzz_${fz} ${src})
		target_include_directories(fuzz_${fz} PRIVATE src)
		target_compile_options(fuzz_${fz} PRIVATE -fsanitize=fuzzer,address,undefined -g)
		target_link_options(fuzz_${fz} PRIVATE -fsanitize=fuzzer,address,undefined)
	endforeach()

	return()
endif()

find_package(PkgConfig REQUIRED)

# Server stack (listener/peer + WinPR + makecert) — required from Phase 1 on.
pkg_check_modules(RDP REQUIRED IMPORTED_TARGET
	freerdp3
	freerdp-server3
	winpr3
	winpr-tools3
)

# Wayland capture: PipeWire data plane + sd-bus portal control plane (Phase 3).
pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
pkg_check_modules(SDBUS REQUIRED IMPORTED_TARGET libsystemd)

# H.264/AVC420 encoder (NVENC/VAAPI/x264) via libavcodec directly.
pkg_check_modules(AVCODEC REQUIRED IMPORTED_TARGET libavcodec libavutil libswscale)

# Clipboard: ext-data-control Wayland protocol (read/write the kwin clipboard with
# no window). Generate the client glue from the system protocol XML at build time.
pkg_check_modules(WAYLAND REQUIRED IMPORTED_TARGET wayland-client)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
pkg_check_modules(WAYLAND_PROTOCOLS QUIET wayland-protocols)
if(WAYLAND_PROTOCOLS_FOUND)
	pkg_get_variable(WP_DIR wayland-protocols pkgdatadir)
else()
	set(WP_DIR /usr/share/wayland-protocols)
endif()
set(EXTDC_XML ${WP_DIR}/staging/ext-data-control/ext-data-control-v1.xml)
set(EXTDC_HDR ${CMAKE_CURRENT_BINARY_DIR}/ext-data-control-v1-client-protocol.h)
set(EXTDC_SRC ${CMAKE_CURRENT_BINARY_DIR}/ext-data-control-v1-protocol.c)
add_custom_command(OUTPUT ${EXTDC_HDR}
	COMMAND ${WAYLAND_SCANNER} client-header ${EXTDC_XML} ${EXTDC_HDR}
	DEPENDS ${EXTDC_XML} VERBATIM)
add_custom_command(OUTPUT ${EXTDC_SRC}
	COMMAND ${WAYLAND_SCANNER} private-code ${EXTDC_XML} ${EXTDC_SRC}
	DEPENDS ${EXTDC_XML} VERBATIM)

add_executable(wayrdp
	${EXTDC_HDR}
	${EXTDC_SRC}
	src/clipboard/clip.c
	src/clipboard/wlclip.c
	src/clipboard/img.c
	src/audio/audio.c
	src/audio/pwaudio.c
	src/main.c
	src/server.c
	src/peer.c
	src/gfx.c
	src/session.c
	src/notice.c
	src/log.c
	src/display.c
	src/tokenstore.c
	src/auth.c
	src/config.c
	src/capture/capture.c
	src/capture/portal.c
	src/capture/pipewire.c
	src/input/uinput.c
	src/input/pointer.c
	src/encode/encoder.c
	src/encode/progressive.c
	src/encode/h264.c
	src/encode/clearcodec.c
)

find_library(PAM_LIBRARY pam REQUIRED)

set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

target_include_directories(wayrdp PRIVATE src ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(wayrdp PRIVATE PkgConfig::RDP PkgConfig::PIPEWIRE PkgConfig::SDBUS
	PkgConfig::AVCODEC PkgConfig::WAYLAND ${PAM_LIBRARY} Threads::Threads)
# SPA's POD macros type-pun; PipeWire builds with this and so must we.
target_compile_options(wayrdp PRIVATE -fno-strict-aliasing)
target_compile_definitions(wayrdp PRIVATE WAYRDP_VERSION="${WAYRDP_VERSION}")

install(TARGETS wayrdp RUNTIME DESTINATION bin)
