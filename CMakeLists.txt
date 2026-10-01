# LunaLux PyroWave codec plugin.
#
# Two backends behind one ABI, chosen here and nowhere else (ADR 0028):
#
#   Darwin  arm64  -> PyroWave's Metal port, vendored under
#                     vendor/pyrowave/metal, compiled into a static archive.
#   Linux   x86_64 -> PyroWave's own Vulkan implementation, vendored whole
#                     under vendor/pyrowave/vulkan with the Granite subset it
#                     links, added as a subdirectory.
#
# CMake, because both vendored trees are CMake projects with generated shader
# headers and compile settings of their own: reproducing either in a Makefile
# would mean re-authoring upstream's build and then keeping it in step across
# every re-vendor.
#
# The two are treated differently on purpose and the difference is worth
# reading once. The Metal port is four source files, so this file compiles
# them directly and mirrors upstream's twelve lines of compile settings in a
# block marked as such -- `add_subdirectory` on upstream's own CMakeLists
# would build a second dylib, and a codec plugin is one file a host dlopens
# out of a directory. The Vulkan tree is PyroWave *plus* granite-vulkan:
# sixty-odd source files across eleven directories with a page of GRANITE_*
# options behind them, and re-authoring that here is exactly the trap the
# paragraph above describes. So it is added as a subdirectory with
# EXCLUDE_FROM_ALL, configured the way upstream's own library-only branch
# configures it, and only the static libraries are linked in. Nothing extra
# is built and nothing extra is exported: `scripts/build.sh` still asserts
# that this plugin's whole exported surface is one symbol.

cmake_minimum_required(VERSION 3.20)

project(lunalux-codec-pyrowave
	VERSION 0.4.0
	DESCRIPTION "PyroWave codec plugin for LunaLux 2110"
	LANGUAGES C CXX)

if(APPLE)
	enable_language(OBJC)
	enable_language(OBJCXX)
	set(LLP_BACKEND "metal")
	if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
		message(FATAL_ERROR
			"The Metal backend is arm64 only. PyroWave's Metal port needs the "
			"Apple7 GPU family, so Intel and AMD Macs are out (see vendor/VENDORING.md).")
	endif()
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
	set(LLP_BACKEND "vulkan")
else()
	message(FATAL_ERROR
		"No PyroWave backend for ${CMAKE_SYSTEM_NAME}: this plugin builds on "
		"macOS (Metal) and Linux (Vulkan). See ADR 0028.")
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
	set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(LLP_SHARED_SOURCES
	src/describe.c
	src/config.c
	src/chroma422.c
	src/errors.c
	src/handles.c
	src/encoder.c
	src/decoder.c
	src/timing.c)

if(LLP_BACKEND STREQUAL "metal")

	set(PYROWAVE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/vendor/pyrowave/metal)

	# --- the vendored Metal port, as a static archive ---------------------
	# Mirrors vendor/pyrowave/metal/CMakeLists.txt. Two deliberate differences:
	# PYROWAVE_EXPORT_SYMBOLS is NOT defined (nothing of PyroWave's is exported
	# from our dylib -- only lunalux_codec_* is), and this is STATIC, not SHARED.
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

	set(LLP_BACKEND_SOURCES
		src/metal/device.m
		src/metal/decode.m
		src/metal/errors.c)
	set(LLP_BACKEND_LIBS pyrowave-metal-static)

else()

	set(PYROWAVE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/vendor/pyrowave/vulkan)

	# --- Granite and the vendored Vulkan implementation -------------------
	# These are upstream's own library-only settings, copied from the
	# `elseif (PROJECT_IS_TOP_LEVEL AND NOT TARGET granite-vulkan)` branch of
	# vendor/pyrowave/vulkan/CMakeLists.txt, which is the configuration
	# upstream ships a shared library from. We set them here rather than let
	# that branch run, because it only runs when PyroWave is the top-level
	# project and here it is not: it is a subdirectory of this plugin.
	#
	# Two are ours rather than upstream's and both are load-bearing for a
	# plugin, as opposed to an application:
	#   GRANITE_HIDDEN            - everything Granite defines is hidden, so
	#                               none of it reaches this dylib's exported
	#                               surface. Upstream's own option text says
	#                               this is what it is for.
	#   GRANITE_POSITION_INDEPENDENT - a static archive linked into a shared
	#                               library has to be PIC.
	set(GRANITE_VULKAN_SHADER_MANAGER_RUNTIME_COMPILER OFF CACHE BOOL "" FORCE)
	set(GRANITE_SHADER_COMPILER_OPTIMIZE OFF CACHE BOOL "" FORCE)
	set(GRANITE_POSITION_INDEPENDENT ON CACHE BOOL "" FORCE)
	set(GRANITE_SHIPPING ON CACHE BOOL "" FORCE)
	set(GRANITE_HIDDEN ON CACHE BOOL "" FORCE)
	set(GRANITE_VULKAN_SPIRV_CROSS OFF CACHE BOOL "" FORCE)
	set(GRANITE_VULKAN_SYSTEM_HANDLES OFF CACHE BOOL "" FORCE)
	set(GRANITE_RENDERER OFF CACHE BOOL "" FORCE)
	set(GRANITE_VULKAN_FOSSILIZE OFF CACHE BOOL "" FORCE)
	set(GRANITE_PLATFORM "null" CACHE STRING "" FORCE)
	set(GRANITE_INSTALL_TARGETS OFF CACHE BOOL "" FORCE)
	set(GRANITE_TOOLS OFF CACHE BOOL "" FORCE)
	set(PYROWAVE_DEVEL OFF CACHE BOOL "" FORCE)
	set(PYROWAVE_UTILS OFF CACHE BOOL "" FORCE)

	add_subdirectory(${PYROWAVE_DIR}/Granite ${CMAKE_CURRENT_BINARY_DIR}/granite EXCLUDE_FROM_ALL)
	add_subdirectory(${PYROWAVE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/pyrowave EXCLUDE_FROM_ALL)

	# --- upstream's C API, as a static archive ----------------------------
	# The `pyrowave` target upstream defines is the C++ implementation only;
	# the C entry points this plugin actually calls live in one more
	# translation unit, `pyrowave_c.cpp`, which upstream compiles into a
	# shared library of its own. A codec plugin is one file a host dlopens
	# out of a directory, so that shared library is no use to us and the
	# translation unit is compiled here instead -- the same thing this file
	# does with the Metal port's four sources, and for the same reason.
	#
	# PYROWAVE_EXPORT_SYMBOLS is deliberately NOT defined: with it, every
	# `pyrowave_*` entry point would carry default visibility and land in
	# this plugin's exported surface, which ruling 2 says is one symbol.
	add_library(pyrowave-c-static STATIC ${PYROWAVE_DIR}/pyrowave_c.cpp)
	target_link_libraries(pyrowave-c-static PUBLIC pyrowave granite-vulkan)
	target_compile_options(pyrowave-c-static PRIVATE
		-Wall -Wextra -Wshadow -Wno-comment -Wno-missing-field-initializers
		-fvisibility=hidden)
	set_target_properties(pyrowave-c-static PROPERTIES POSITION_INDEPENDENT_CODE ON)

	set(LLP_BACKEND_SOURCES
		src/vulkan/device.c
		src/vulkan/decode.c
		src/vulkan/encode.c
		src/vulkan/dmabuf.c
		src/vulkan/errors.c)
	# granite-vulkan comes along as pyrowave's own PRIVATE dependency; naming
	# it here too is what gets `volk` and the Vulkan headers onto the include
	# path of our own C files, which include <vulkan/vulkan.h> before
	# pyrowave.h as that header insists.
	set(LLP_BACKEND_LIBS pyrowave-c-static pyrowave granite-vulkan)

endif()

# --- the plugin -----------------------------------------------------------
add_library(lunalux-codec-pyrowave SHARED
	${LLP_SHARED_SOURCES}
	${LLP_BACKEND_SOURCES})

target_include_directories(lunalux-codec-pyrowave
	PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
	PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
	        ${CMAKE_CURRENT_SOURCE_DIR}/src/${LLP_BACKEND}
	        ${PYROWAVE_DIR})

target_compile_definitions(lunalux-codec-pyrowave PRIVATE
	LUNALUX_PYROWAVE_VERSION="${PROJECT_VERSION}")

# Everything hidden unless it says otherwise: the only exported symbols are the
# ones carrying __attribute__((visibility("default"))) in src/, which is the
# ABI and nothing else. `scripts/build.sh` checks that claim after linking.
target_compile_options(lunalux-codec-pyrowave PRIVATE
	-Wall -Wextra -Wshadow -Werror -fvisibility=hidden
	$<$<COMPILE_LANGUAGE:OBJC>:-fobjc-arc>)

target_link_libraries(lunalux-codec-pyrowave PRIVATE ${LLP_BACKEND_LIBS})

if(APPLE)
	find_library(METAL_LIBRARY Metal REQUIRED)
	find_library(IOSURFACE_LIBRARY IOSurface REQUIRED)
	find_library(FOUNDATION_LIBRARY Foundation REQUIRED)
	target_link_libraries(lunalux-codec-pyrowave PRIVATE
		${METAL_LIBRARY} ${IOSURFACE_LIBRARY} ${FOUNDATION_LIBRARY})
else()
	# A static archive of C++ linked into a C shared library still needs the
	# C++ runtime, and Granite starts threads of its own.
	find_package(Threads REQUIRED)
	target_link_libraries(lunalux-codec-pyrowave PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
	set_target_properties(lunalux-codec-pyrowave PROPERTIES LINKER_LANGUAGE CXX)

	# **The one-symbol assertion, enforced rather than checked.** On Darwin
	# hidden visibility alone is enough and `scripts/build.sh` verifies it
	# with `nm`. On Linux a shared object's dynamic symbol table also carries
	# the linker's own names -- `_init`, `_fini`, `__bss_start`, `_edata`,
	# `_end` -- and a static archive of someone else's C++ can contribute
	# weak vague-linkage symbols that `-fvisibility=hidden` does not reach.
	# A version script says what is global once, for the whole link, and is
	# what makes the same claim true on both platforms. Upstream does exactly
	# this for its own shared library (`vendor/pyrowave/vulkan/link.T`).
	#
	# `--no-undefined` is the other half of the same idea. A shared object
	# may carry unresolved symbols by default and find them at load time,
	# which turns a missing translation unit into a `dlopen` failure in
	# someone else's process. A plugin that cannot be loaded should fail to
	# build.
	target_link_options(lunalux-codec-pyrowave PRIVATE
		-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/exports.map
		-Wl,--exclude-libs,ALL
		-Wl,--no-undefined)
endif()

# A plugin is a bare library the host dlopens by path: no `lib` prefix, no
# version suffix, so the file on disk is `lunalux-codec-pyrowave.dylib` or
# `lunalux-codec-pyrowave.so`.
set_target_properties(lunalux-codec-pyrowave PROPERTIES
	PREFIX ""
	OUTPUT_NAME "lunalux-codec-pyrowave")

# --- the dlopen harness ---------------------------------------------------
# Deliberately links nothing of the plugin: it finds every entry point through
# dlsym, which is the only way to prove a host can.
#
# On Linux it also carries a GPU producer (`tools/dmabuf_producer.c`), because
# ruling 10's frame kind cannot be exercised without something to produce one.
# It compiles against the Vulkan headers already vendored under Granite and
# links **no** Vulkan library: the loader is dlopened, so building the probe
# still requires nothing of the machine beyond a C compiler.
if(APPLE)
	set(LLP_PROBE_SOURCES tools/probe.c)
else()
	set(LLP_PROBE_SOURCES tools/probe.c tools/dmabuf_producer.c)
endif()

add_executable(lunalux-codec-probe ${LLP_PROBE_SOURCES})
target_include_directories(lunalux-codec-probe PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/tools)
target_compile_options(lunalux-codec-probe PRIVATE
	-Wall -Wextra -Werror $<$<COMPILE_LANGUAGE:OBJC>:-fobjc-arc>)
if(APPLE)
	target_link_libraries(lunalux-codec-probe PRIVATE
		${METAL_LIBRARY} ${IOSURFACE_LIBRARY} ${FOUNDATION_LIBRARY})
else()
	target_include_directories(lunalux-codec-probe PRIVATE
		${PYROWAVE_DIR}/Granite/third_party/khronos/vulkan-headers/include)
	target_link_libraries(lunalux-codec-probe PRIVATE m ${CMAKE_DL_LIBS})
endif()
if(APPLE)
	set_source_files_properties(tools/probe.c PROPERTIES LANGUAGE OBJC)
endif()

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
	${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src
	${CMAKE_CURRENT_SOURCE_DIR}/src/${LLP_BACKEND} ${PYROWAVE_DIR})
target_compile_options(test-chroma422 PRIVATE -Wall -Wextra -Werror)
add_test(NAME chroma422 COMMAND test-chroma422)

# Everything else goes through the same dlopen harness a host would use.
set(PLUGIN_PATH $<TARGET_FILE:lunalux-codec-pyrowave>)

# Which frame path the round trip takes is the platform's answer, not a
# preference: Darwin has a surface frame kind and Linux does not (ruling 5),
# so the `--path gpu` runs below only exist where one does.
#
# The known answer is per backend for the same reason: it is a known answer
# for *this build's bitstream*, and the two backends are two different
# implementations of the same codec. They agree on the picture to within
# C-01's quality floor -- the round trips above are what check that -- and
# they do not agree byte for byte: the same frame at the same rate ceiling
# comes out 114960 bytes through Vulkan against 114952 through Metal. A
# single file would either have to be loosened until it caught nothing, or
# would fail on whichever platform did not generate it.
# Since C-11 both platforms have a GPU-resident frame kind, so `gpu` is the
# primary path on both -- an IOSurface on one, a dma-buf on the other. A
# machine whose driver cannot import a dma-buf has `describe` say so and the
# probe stops with that sentence rather than a Vulkan error, which is the
# refusal ADR 0029 section 5 asks for; the host-planes runs below cover it
# either way.
if(APPLE)
	set(LLP_PRIMARY_PATH gpu)
	set(LLP_GOLDEN ${CMAKE_CURRENT_SOURCE_DIR}/tests/golden-metal.txt)
else()
	set(LLP_PRIMARY_PATH gpu)
	set(LLP_GOLDEN ${CMAKE_CURRENT_SOURCE_DIR}/tests/golden-vulkan.txt)
endif()

add_test(NAME describe COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} describe)
add_test(NAME landmines COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} landmines)
add_test(NAME roundtrip-1080p-10bit-444
	COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} roundtrip
	        --width 1920 --height 1080 --depth 10 --chroma 444 --frames 30
	        --path ${LLP_PRIMARY_PATH})
add_test(NAME roundtrip-host-planes
	COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} roundtrip
	        --width 1920 --height 1080 --depth 10 --chroma 444 --frames 10 --path planes)
add_test(NAME roundtrip-8bit-420
	COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} roundtrip
	        --width 1280 --height 720 --depth 8 --chroma 420 --frames 10
	        --path ${LLP_PRIMARY_PATH})
add_test(NAME loss COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} loss)
add_test(NAME golden COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} golden
	        --golden ${LLP_GOLDEN})

# Ruling 1's crossing, across the real ABI: a 4:2:2 frame into a 4:4:4 codec
# and back out, at C-01's quality floor. The conversion is exactly
# invertible, so this may not be worse than the 4:4:4 round trip above.
add_test(NAME chroma422-path
	COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} chroma422
	        --width 1920 --height 1080 --depth 10)

# Ruling 10's acquire fence, on the one platform that has the frame kind: a
# frame handed over while the producer's queue is still writing it must encode
# the picture the producer wrote. See `run_dmabuf_fence` for what this does
# and deliberately does not assert.
if(NOT APPLE)
	add_test(NAME dmabuf-fence
		COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} dmabuf-fence
		        --width 1920 --height 1080 --depth 10)
	set_tests_properties(dmabuf-fence PROPERTIES TIMEOUT 45)
endif()

# ADR 0026's consequence, asserted: every byte `encode_take` returns is
# bitstream or zero, so the same frame encodes to the same wire bytes. This
# test fails without vendor/patches/zero-sign-bank-padding.patch.
#
# At 1 bpp, because the rate control has to trim this picture there (C-13):
# the frame-after-noise check only reads the rate control's table when the
# picture is over its budget, and at the default 6 bpp it is not, so a
# resolve that read another frame's operations passed. At 1 bpp that fails.
add_test(NAME determinism
	COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} determinism
	        --width 1280 --height 720 --depth 10 --bpp 1000)

# C-14: the quantizer records a block's statistics in `errors[0..msb + 1]`,
# 15 entries, so no quantized coefficient may reach 2^14. This builds the
# frame that reaches the analytic maximum (luma HH at level 4, 12 418, msb
# 13) and checks off the wire that it does and that no picture goes past it.
# It fails if a change to the quant resolution or the transform's gain moves
# the maximum past the array.
add_test(NAME bounds
	COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} bounds
	        --width 1920 --height 1080 --depth 10)

# C-16: a process whose only instance comes and goes, 100 times. On Vulkan
# the device used to go with it, and the NVIDIA driver could not be loaded a
# 19th time: the 18th encoder_create failed. The device now lives as long as
# the process.
add_test(NAME churn
	COMMAND lunalux-codec-probe --plugin ${PLUGIN_PATH} churn
	        --frames 100 --width 640 --height 360 --depth 10)

foreach(t describe landmines roundtrip-1080p-10bit-444 roundtrip-host-planes
          roundtrip-8bit-420 loss golden chroma422-path determinism bounds churn)
	# Every one of these drives a real GPU and none of them may become a
	# hardware-run-length problem: the project's cap is 45 s (agent-workflow.md).
	set_tests_properties(${t} PROPERTIES TIMEOUT 45)
endforeach()
set_tests_properties(chroma422 PROPERTIES TIMEOUT 45)
