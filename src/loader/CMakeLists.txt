add_library(ps5_loader STATIC
  src/elf64_parser.cpp
)

target_include_directories(ps5_loader
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(ps5_loader
  PRIVATE
    ps5_strict_options
)
