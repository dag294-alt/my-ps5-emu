add_library(ps5_shader_rdna2 STATIC
  src/rdna2_compiler.cpp
)

target_include_directories(ps5_shader_rdna2
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(ps5_shader_rdna2
  PRIVATE
    ps5_strict_options
)
