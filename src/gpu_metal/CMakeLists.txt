add_library(ps5_gpu_metal STATIC
  src/pm4_parser.cpp
  src/metal_backend.mm
)

target_include_directories(ps5_gpu_metal
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(ps5_gpu_metal
  PRIVATE
    ps5_strict_options
    ps5_shader_rdna2
    "-framework Metal"
    "-framework QuartzCore"
    "-framework CoreGraphics"
    "-framework Foundation"
)
