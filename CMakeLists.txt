cmake_minimum_required(VERSION 3.16)
project(wayrdp C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Debug)
endif()

option(WAYRDP_SANITIZE "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)

add_compile_options(-Wall -Wextra)

if(WAYRDP_SANITIZE)
	add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
	add_link_options(-fsanitize=address,undefined)
endif()

find_package(PkgConfig REQUIRED)

# Not REQUIRED yet: Phase 0 stubs must build before the libs are wired in.
# As each subsystem is implemented, link the matching imported targets and
# promote these to REQUIRED.
pkg_check_modules(FREERDP freerdp3)
pkg_check_modules(FREERDP_SERVER freerdp-server3)
pkg_check_modules(WINPR winpr3)
pkg_check_modules(PIPEWIRE libpipewire-0.3)
pkg_check_modules(DBUS dbus-1)
pkg_check_modules(AVCODEC libavcodec)
pkg_check_modules(AVUTIL libavutil)

add_executable(wayrdp
	src/main.c
	src/server.c
	src/capture/capture.c
	src/input/input.c
	src/encode/encoder.c
)

target_include_directories(wayrdp PRIVATE src)

install(TARGETS wayrdp RUNTIME DESTINATION bin)
