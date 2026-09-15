# LunaLux PyroWave codec plugin — arm64 macOS.
#
# CMake, because the vendored Metal port is a CMake project and its sources
# are Objective-C++ with ARC and a generated MSL header: reproducing that in a
# Makefile would mean re-authoring upstream's build and then keeping the two in
# step across every re-vendor. What is NOT done is `add_subdirectory` on
# upstream's own CMakeLists, because that builds a second `.dylib`: a codec
# plugin is one file the host dlopens out of a directory, so the port is
# compiled into a static archive and linked in. The twelve lines that mirror
# upstream's compile settings are marked below and are the only build coupling
# a re-vendor has to check.

cmake_minimum_required(VERSION 3.20)

project(lunalux-codec-pyrowave
	VERSION 0.1.0
	DESCRIPTION "PyroWave codec plugin for LunaLux 2110"
	LANGUAGES C CXX OBJC OBJCXX)

if(NOT APPLE)
	message(FATAL_ERROR "This plugin is macOS only: it wraps PyroWave's Metal port.")
endif()

if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
	message(FATAL_ERROR
		"This plugin is arm64 only. PyroWave's Metal port needs the Apple7 GPU "
		"family, so Intel and AMD Macs are out (see vendor/VENDORING.md).")
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
	set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(PYROWAVE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/vendor/pyrowave/metal)

# --- the vendored Metal port, as a static archive -------------------------
# Mirrors vendor/pyrowave/metal/CMakeLists.txt. Two deliberate differences:
# PYROWAVE_EXPORT_SYMBOLS is NOT defined (nothing of PyroWave's is exported
# from our dylib — only lunalux_codec_* is), and this is STATIC, not SHARED.
add_library(pyrowave-metal-static STATIC
	${PYROWAVE_DIR}/pyrowave_common.mm
	${PYROWAVE_DIR}/pyrowave_decoder.mm
	${PYROWAVE_DIR}/pyrowave_encoder.mm
	${PYROWAVE_DIR}/pyrowave_bitstream.cpp)

target_include_directories(pyrowave-metal-static PUBLIC ${PYROWAVE_DIR})
# See vendor/patches/quiet-bitstream-log.patch: a corrupt packet is normal
# input on a lossy receive path, and this plugin may not narrate the host's
# stderr about it. The host reads LUNALUX_CODEC_ERR_CORRUPT_PACKET instead.
target_compile_definitions(pyrowave-metal-static PRIVATE PYROWAVE_BITSTREAM_QUIET)
target_compile_options(pyrowave-metal-static PRIVATE
	-Wall -Wextra -Wshadow -fvisibility=hidden
	$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
set_target_properties(pyrowave-metal-static PROPERTIES POSITION_INDEPENDENT_CODE ON)

# --- the plugin -----------------------------------------------------------
add_library(lunalux-codec-pyrowave SHARED
	src/describe.c
	src/config.c
	src/chroma422.c
	src/errors.c
	src/handles.c
	src/device.m
	src/encoder.m
	src/decoder.m)

target_include_directories(lunalux-codec-pyrowave
	PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
	PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

target_compile_definitions(lunalux-codec-pyrowave PRIVATE
	LUNALUX_PYROWAVE_VERSION="${PROJECT_VERSION}")

# Everything hidden unless it says otherwise: the only exported symbols are the
# ones carrying __attribute__((visibility("default"))) in src/, which is the
# ABI and nothing else. `scripts/build.sh` checks that claim after linking.
target_compile_options(lunalux-codec-pyrowave PRIVATE
	-Wall -Wextra -Wshadow -Werror -fvisibility=hidden
	$<$<COMPILE_LANGUAGE:OBJC>:-fobjc-arc>)

find_library(METAL_LIBRARY Metal REQUIRED)
find_library(IOSURFACE_LIBRARY IOSurface REQUIRED)
find_library(FOUNDATION_LIBRARY Foundation REQUIRED)

target_link_libraries(lunalux-codec-pyrowave PRIVATE
	pyrowave-metal-static
	${METAL_LIBRARY} ${IOSURFACE_LIBRARY} ${FOUNDATION_LIBRARY})

# A plugin is a bare `.dylib` the host dlopens by path: no `lib` prefix, no
# version suffix, so the file on disk is `lunalux-codec-pyrowave.dylib`.
set_target_properties(lunalux-codec-pyrowave PROPERTIES
	PREFIX ""
	OUTPUT_NAME "lunalux-codec-pyrowave")

# --- the dlopen harness ---------------------------------------------------
# Deliberately links nothing of the plugin: it finds every entry point through
# dlsym, which is the only way to prove a host can.
add_executable(lunalux-codec-probe tools/probe.m)
target_include_directories(lunalux-codec-probe PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/tools)
target_compile_options(lunalux-codec-probe PRIVATE
	-Wall -Wextra -Werror $<$<COMPILE_LANGUAGE:OBJC>:-fobjc-arc>)
target_link_libraries(lunalux-codec-probe PRIVATE
	${METAL_LIBRARY} ${IOSURFACE_LIBRARY} ${FOUNDATION_LIBRARY})

# --- tests ----------------------------------------------------------------
enable_testing()

# The chroma conversion is unit tested directly: it is the one piece with no
# GPU in it. It is reachable across the ABI since ruling 1 gave it a 4:2:2
# enumerator, and the `chroma422-path` test below drives it that way; these
# unit tests stay because they cover the cases a measurement run does not
# produce (the extremes, the last column with no right neighbour, odd
# heights, both depths, a one-sample-wide plane).
add_executable(test-chroma422 tests/test_chroma422.c src/chroma422.c)
target_include_directories(test-chroma422 PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src ${PYROWAVE_DIR})
target_compile_options(test-chroma422 PRIVATE -Wall -Wextra -Werror)
add_test(NAME chroma422 COMMAND test-chroma422)

# Everything else goes through the same dlopen harness a host would use.
set(PLUGIN_PATH $<TARGET_FILE:lunalux-codec-pyrowave>)

add_test(NAME describe COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} describe)
add_test(NAME landmines COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} landmines)
add_test(NAME roundtrip-1080p-10bit-444
	COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} roundtrip
	        --width 1920 --height 1080 --depth 10 --chroma 444 --frames 30)
add_test(NAME roundtrip-host-planes
	COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} roundtrip
	        --width 1920 --height 1080 --depth 10 --chroma 444 --frames 10 --path planes)
add_test(NAME roundtrip-8bit-420
	COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} roundtrip
	        --width 1280 --height 720 --depth 8 --chroma 420 --frames 10)
add_test(NAME loss COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} loss)
add_test(NAME golden COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} golden
	        --golden ${CMAKE_CURRENT_SOURCE_DIR}/tests/golden.txt)

# Ruling 1's crossing, across the real ABI: a 4:2:2 frame into a 4:4:4 codec
# and back out, at C-01's quality floor. The conversion is exactly
# invertible, so this may not be worse than the 4:4:4 round trip above.
add_test(NAME chroma422-path
	COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} chroma422
	        --width 1920 --height 1080 --depth 10)

# ADR 0026's consequence, asserted: every byte `encode_take` returns is
# bitstream or zero, so the same frame encodes to the same wire bytes. This
# test fails without vendor/patches/zero-sign-bank-padding.patch.
add_test(NAME determinism
	COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} determinism
	        --width 1280 --height 720 --depth 10)

foreach(t describe landmines roundtrip-1080p-10bit-444 roundtrip-host-planes
          roundtrip-8bit-420 loss golden chroma422-path determinism)
	# Every one of these drives a real GPU and none of them may become a
	# hardware-run-length problem: the project's cap is 45 s (agent-workflow.md).
	set_tests_properties(${t} PROPERTIES TIMEOUT 45)
endforeach()
set_tests_properties(chroma422 PROPERTIES TIMEOUT 45)
