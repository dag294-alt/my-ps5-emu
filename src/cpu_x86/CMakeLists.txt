add_library(ps5_cpu_x86 STATIC
  src/x86_interpreter.cpp
  src/rosetta_executor.cpp
)

target_include_directories(ps5_cpu_x86
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(ps5_cpu_x86
  PUBLIC
    ps5_loader
    ps5_hle_os
  PRIVATE
    ps5_strict_options
)

if(PS5_ENABLE_BBCPU)
  target_compile_definitions(ps5_cpu_x86 PUBLIC PS5_ENABLE_BBCPU=1)
  target_link_libraries(ps5_cpu_x86 PRIVATE bbcpu)
else()
  target_compile_definitions(ps5_cpu_x86 PUBLIC PS5_ENABLE_BBCPU=0)
endif()
