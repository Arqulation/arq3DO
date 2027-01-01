cmake_minimum_required(VERSION 3.13)
project(arq3DO C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
add_compile_options(-Wall -Wextra -Wno-unused-parameter)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^arm" AND NOT CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
	include(CheckCSourceCompiles)
	check_c_source_compiles("#if !defined(__ARM_ARCH) || __ARM_ARCH < 7 || __ARM_ARCH_PROFILE == 'M'
#error not ARMv7-A or later
#endif
int main(void) { return 0; }" ARQ_3DO_THUMB2)
	# Thumb-2's smaller machine code improves i-cache locality and cuts the binary's size
	if(ARQ_3DO_THUMB2)
		add_compile_options(-mthumb)
		add_link_options(-mthumb)
	endif()
endif()

# Arqulators, from the arqulators submodule (git submodule update --init): the ARM60, disc images,
# libretro.h and the libretro core's options, and the app.
if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/arqulators/CMakeLists.txt)
	message(FATAL_ERROR "arq3DO builds with the arqulators submodule: git submodule update --init")
endif()
add_subdirectory(arqulators)

add_library(arq_3do STATIC src/tdo/tdo.c src/tdo/cpu.c src/tdo/clio.c src/tdo/madam.c src/tdo/cel.c src/tdo/dsp.c src/tdo/video.c src/tdo/drive.c src/tdo/roms.c src/tdo/cheats.c)
# The recompiler, where it has a backend, and the block interpreter
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
	target_sources(arq_3do PRIVATE src/tdo/jit.c src/tdo/a64/backend.c src/tdo/dsp-jit.c src/tdo/a64/dsp-backend.c)
	target_compile_definitions(arq_3do PUBLIC TDO_JIT TDO_DSP_JIT)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND NOT WIN32)
	target_sources(arq_3do PRIVATE src/tdo/jit.c src/tdo/x64/backend.c src/tdo/dsp-jit.c src/tdo/x64/dsp-backend.c)
	target_compile_definitions(arq_3do PUBLIC TDO_JIT TDO_DSP_JIT)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^arm" AND CMAKE_SIZEOF_VOID_P EQUAL 4 AND NOT WIN32)
	target_sources(arq_3do PRIVATE src/tdo/jit.c src/tdo/a32/backend.c src/tdo/dsp-jit.c src/tdo/a32/dsp-backend.c)
	target_compile_definitions(arq_3do PUBLIC TDO_JIT TDO_DSP_JIT)
elseif(NOT WIN32)
	target_sources(arq_3do PRIVATE src/tdo/jit.c src/tdo/dsp-jit.c)
	target_compile_definitions(arq_3do PUBLIC TDO_JIT TDO_DSP_JIT TDO_NO_NATIVE)
else()
	target_sources(arq_3do PRIVATE src/tdo/nojit.c)
endif()
if(NOT WIN32)
	target_sources(arq_3do PRIVATE src/tdo/ops/backend.c src/tdo/ops/dsp-backend.c)
	if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
		# Each operation keeps a jump of its own to the next, which the CPU's branch predictor tells apart
		set_source_files_properties(src/tdo/ops/backend.c src/tdo/ops/dsp-backend.c PROPERTIES COMPILE_OPTIONS "-fno-gcse;-fno-crossjumping")
	endif()
endif()
target_include_directories(arq_3do PUBLIC src)
target_link_libraries(arq_3do PUBLIC arqulators-emit arqulators-arm arqulators-disc arqulators-common ZLIB::ZLIB m)
target_compile_options(arq_3do PRIVATE -O3 -falign-functions=64)
include(CheckIPOSupported)
check_ipo_supported(RESULT ipo)
if(ipo)
	set_property(TARGET arq_3do PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()

# The headless runner
add_executable(tdorun tests/tdorun.c)
target_link_libraries(tdorun arq_3do ZLIB::ZLIB m)
add_executable(matrixtest tests/matrixtest.c)
target_link_libraries(matrixtest arq_3do)
# Random programs on the three ways of running the CPU and the DSP
add_executable(cputest tests/cputest.c)
target_link_libraries(cputest arq_3do ZLIB::ZLIB m)

# The libretro core, with Arqulators' libretro pieces (core options, files)
add_library(arq_3do_libretro SHARED libretro/libretro.c libretro/controls.c)
if(ANDROID)
	set_target_properties(arq_3do_libretro PROPERTIES OUTPUT_NAME arq_3do_libretro_android)
endif()
target_link_libraries(arq_3do_libretro arq_3do arqulators-libretro ZLIB::ZLIB m)
set_target_properties(arq_3do_libretro PROPERTIES PREFIX "")
if(APPLE)
	# Apple's linker has no version script; it exports by name and refuses undefined names by itself
	target_link_options(arq_3do_libretro PRIVATE -Wl,-exported_symbol,_retro_*)
else()
	target_link_options(arq_3do_libretro PRIVATE -Wl,--version-script=${ARQULATORS_LINK_SCRIPT} -Wl,--no-undefined)
endif()

# arq_3do, the standalone app: Arqulators' (arqulators/app) with the core linked in, named by app.cmake
option(ARQ_3DO_APP "Build arq_3do, the standalone SDL2 app" OFF)
if(ARQ_3DO_APP)
	arqulators_app(arq_3do-app DESCRIPTOR ${CMAKE_CURRENT_SOURCE_DIR}/app.cmake
		SOURCES libretro/libretro.c libretro/controls.c app/hooks.c arqulators/app/hooks/cdreader.c INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/libretro
		LIBS arq_3do arqulators-libretro)
endif()

# Drives the libretro core like a frontend and checks save states replay exactly
add_executable(coretest tests/coretest.c)
target_include_directories(coretest PRIVATE arqulators/libretro)
target_link_libraries(coretest ZLIB::ZLIB dl)
