# bbcpu is GPL-2.0-or-later. See LICENSE and UPSTREAM.md.
include(FetchContent)
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
set(ZYDIS_BUILD_TOOLS OFF)
set(ZYDIS_BUILD_EXAMPLES OFF)
set(ZYDIS_BUILD_DOXYGEN OFF)
set(ZYDIS_BUILD_TESTS OFF)
set(ZYDIS_BUILD_SHARED_LIB OFF)
FetchContent_Declare(zydis
  GIT_REPOSITORY https://github.com/zyantific/zydis.git
  GIT_TAG a2278f1d254e492f6a6b39f6cb5d1f5d515659dc
  GIT_SUBMODULES dependencies/zycore
)
FetchContent_MakeAvailable(zydis)

add_library(bbcpu STATIC
  ps5_host.c
  src/cpu/cpu.c
  src/cpu/decode.c
  src/cpu/hostcall.S
  src/cpu/interp.c
  src/cpu/interp_vec.c
  src/cpu/interp_x87.c
  src/cpu/jit_arm64.c
  src/cpu/native.c
  src/cpu/recomp.c
  src/cpu/record.c
)
target_include_directories(bbcpu PUBLIC src)
target_compile_features(bbcpu PRIVATE c_std_11)
target_link_libraries(bbcpu PRIVATE Zydis)
