add_executable(my_ps5_emu
  src/main.mm
  src/bundled_game.mm
)

target_link_libraries(my_ps5_emu
  PRIVATE
    ps5_strict_options
    ps5_gpu_metal
    ps5_cpu_x86
    ps5_shader_rdna2
    "-framework Cocoa"
    "-framework QuartzCore"
    "-framework Metal"
    "-framework Foundation"
)

target_sources(my_ps5_emu PRIVATE ${CMAKE_SOURCE_DIR}/src/audio/mac_audio_test_hook.cpp)
target_include_directories(my_ps5_emu PRIVATE ${CMAKE_SOURCE_DIR}/src/audio)
target_link_libraries(my_ps5_emu PRIVATE "-framework AudioToolbox" "-framework CoreAudio")
