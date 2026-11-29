cmake_minimum_required(VERSION 3.20)
project(osv2pano VERSION 0.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

option(OSV2PANO_CUDA "Build the CUDA backend (auto-detected)" ON)
option(OSV2PANO_METAL "Build the Metal backend (macOS only)" ON)
option(OSV2PANO_TESTS "Build unit tests" ON)

# ------------------------------------------------------------------ FFmpeg
# pkg-config on Linux / macOS; on Windows set FFMPEG_ROOT to an FFmpeg "shared" build
# (with include/ and lib/), e.g. -DFFMPEG_ROOT=C:/ffmpeg
set(FFMPEG_LIBS avformat avcodec avutil swscale)
find_package(PkgConfig QUIET)
if(PKG_CONFIG_FOUND AND NOT FFMPEG_ROOT)
  pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswscale)
  add_library(ffmpeg INTERFACE)
  target_link_libraries(ffmpeg INTERFACE PkgConfig::FFMPEG)
else()
  find_path(FFMPEG_INCLUDE_DIR libavcodec/avcodec.h HINTS ${FFMPEG_ROOT} PATH_SUFFIXES include REQUIRED)
  add_library(ffmpeg INTERFACE)
  target_include_directories(ffmpeg INTERFACE ${FFMPEG_INCLUDE_DIR})
  foreach(lib ${FFMPEG_LIBS})
    find_library(FFMPEG_${lib}_LIBRARY ${lib} HINTS ${FFMPEG_ROOT} PATH_SUFFIXES lib REQUIRED)
    target_link_libraries(ffmpeg INTERFACE ${FFMPEG_${lib}_LIBRARY})
  endforeach()
endif()

# ------------------------------------------------------------------ core library
# src/core     geometry, lens model, metadata, seam (no FFmpeg, no GPU)
# src/compute  CPU / CUDA / Metal backends running core/kernel_common.h
# src/media    FFmpeg: reading .OSV, hardware codecs, decode -> stitch -> encode pipeline
# src/cli      the osv2pano command
add_library(osv2pano_core STATIC
  src/core/meta.cpp
  src/core/attitude.cpp
  src/core/stitcher.cpp
  src/compute/backend.cpp
  src/compute/cpu_backend.cpp
  src/media/osv_file.cpp
  src/media/hwaccel.cpp
  src/media/decoder.cpp
  src/media/audio_copy.cpp
  src/media/jpeg.cpp
  src/media/pipeline.cpp
  src/media/spherical.cpp
)
target_include_directories(osv2pano_core PUBLIC src ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_link_libraries(osv2pano_core PUBLIC ffmpeg)
find_package(Threads REQUIRED)
target_link_libraries(osv2pano_core PUBLIC Threads::Threads)
target_compile_definitions(osv2pano_core PUBLIC OSV2PANO_VERSION="${PROJECT_VERSION}")
if(MSVC)
  target_compile_options(osv2pano_core PRIVATE /W3 /utf-8)
  target_compile_definitions(osv2pano_core PUBLIC _USE_MATH_DEFINES NOMINMAX)
else()
  target_compile_options(osv2pano_core PRIVATE -Wall -Wextra -Wno-unused-parameter)
endif()

# ------------------------------------------------------------------ CUDA
set(OSV2PANO_HAVE_CUDA OFF)
if(OSV2PANO_CUDA AND NOT APPLE)
  include(CheckLanguage)
  check_language(CUDA)
  if(CMAKE_CUDA_COMPILER)
    if(NOT DEFINED CMAKE_CUDA_ARCHITECTURES)
      # Turing .. Ada as native code, plus PTX that the driver JIT-compiles for newer GPUs
      set(CMAKE_CUDA_ARCHITECTURES 75-real 86-real 89-real 90)
      if(CMAKE_CUDA_COMPILER_VERSION VERSION_GREATER_EQUAL 12.8)
        list(APPEND CMAKE_CUDA_ARCHITECTURES 120-real)
      endif()
    endif()
    enable_language(CUDA)
    find_package(CUDAToolkit REQUIRED)
    target_sources(osv2pano_core PRIVATE src/compute/cuda_backend.cu)
    set_target_properties(osv2pano_core PROPERTIES CUDA_ARCHITECTURES "${CMAKE_CUDA_ARCHITECTURES}")
    target_compile_definitions(osv2pano_core PUBLIC OSV2PANO_WITH_CUDA)
    target_link_libraries(osv2pano_core PUBLIC CUDA::cudart_static)
    set(OSV2PANO_HAVE_CUDA ON)
  endif()
endif()

# ------------------------------------------------------------------ Metal
set(OSV2PANO_HAVE_METAL OFF)
if(OSV2PANO_METAL AND APPLE)
  enable_language(OBJCXX)
  # embed kernel_common.h so the Metal kernels are compiled at runtime from the same source
  file(READ ${CMAKE_CURRENT_SOURCE_DIR}/src/core/kernel_common.h KERNEL_COMMON)
  file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/generated/metal_kernel_source.inc
       "static const char* kKernelCommonSource = R\"OSVSRC(${KERNEL_COMMON})OSVSRC\";\n")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS src/core/kernel_common.h)
  target_sources(osv2pano_core PRIVATE src/compute/metal_backend.mm)
  set_source_files_properties(src/compute/metal_backend.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
  target_compile_definitions(osv2pano_core PUBLIC OSV2PANO_WITH_METAL)
  target_link_libraries(osv2pano_core PUBLIC "-framework Metal" "-framework Foundation")
  set(OSV2PANO_HAVE_METAL ON)
endif()

message(STATUS "osv2pano backends: cpu  cuda=${OSV2PANO_HAVE_CUDA}  metal=${OSV2PANO_HAVE_METAL}")

# ------------------------------------------------------------------ executable
add_executable(osv2pano src/cli/main.cpp src/cli/options.cpp)
target_link_libraries(osv2pano PRIVATE osv2pano_core)
if(WIN32)
  target_link_libraries(osv2pano PRIVATE shell32)
endif()
install(TARGETS osv2pano RUNTIME DESTINATION bin)

# ------------------------------------------------------------------ tests
if(OSV2PANO_TESTS)
  enable_testing()
  add_executable(osv2pano_tests
    tests/test_main.cpp
    tests/test_metadata.cpp
    tests/test_geometry.cpp
    tests/test_stitch.cpp
    tests/test_spherical.cpp
  )
  target_link_libraries(osv2pano_tests PRIVATE osv2pano_core)
  add_test(NAME unit COMMAND osv2pano_tests WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endif()
