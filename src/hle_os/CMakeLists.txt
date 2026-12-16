add_library(ps5_hle_os STATIC
  src/agc_register_defaults.cpp
  src/hle_stubs.cpp
  src/audioout2_hle.cpp
  src/audioout2_queue.cpp
  src/app_files.cpp
  src/guest_vm.cpp
  ${CMAKE_SOURCE_DIR}/src/audio/mac_audio_out.cpp
  ${CMAKE_SOURCE_DIR}/src/audio/audioout2_mac_bridge.cpp
)

target_include_directories(ps5_hle_os
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE
    ${CMAKE_SOURCE_DIR}/src/audio
)

target_link_libraries(ps5_hle_os
  PRIVATE
    ps5_strict_options
    "-framework AudioToolbox"
    "-framework CoreAudio"
)
