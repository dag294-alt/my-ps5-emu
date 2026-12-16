add_executable(test_metal_compute
  test_metal_compute.cpp
)
target_link_libraries(test_metal_compute
  PRIVATE
    ps5_strict_options
    ps5_gpu_metal
)
add_test(NAME metal_compute_sanity COMMAND test_metal_compute)

add_executable(test_writeback_bound
  test_writeback_bound.cpp
)
target_include_directories(test_writeback_bound PRIVATE
  ${PROJECT_SOURCE_DIR}/src/gpu_metal/src
)
target_link_libraries(test_writeback_bound PRIVATE ps5_strict_options)
add_test(NAME writeback_bound_sanity COMMAND test_writeback_bound)

add_executable(test_elf64_loader
  test_elf64_loader.cpp
)
target_link_libraries(test_elf64_loader
  PRIVATE
    ps5_strict_options
    ps5_loader
)
add_test(NAME elf64_loader_sanity COMMAND test_elf64_loader)

add_executable(test_hle_os
  test_hle_os.cpp
)
target_link_libraries(test_hle_os
  PRIVATE
    ps5_strict_options
    ps5_hle_os
)
add_test(NAME hle_os_dispatch_sanity COMMAND test_hle_os)

add_executable(test_shader_rdna2
  test_shader_rdna2.cpp
)
target_link_libraries(test_shader_rdna2
  PRIVATE
    ps5_strict_options
    ps5_shader_rdna2
    ps5_gpu_metal
)
add_test(NAME shader_rdna2_msl_sanity COMMAND test_shader_rdna2)

add_executable(test_pm4_metal_render
  test_pm4_metal_render.cpp
)
target_link_libraries(test_pm4_metal_render
  PRIVATE
    ps5_strict_options
    ps5_gpu_metal
    ps5_shader_rdna2
)
add_test(NAME pm4_metal_render_sanity COMMAND test_pm4_metal_render)

add_executable(test_cpu_x86_guest
  test_cpu_x86_guest.cpp
)
target_link_libraries(test_cpu_x86_guest
  PRIVATE
    ps5_strict_options
    ps5_cpu_x86
    ps5_gpu_metal
    ps5_shader_rdna2
)
add_test(NAME cpu_x86_guest_e2e_sanity COMMAND test_cpu_x86_guest)

if(PS5_ENABLE_BBCPU)
  add_executable(test_bbcpu_executor test_bbcpu_executor.cpp)
  target_link_libraries(test_bbcpu_executor PRIVATE ps5_strict_options ps5_cpu_x86)
  add_test(NAME bbcpu_executor_sanity COMMAND test_bbcpu_executor)
  add_test(NAME bbcpu_interpreter_sanity COMMAND test_bbcpu_executor)
  set_tests_properties(bbcpu_interpreter_sanity PROPERTIES ENVIRONMENT "BB_JIT=0")
endif()

add_executable(test_audioout2_queue test_audioout2_queue.cpp)
target_link_libraries(test_audioout2_queue PRIVATE ps5_strict_options ps5_hle_os)
add_test(NAME audioout2_queue_sanity COMMAND test_audioout2_queue)

add_executable(test_audioout2_hle test_audioout2_hle.cpp)
target_link_libraries(test_audioout2_hle PRIVATE ps5_strict_options ps5_hle_os)
add_test(NAME audioout2_hle_sanity COMMAND test_audioout2_hle)

# Round 267/270 standalone diagnostic (intentionally NOT added to CTest install gate).
add_executable(test_binary_archive_reserialize test_binary_archive_reserialize.cpp)
target_link_libraries(test_binary_archive_reserialize
  PRIVATE
    ps5_strict_options
    ps5_gpu_metal
)
