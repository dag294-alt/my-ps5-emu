cmake_minimum_required(VERSION 3.25)

project(my_ps5_emu
  VERSION 0.1.0
  LANGUAGES CXX OBJCXX
)

if(NOT APPLE)
  message(FATAL_ERROR "my-ps5-emu targets macOS Apple Silicon (Metal) exclusively.")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_OBJCXX_STANDARD 23)
set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_EXTENSIONS OFF)

include(CTest)

option(PS5_ENABLE_BBCPU "Build the experimental ARM64 bbcpu backend" OFF)
if(PS5_ENABLE_BBCPU)
  if(NOT CMAKE_OSX_ARCHITECTURES STREQUAL "arm64")
    message(FATAL_ERROR "PS5_ENABLE_BBCPU requires an arm64-only macOS build.")
  endif()
  enable_language(C)
  enable_language(ASM)
  add_subdirectory(third_party/bbcpu)
endif()

add_library(ps5_strict_options INTERFACE)
target_compile_options(ps5_strict_options INTERFACE
  -Wall
  -Wextra
  -Wpedantic
  $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
  $<$<COMPILE_LANGUAGE:OBJCXX>:-fno-exceptions>
  $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>
)

add_subdirectory(src/loader)
add_subdirectory(src/hle_os)
add_subdirectory(src/cpu_x86)
add_subdirectory(src/gpu_metal)
add_subdirectory(src/shader_rdna2)
add_subdirectory(src/app)

if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
