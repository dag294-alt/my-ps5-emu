#pragma once

#include <cstdint>
#include <cstdio>

namespace ps5::hle_os {

// Returns a pointer to the persistent PS5 libSceAgc RegisterDefaults structure
// (Compact layout for *2 variants, KeyBankPairs layout for legacy sceAgcGetRegisterDefaults).
[[nodiscard]] void* get_agc_register_defaults(std::uint32_t version, bool internal,
                                              bool compact_types) noexcept;

// Resolves relative offsets in an AGC Shader header, patches program-address SH
// registers for `code_ptr`, and writes the resulting Shader* to `*dst_ptr`.
[[nodiscard]] std::int64_t agc_create_shader(std::uint64_t dst_ptr, std::uint64_t header_ptr,
                                             std::uint64_t code_ptr) noexcept;

// iter25 (grokie): Wolverine fuses GS/HS front+back shader halves at draw setup. Our trace stubs
// returned 0 without writing, so the game used an uninitialized stack Shader and memcpy'd 16 SH
// registers from the garbage pointer 0x10000001b (guest SIGSEGV on the Render Thread ~190-250 s).
// get_fused_shader_size writes {u64 size, u64 align}; fuse_shader_halves writes a Shader copied
// from `back` whose SH register list lives in `scratch` with the front half's program address and
// merged RSRC1/RSRC2. Returns 0x8A6C0008 (invalid halves) for a mismatched pair.
[[nodiscard]] std::int64_t agc_get_fused_shader_size(std::uint64_t dst_ptr, std::uint64_t front_ptr,
                                                     std::uint64_t back_ptr) noexcept;
[[nodiscard]] std::int64_t agc_fuse_shader_halves(std::uint64_t out_ptr, std::uint64_t front_ptr,
                                                  std::uint64_t back_ptr, std::uint64_t scratch_ptr) noexcept;

// Populates GFX10 SPI_PS_INPUT_CNTL_0..31 (CX 0x191..0x1B0) by matching PS input semantics
// against GS/VS output semantics. When fill_tail is true (Create*), slots beyond
// ps->num_input_semantics are initialized to identity {0x191 + i, i}.
[[nodiscard]] std::int64_t agc_create_interpolant_mapping(std::uint64_t regs_ptr,
                                                          std::uint64_t gs_ptr,
                                                          std::uint64_t ps_ptr,
                                                          bool split_f16_hi,
                                                          bool fill_tail) noexcept;

// Populates CX (VGT_SHADER_STAGES_EN, VGT_GS_OUT_PRIM_TYPE) and UC (GE_CNTL, GE_USER_VGPR_EN,
// VGT_PRIMITIVE_TYPE) register pairs from HS/GS shader special registers and primitive type.
[[nodiscard]] std::int64_t agc_create_prim_state(std::uint64_t cx_regs_ptr,
                                                 std::uint64_t uc_regs_ptr,
                                                 std::uint64_t hs_ptr,
                                                 std::uint64_t gs_ptr,
                                                 std::uint32_t prim_type) noexcept;
[[nodiscard]] std::int64_t agc_update_prim_state(std::uint64_t cx_regs_ptr,
                                                 std::uint64_t uc_regs_ptr,
                                                 std::uint32_t prim_type) noexcept;

// AGC command-buffer & packet helpers operating directly on guest CommandBuffer memory.
[[nodiscard]] std::int64_t agc_get_data_packet_payload_address(std::uint64_t out_addr_ptr,
                                                               std::uint64_t cmd_ptr,
                                                               std::int32_t type) noexcept;
[[nodiscard]] std::uint64_t agc_cb_alloc_nop(std::uint64_t cb_ptr,
                                             std::uint32_t dword_count) noexcept;
[[nodiscard]] std::uint64_t agc_cb_set_register_range_direct(std::uint64_t cb_ptr,
                                                             std::uint32_t opcode,
                                                             std::uint32_t offset,
                                                             std::uint64_t values_ptr,
                                                             std::uint32_t num_values) noexcept;
[[nodiscard]] std::uint64_t agc_cb_set_indirect_registers(std::uint64_t cb_ptr,
                                                          std::uint32_t opcode,
                                                          std::uint64_t regs_ptr,
                                                          std::uint32_t num_regs) noexcept;
[[nodiscard]] std::int64_t agc_patch_indirect_registers_addr(std::uint64_t cmd_ptr,
                                                               std::uint64_t regs_ptr) noexcept;
[[nodiscard]] std::int64_t agc_patch_indirect_registers_count(std::uint64_t cmd_ptr,
                                                                std::uint32_t num_regs,
                                                                bool accumulate) noexcept;
[[nodiscard]] std::uint64_t agc_cb_dispatch(std::uint64_t cb_ptr, std::uint32_t gx,
                                            std::uint32_t gy, std::uint32_t gz,
                                            std::uint32_t modifier) noexcept;
[[nodiscard]] std::uint64_t agc_cb_release_mem(std::uint64_t cb_ptr, std::uint8_t action,
                                               std::uint16_t gcr_control, std::uint8_t dst,
                                               std::uint8_t cache_policy, std::uint64_t address,
                                               std::uint8_t data_select,
                                               std::uint64_t data) noexcept;
[[nodiscard]] std::uint64_t agc_dcb_write_data(std::uint64_t cb_ptr, std::uint8_t dst,
                                               std::uint8_t cache_policy, std::uint64_t address,
                                               std::uint64_t data_ptr, std::uint32_t num_dwords,
                                               std::uint8_t increment,
                                               std::uint8_t write_confirm) noexcept;
[[nodiscard]] std::uint64_t agc_acb_write_data(std::uint64_t cb_ptr, std::uint8_t dst,
                                               std::uint8_t cache_policy, std::uint64_t address,
                                               std::uint64_t data_ptr, std::uint32_t num_dwords,
                                               std::uint8_t increment,
                                               std::uint8_t write_confirm) noexcept;
[[nodiscard]] std::uint64_t agc_dcb_event_write(std::uint64_t cb_ptr, std::uint8_t event_type,
                                                std::uint64_t address) noexcept;
[[nodiscard]] std::uint64_t agc_acb_event_write(std::uint64_t cb_ptr, std::uint8_t event_type,
                                                std::uint64_t address) noexcept;
[[nodiscard]] std::int64_t agc_queue_eop_patch_address(std::uint64_t cmd_ptr,
                                                       std::uint64_t address) noexcept;
[[nodiscard]] std::int64_t agc_write_data_patch_address(std::uint64_t cmd_ptr,
                                                        std::uint64_t address) noexcept;
[[nodiscard]] std::uint64_t agc_cb_wait_reg_mem(std::uint64_t cb_ptr, bool compute,
                                                std::uint8_t size, std::uint8_t compare_fn,
                                                std::uint8_t operation, std::uint8_t cache_policy,
                                                std::uint64_t address, std::uint64_t reference,
                                                std::uint64_t mask,
                                                std::uint32_t poll_cycles) noexcept;
[[nodiscard]] std::int64_t agc_wait_reg_mem_patch_address(std::uint64_t cmd_ptr,
                                                          std::uint64_t address) noexcept;
[[nodiscard]] std::uint64_t agc_cb_dma_data(std::uint64_t cb_ptr, bool compute,
                                            std::uint8_t dst, std::uint8_t dst_cache_policy,
                                            std::uint64_t dst_address, std::uint8_t src,
                                            std::uint8_t src_cache_policy,
                                            std::uint64_t src_address, std::uint32_t num_bytes,
                                            std::uint8_t wait_for_previous,
                                            std::uint8_t write_confirm) noexcept;
[[nodiscard]] std::uint64_t agc_cb_set_sh_registers_direct(std::uint64_t cb_ptr,
                                                           std::uint64_t regs_ptr,
                                                           std::uint32_t num_regs) noexcept;
[[nodiscard]] std::uint64_t agc_dcb_draw_index_auto(std::uint64_t cb_ptr,
                                                    std::uint32_t index_count,
                                                    std::uint64_t modifier) noexcept;
[[nodiscard]] std::uint64_t agc_dcb_draw_index(std::uint64_t cb_ptr,
                                               std::uint32_t index_count,
                                               std::uint64_t index_addr,
                                               std::uint64_t modifier) noexcept;
[[nodiscard]] std::uint64_t agc_dcb_draw_index_offset(std::uint64_t cb_ptr,
                                                      std::uint32_t index_offset,
                                                      std::uint32_t index_count,
                                                      std::uint64_t modifier) noexcept;
[[nodiscard]] std::uint64_t agc_dcb_set_index_buffer(std::uint64_t cb_ptr,
                                                     std::uint64_t index_addr) noexcept;
[[nodiscard]] std::uint64_t agc_dcb_set_index_count(std::uint64_t cb_ptr,
                                                    std::uint32_t index_count) noexcept;
[[nodiscard]] std::uint64_t agc_dcb_set_index_size(std::uint64_t cb_ptr,
                                                   std::uint8_t index_size,
                                                   std::uint8_t cache_policy) noexcept;
[[nodiscard]] std::uint64_t agc_dcb_set_base_indirect_args(std::uint64_t cb_ptr,
                                                           std::uint32_t shader_type,
                                                           std::uint64_t indirect_base_addr) noexcept;
[[nodiscard]] std::uint64_t agc_dcb_draw_indirect(std::uint64_t cb_ptr,
                                                  std::uint32_t data_offset_bytes,
                                                  std::uint64_t modifier) noexcept;
[[nodiscard]] std::uint64_t agc_dcb_draw_index_indirect(std::uint64_t cb_ptr,
                                                        std::uint32_t data_offset_bytes,
                                                        std::uint64_t modifier) noexcept;
[[nodiscard]] std::uint64_t agc_dcb_draw_indirect_multi(std::uint64_t cb_ptr,
                                                        std::uint32_t data_offset_bytes,
                                                        std::uint32_t count_indirect,
                                                        std::uint32_t max_count_or_count,
                                                        std::uint64_t count_addr,
                                                        std::uint32_t stride_bytes,
                                                        std::uint64_t modifier) noexcept;
[[nodiscard]] std::uint64_t agc_dcb_draw_index_indirect_multi(std::uint64_t cb_ptr,
                                                              std::uint32_t data_offset_bytes,
                                                              std::uint32_t count_indirect,
                                                              std::uint32_t max_count_or_count,
                                                              std::uint64_t count_addr,
                                                              std::uint32_t stride_bytes,
                                                              std::uint64_t modifier) noexcept;
[[nodiscard]] std::uint64_t agc_dcb_set_num_instances(std::uint64_t cb_ptr,
                                                      std::uint32_t num_instances) noexcept;
// iter15: ACB dispatch-indirect with an absolute args pointer -> 4-dword DISPATCH_INDIRECT
// {lo, hi, flags}; pm4_parser reads it without the SET_BASE base.
[[nodiscard]] std::uint64_t agc_acb_dispatch_indirect_ptr(std::uint64_t cb_ptr,
                                                            std::uint64_t args_ptr,
                                                            std::uint32_t flags) noexcept;
[[nodiscard]] std::uint64_t agc_dcb_dispatch_indirect(std::uint64_t cb_ptr,
                                                        std::uint32_t data_offset_bytes,
                                                        std::uint32_t flags) noexcept;
[[nodiscard]] std::uint64_t agc_dcb_set_flip(std::uint64_t cb_ptr,
                                             std::uint32_t video_out_handle,
                                             std::int32_t display_buffer_index,
                                             std::uint32_t flip_mode,
                                             std::int64_t flip_arg) noexcept;
[[nodiscard]] std::uint64_t agc_dcb_wait_until_safe_for_rendering(
    std::uint64_t cb_ptr,
    std::uint32_t video_out_handle,
    std::uint32_t display_buffer_index) noexcept;

struct AgcPm4SubmitSummary {
  std::uint32_t draws = 0U;
  std::uint32_t dispatches = 0U;
  std::uint32_t releases = 0U;
  bool has_flip = false;
  std::int32_t flip_handle = 0;
  std::uint32_t flip_buffer_index = 0U;
  std::int64_t flip_arg = 0;
};

// Executes side-effect packets (RELEASE_MEM / WRITE_DATA) and extracts draw/flip summary.
// When defer_labels is true, RELEASE_MEM / memory WRITE_DATA / EVENT_WRITE_EOP are counted
// in out_summary->releases but not written on the CPU (executed on GPU completion instead).
void agc_execute_pm4_dcb(std::uint64_t dcb_addr, std::uint32_t dwords,
                         AgcPm4SubmitSummary* out_summary = nullptr,
                         bool defer_labels = false) noexcept;

// Optional host-to-guest callback bridge for AGC command buffer overflow callbacks on non-x86_64 hosts.
using AgcCbCallbackHook = bool (*)(void* user_data,
                                   std::uint64_t callback_fn,
                                   std::uint64_t cb_ptr,
                                   std::uint32_t needed_dwords,
                                   std::uint64_t cb_user_data) noexcept;
void set_agc_cb_callback_hook(AgcCbCallbackHook hook, void* user_data) noexcept;

// grokie iter13: PS5_TRACE_LATE=<flip> diagnostics. Once armed (after that flip), every
// RELEASE_MEM / WRITE_DATA / EVENT_WRITE_EOP / EVENT_WRITE(ts) / WAIT_REG_MEM packet executed by
// agc_execute_pm4_dcb plus submit/flip events are recorded in a bounded ring that is dumped at
// timed stop. Inert unless armed.
void agc_trace_late_arm() noexcept;
[[nodiscard]] bool agc_trace_late_armed() noexcept;
// op: 0x1000 flip ok, 0x1001 flip rejected, 0x1002 submit (kind in extra).
void agc_trace_late_note(std::uint32_t op, std::uint64_t a, std::uint64_t b, std::uint64_t c,
                         std::uint32_t extra) noexcept;
void agc_trace_late_dump(std::FILE* out) noexcept;

}  // namespace ps5::hle_os
