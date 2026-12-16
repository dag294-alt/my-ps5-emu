#pragma once

#include "ps5/hle_os/app_files.hpp"
#include "ps5/hle_os/audioout2_hle.hpp"
#include "ps5/hle_os/guest_vm.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ps5::hle_os {

using OrbisResult = std::int32_t;

inline constexpr OrbisResult kOrbisOk = 0;
inline constexpr OrbisResult kOrbisErrNotInitialized = -1;
inline constexpr OrbisResult kOrbisErrInvalidArg = -2;
inline constexpr OrbisResult kOrbisErrOutOfMemory = -3;
inline constexpr OrbisResult kSceKernelErrorEinval = static_cast<OrbisResult>(0x80020016U);

enum class HleError : std::uint8_t {
  NotInitialized,
  InvalidArgument,
  OutOfMemory,
  UnknownNid,
  UnsupportedCall,
};

struct DirectMemoryRegion {
  std::uint64_t phys_addr = 0;
  std::uint64_t size = 0;
};

struct PadState {
  std::uint32_t buttons = 0;
  std::uint8_t left_stick_x = 128;
  std::uint8_t left_stick_y = 128;
  std::uint8_t right_stick_x = 128;
  std::uint8_t right_stick_y = 128;
};

class LibKernelStub {
 public:
  [[nodiscard]] OrbisResult get_sdk_version(std::uint32_t& out_version) const noexcept;
  [[nodiscard]] OrbisResult usleep(std::uint32_t microseconds) const noexcept;
  [[nodiscard]] std::expected<DirectMemoryRegion, HleError>
  allocate_direct_memory(std::uint64_t size, std::uint64_t alignment,
                         std::uint64_t search_begin = 0,
                         std::uint64_t search_end = UINT64_MAX) noexcept;
  [[nodiscard]] const DirectMemoryRegion* allocation_at(std::uint64_t offset) const noexcept;
  // iter25: return an allocation's bytes to the 16 GiB budget (AMM unmap). Physical offsets are
  // never reused (bump allocator), so stale offsets cannot alias new allocations.
  void release_direct_memory(std::uint64_t phys_addr) noexcept;
  [[nodiscard]] std::uint64_t get_process_time_us() const noexcept;

 private:
  std::vector<DirectMemoryRegion> allocations_;
  std::uint64_t next_phys_addr_ = 0x10000000ULL;
  std::uint64_t total_allocated_bytes_ = 0;
};

struct VideoOutBufferSlot {
  std::uint64_t addr = 0ULL;
  std::uint64_t metadata_addr = 0ULL;
  std::uint32_t width = 0U;
  std::uint32_t height = 0U;
  std::uint32_t pitch_in_pixel = 0U;
  std::uint32_t tiling_mode = 0U;
  std::uint64_t pixel_format = 0ULL;
  std::uint32_t set_index = 0U;
  bool registered = false;
};

class VideoOutStub {
 public:
  [[nodiscard]] std::expected<std::int32_t, HleError> open() noexcept;
  [[nodiscard]] OrbisResult register_buffers(std::int32_t handle,
                                             std::uint32_t buffer_count,
                                             std::uint32_t width,
                                             std::uint32_t height) noexcept;
  [[nodiscard]] OrbisResult register_buffers2(std::int32_t handle, std::uint32_t set,
                                              std::uint32_t first, std::uint32_t count,
                                              std::uint32_t width, std::uint32_t height) noexcept;
  void set_buffer_slot(std::uint32_t index, const VideoOutBufferSlot& slot) noexcept {
    if (index < buffer_slots_.size()) {
      buffer_slots_[index] = slot;
    }
  }
  [[nodiscard]] VideoOutBufferSlot buffer_slot(std::uint32_t index) const noexcept {
    return index < buffer_slots_.size() ? buffer_slots_[index] : VideoOutBufferSlot{};
  }
  [[nodiscard]] bool valid_handle(std::uint64_t handle) const noexcept { return opened_ && handle == 1; }
  [[nodiscard]] OrbisResult submit_flip(std::int32_t handle, std::uint32_t buffer_index) noexcept;

  [[nodiscard]] std::uint64_t flip_count() const noexcept { return flip_count_; }
  [[nodiscard]] std::uint32_t active_buffer_index() const noexcept { return active_buffer_index_; }
  [[nodiscard]] std::uint32_t width() const noexcept { return width_; }
  [[nodiscard]] std::uint32_t height() const noexcept { return height_; }

 private:
  bool opened_ = false;
  std::uint32_t buffer_count_ = 2;
  std::array<std::uint32_t, 4> buffer_sets_{};
  std::array<VideoOutBufferSlot, 16> buffer_slots_{};
  std::uint32_t width_ = 1280;
  std::uint32_t height_ = 720;
  std::uint32_t active_buffer_index_ = 0;
  std::uint64_t flip_count_ = 0;
};

class PadStub {
 public:
  [[nodiscard]] OrbisResult init() noexcept;
  [[nodiscard]] std::expected<std::int32_t, HleError> open(std::int32_t user_id) noexcept;
  void set_synthetic_buttons(std::uint32_t buttons) noexcept;
  [[nodiscard]] std::expected<PadState, HleError> read_state(std::int32_t handle) const noexcept;

 private:
  bool initialized_ = false;
  bool opened_ = false;
  PadState current_state_{};
};

class AudioOutStub {
 public:
  [[nodiscard]] OrbisResult init() noexcept;
  [[nodiscard]] std::expected<std::int32_t, HleError> open() noexcept;
  [[nodiscard]] OrbisResult output(std::int32_t handle, std::uint32_t sample_count) noexcept;
  [[nodiscard]] std::uint64_t total_samples() const noexcept { return total_samples_; }

 private:
  bool initialized_ = false;
  bool opened_ = false;
  std::uint64_t total_samples_ = 0;
};

class SysmoduleStub {
 public:
  [[nodiscard]] OrbisResult load_module(std::uint16_t module_id) noexcept;
  [[nodiscard]] bool is_loaded(std::uint16_t module_id) const noexcept;

 private:
  std::vector<std::uint16_t> loaded_modules_;
};

class AgcStub {
 public:
  [[nodiscard]] OrbisResult initialize() noexcept;
  [[nodiscard]] OrbisResult submit_dcb(std::uint64_t dcb_addr, std::uint32_t size_bytes) noexcept;
  [[nodiscard]] std::uint64_t dcb_submissions() const noexcept { return dcb_submissions_; }

 private:
  bool initialized_ = false;
  std::uint64_t dcb_submissions_ = 0;
};

enum class HleStubId : std::uint16_t {
  KernelGetSdkVersion,
  KernelUsleep,
  KernelReturnOk,
  KernelGetProcessTime,
  KernelGetProcessTimeCounter,
  KernelGetProcessTimeCounterFrequency,
  KernelReadTsc,
  KernelGetTscFrequency,
  KernelGetPageSize,
  KernelAllocateDirectMemory,
  KernelPthreadMutexattrInit,
  KernelPthreadMutexattrSetprotocol,
  KernelPthreadMutexattrSettype,
  KernelPthreadMutexattrDestroy,
  KernelPthreadMutexInit,
  KernelPthreadMutexDestroy,
  KernelPthreadMutexLock,
  KernelPthreadMutexTrylock,
  KernelPthreadMutexUnlock,
  KernelPthreadCondInit,
  KernelPthreadCondWait,
  KernelPthreadCondTimedwait,
  PosixCondTimedwait,
  KernelPthreadCondSignal,
  KernelPthreadCondBroadcast,
  KernelPthreadCondDestroy,
  KernelPthreadRwlockInit,
  KernelPthreadRwlockRdlock,
  KernelPthreadRwlockWrlock,
  KernelPthreadRwlockUnlock,
  KernelPthreadRwlockDestroy,
  KernelPthreadKeyCreate,
  KernelPthreadSetspecific,
  KernelPthreadGetspecific,
  KernelPthreadGetthreadid,
  KernelUmtxOp,
  KernelPthreadAttrGetaffinity,
  KernelPthreadOnce,
  KernelGetProcParam,
  KernelPthreadSelf,
  KernelPthreadCreate,
  KernelPthreadExit,
  KernelTlsGetAddr,
  KernelCreateSema,
  KernelSignalSema,
  KernelPollSema,
  KernelWaitSema,
  KernelDeleteSema,
  KernelCreateEventFlag,
  KernelWaitEventFlag,
  KernelPollEventFlag,
  KernelSetEventFlag,
  KernelClearEventFlag,
  KernelDeleteEventFlag,
  KernelAvailableFlexibleMemorySize,
  KernelAvailableDirectMemorySize,
  KernelErrnoPtr,
  KernelDebugRaiseException,
  KernelGetDirectMemorySize,
  KernelMapFlexibleMemory,
  KernelReserveVirtualRange,
  KernelMapDirectMemory,
  KernelBatchMap,
  KernelQueryMemoryProtection,
  KernelVirtualQuery,
  LibcHeapGetTraceInfo,
  KernelSystemParamGetInt,
  SystemServiceGetDisplaySafeAreaInfo,
  SystemServiceGetHdrToneMapLuminance,
  SystemServiceGetStatus,
  SystemServiceGetNoticeScreenSkipFlag,
  KernelGettimeofday,
  KernelUuidCreate,
  PlayGoOpen,
  PlayGoGetLocus,
  PlayGoGetToDoList,
  PlayGoGetProgress,
  PlayGoGetEta,
  PlayGoGetChunkId,
  PlayGoGetLanguageMask,
  PlayGoGetInstallSpeed,
  RtcGetCurrentClockLocalTime,
  RtcGetCurrentClockUtc,
  RtcGetCurrentTick,
  RtcGetDayOfWeek,
  RtcGetTickResolution,
  UserServiceGetUserName,
  UserServiceGetGamePresets,
  UserServiceGetAccessibilitySetting,
  NpEntitlementAccessGetSkuFlag,
  NpEntitlementAccessGetAddcontList,
  NpReturnSignedOut,
  NpHasSignedUp,
  NpGetAccountCountryA,
  KernelOpen,
  KernelRead,
  KernelPread,
  KernelLseek,
  KernelClose,
  KernelFsync,
  PosixLseek,
  PosixClose,
  PosixFsync,
  PosixClockGettime,
  KernelCreateEqueue,
  KernelDeleteEqueue,
  KernelWaitEqueue,
  KernelAddUserEvent,
  KernelDeleteUserEvent,
  KernelTriggerUserEvent,
  KernelAddAmprEvent,
  KernelDeleteAmprEvent,
  KernelGetEventId,
  KernelGetEventData,
  KernelGetEventFflags,
  KernelGetEventFilter,
  KernelGetEventError,
  KernelGetEventUserData,
  AmprCommandBufferSetBuffer,
  AmprCommandBufferReset,
  AmprCommandBufferGetSize,
  AmprCommandBufferGetCurrentOffset,
  AmprCommandBufferGetNumCommands,
  AmprCommandBufferGetBufferBaseAddress,
  AmprCommandBufferWriteAddress,
  AmprCommandBufferWriteKernelEventQueue,
  AmprCommandBufferWaitOnAddress,
  AmprAmmCommandBufferMap,
  AmprAmmCommandBufferUnmap,
  AmprAmmSubmitCommandBuffer,
  AmprAprCommandBufferReadFile,
  KernelAprResolveFilepathsToIds,
  KernelAprResolveFilepathsToIdsAndFileSizes,
  KernelAprGetFileSize,
  KernelAprSubmitCommandBuffer,
  KernelAprSubmitCommandBufferAndGetId,
  KernelAprSubmitCommandBufferAndGetResult,
  KernelAprWaitCommandBuffer,
  KernelReturnPositiveHandle,
  AmprAmmGetVirtualAddressRanges,
  AmprAmmGiveDirectMemory,
  VideoOutOpen,
  VideoOutRegisterBuffers,
  VideoOutSubmitFlip,
  VideoOutAddFlipEvent,
  VideoOutGetVblankStatus,
  VideoOutGetFlipStatus,
  VideoOutIsFlipPending,
  VideoOutGetOutputStatus,
  VideoOutSetBufferAttribute2,
  VideoOutSubmitChangeBufferAttribute2,
  VideoOutIsOutputSupported,
  VideoOutInitializeOutputOptions,
  UserServiceGetEvent,
  SaveDataDirNameSearch,
  SaveDataGetEventResult,
  SaveDataAsyncPrepare2mfS,
  SaveDataMount3,
  KernelWrite,
  PadInit,
  PadOpen,
  PadReadState,
  PadRead,
  PadGetControllerInformation,
  PadGetHandle,
  AudioOutInit,
  AudioOutOpen,
  AudioOutOutput,
  AudioOut2ContextQueryMemory,
  AudioOut2ContextCreate,
  AudioOut2ContextResetParam,
  AudioOut2ContextGetQueueLevel,
  AudioOut2ContextAdvance,
  AudioOut2UserCreate,
  AudioOut2PortCreate,
  AudioOut2PortGetState,
  AudioOut2GetSpeakerInfo,
  GnmSubmitCommandBuffers,
  SysmoduleLoadModule,
  AgcGetRegisterDefaults,
  AgcGetRegisterDefaultsInternal,
  AgcGetRegisterDefaults2,
  AgcGetRegisterDefaults2Internal,
  AgcGetIsTrinityMode,
  AgcCreateShader,
  AgcGetDataPacketPayloadAddress,
  AgcCbSetShRegisterRangeDirect,
  AgcCbSetUcRegisterRangeDirect,
  AgcDcbSetShRegistersIndirect,
  AgcDcbSetCxRegistersIndirect,
  AgcDcbSetUcRegistersIndirect,
  AgcPatchIndirectAddress,
  AgcPatchIndirectAddRegisters,
  AgcPatchIndirectSetNumRegisters,
  AgcCbAllocNop0,
  AgcCbAllocNop2,
  AgcCbAllocNop8,
  AgcCbSetShRegisterRangeDirectGetSize,
  AgcCbSetShRegistersDirect,
  AgcDcbDrawIndexAuto,
  AgcDcbDrawIndex,
  AgcDcbDrawIndexOffset,
  AgcDcbSetIndexBuffer,
  AgcDcbSetIndexCount,
  AgcDcbSetIndexSize,
  AgcDcbSetBaseIndirectArgs,
  AgcDcbDrawIndirect,
  AgcDcbDrawIndexIndirect,
  AgcDcbDrawIndirectMulti,
  AgcDcbDrawIndexIndirectMulti,
  AgcDcbSetNumInstances,
  AgcDcbDispatchIndirect,
  AgcDcbSetFlip,
  AgcDcbWaitUntilSafeForRendering,
  AgcSetNop,
  AgcCbDispatch,
  AgcCbReleaseMem,
  AgcDcbWriteData,
  AgcAcbWriteData,
  AgcDcbEventWrite,
  AgcAcbEventWrite,
  AgcQueueEopPatchAddress,
  AgcWriteDataPatchAddress,
  AgcDcbWaitRegMem,
  AgcAcbWaitRegMem,
  AgcWaitRegMemPatchAddress,
  AgcDcbDmaData,
  AgcAcbDmaData,
  AgcDriverQueryResourceMemReqs,
  AgcSubmitDcb,
  AgcSubmitDcbPacket,
  AgcSubmitMultiDcbs,
  AgcDriverSubmitAcb,
  AgcDriverSubmitMultiAcbs,
  FiberInitialize,
  FiberFinalize,
  FiberRun,
  FiberSwitch,
  FiberReturnToThread,
  FiberGetSelf,
  FiberOptParamInitialize,
  VideoOutRegisterBuffers2,
  UserServiceInitialize,
  UserServiceTerminate,
  UserServiceGetInitialUser,
  UserServiceGetLoginUserIdList,
  KernelLoadStartModule,
  KernelDlsym,
  KernelGetModuleInfo,
  KernelPthreadSetName,
  AudioOut2ContextDestroy,
  AudioOut2ContextPush,
  AudioOut2PortDestroy,
  AudioOut2PortSetAttributes,
  AudioOut2Terminate,
  AgcAcbDispatchIndirect,  // iter15: async-compute variant takes a 64-bit args POINTER
  AgcGetFusedShaderSize,   // iter25: dolOmWH+huQ (sceAgcGetFusedShaderSize_0080)
  AgcFuseShaderHalves,     // iter25: fd5Bp5tGTgo (sceAgcFuseShaderHalves_0200)
  AgcCreateInterpolantMapping10000,  // dbOlWdppb4o (sceAgcCreateInterpolantMapping_10000)
  AgcCreateInterpolantMapping0100,   // sceAgcCreateInterpolantMapping_0100
  AgcUpdateInterpolantMapping10000,  // sceAgcUpdateInterpolantMapping_10000
  AgcUpdateInterpolantMapping0100,   // sceAgcUpdateInterpolantMapping_0100
  AgcCreatePrimState,                // D9sr1xGUriE (sceAgcCreatePrimState)
  AgcUpdatePrimState,                // Y3ymLfZ1384 (sceAgcUpdatePrimState)
};

/// Computes the 64-bit Orbis/Prospero NID for a symbol name using SHA-1 + SCE NID key.
[[nodiscard]] std::uint64_t compute_ps5_nid(std::string_view symbol_name) noexcept;

using GnmSubmitHook = OrbisResult (*)(void* user_data,
                                      std::uint64_t dcb_addr,
                                      std::uint32_t dcb_dword_count) noexcept;
using VideoOutFlipHook = void (*)(void* user_data,
                                  std::uint32_t buffer_index,
                                  const VideoOutBufferSlot& slot,
                                  std::int64_t flip_arg) noexcept;
using GuestReadU64Hook = bool (*)(void* user_data, std::uint64_t addr, std::uint64_t& out) noexcept;
using GuestWriteU64Hook = bool (*)(void* user_data, std::uint64_t addr, std::uint64_t val) noexcept;
using GuestMapMemHook = bool (*)(void* user_data,
                                 std::uint64_t requested_va,
                                 std::size_t size,
                                 std::uint64_t& out_va) noexcept;
using GuestFiberCallHook = void (*)(void* user_data,
                                    std::uint64_t entry,
                                    std::uint64_t arg0,
                                    std::uint64_t arg1,
                                    std::uint64_t stack_addr,
                                    std::uint64_t stack_size) noexcept;
using GuestFiberCpuSwapHook = void (*)(void* user_data,
                                       std::vector<std::uint8_t>& save_state,
                                       const std::vector<std::uint8_t>* restore_state,
                                       bool starting_new_fiber) noexcept;
using GuestPthreadCreateHook = bool (*)(void* user_data,
                                        std::uint64_t entry,
                                        std::uint64_t arg,
                                        std::uint64_t thread_block) noexcept;
using GuestPthreadExitHook = void (*)(void* user_data, std::uint64_t retval) noexcept;
using GuestCallHook = std::uint64_t (*)(void* user_data,
                                        std::uint64_t fn,
                                        int arg_count,
                                        const std::uint64_t* args) noexcept;

struct NidBinding {
  std::uint64_t nid = 0;
  std::string_view library;
  std::string_view symbol_name;
  HleStubId stub_id = HleStubId::KernelGetSdkVersion;
};

struct TlsModuleTemplate {
  std::vector<std::uint8_t> init_data;
  std::uint64_t memsz = 0;
  std::uint64_t align = 16;
};

using ModuleExports = std::unordered_map<std::uint64_t, std::uint64_t>;  // NID -> guest address

struct HleRuntime {
  // Publish a successfully linked image before its guest constructors run.
  void register_module_exports(std::string guest_path, ModuleExports exports) noexcept;
  LibKernelStub libkernel;
  AppFiles app_files;
  GuestVm vm;
  using GuestBuffer = std::uint8_t* (*)(void*, std::uint64_t, std::size_t) noexcept;
  GuestBuffer guest_buffer_hook = nullptr;
  VideoOutStub video_out;
  bool ps4_vblank_abi = false;
  PadStub pad;
  AudioOutStub audio_out;
  std::shared_ptr<AudioOut2Hle> audio_out2;
  SysmoduleStub sysmodule;
  AgcStub agc;
  GnmSubmitHook gnm_submit_hook = nullptr;
  void* gnm_submit_user_data = nullptr;
  VideoOutFlipHook video_out_flip_hook = nullptr;
  void* video_out_flip_user_data = nullptr;
  GuestReadU64Hook guest_read_u64_hook = nullptr;
  GuestWriteU64Hook guest_write_u64_hook = nullptr;
  void* guest_mem_user_data = nullptr;
  GuestMapMemHook guest_map_mem_hook = nullptr;
  void* guest_map_mem_user_data = nullptr;
  GuestFiberCallHook guest_fiber_call_hook = nullptr;
  GuestFiberCpuSwapHook guest_fiber_cpu_swap_hook = nullptr;
  void* guest_fiber_user_data = nullptr;
  GuestPthreadCreateHook guest_pthread_create_hook = nullptr;
  GuestPthreadExitHook guest_pthread_exit_hook = nullptr;
  void* guest_pthread_user_data = nullptr;
  GuestCallHook guest_call_hook = nullptr;
  void* guest_call_user_data = nullptr;
  const std::uint64_t* guest_stack_args = nullptr;
  bool host_pointers_valid = false;
  std::uint64_t tls_runtime_id = 0;
  std::vector<TlsModuleTemplate> tls_modules;
  std::shared_ptr<void> fiber_table;
  std::shared_ptr<void> sema_table;
  std::shared_ptr<void> sync_table;

  /// Sets per-thread stack args pointer for concurrent HLE dispatch.
  static const std::uint64_t* swap_thread_guest_stack_args(const std::uint64_t* args) noexcept;
  /// Sets per-thread pthread_self() block pointer for spawned guest pthreads.
  static void set_thread_pthread_self(std::uint64_t thread_block) noexcept;

  [[nodiscard]] OrbisResult initialize() noexcept;
  /// Wakes blocked synchronization waiters during executor teardown.
  void request_shutdown() noexcept;
  /// Dumps currently blocked HLE synchronization waits and recent APR/AGC activity.
  void dump_stall_diagnostics(std::FILE* out) const noexcept;

  /// Registers a module's PT_TLS template and returns its 1-based dynamic TLS module ID.
  [[nodiscard]] std::uint64_t register_tls_module(std::vector<std::uint8_t> init_data,
                                                  std::uint64_t memsz,
                                                  std::uint64_t align) noexcept;

  /// Resolves a FreeBSD/PS5 __tls_get_addr(TlsIndex*) request for the calling thread.
  [[nodiscard]] std::uint64_t tls_get_addr(std::uint64_t index_addr) const noexcept;

  /// Returns true if a PS5 library name has at least a baseline HLE stub module.
  [[nodiscard]] static bool is_library_supported(std::string_view library_name) noexcept;

  /// Resolves a (library, nid) pair to a known HLE stub without throwing exceptions.
  [[nodiscard]] std::expected<HleStubId, HleError>
  resolve_nid(std::string_view library, std::uint64_t nid) const noexcept;

  /// Invokes a resolved HLE stub with up to six 64-bit SysV ABI arguments.
  [[nodiscard]] std::expected<std::int64_t, HleError>
  invoke(HleStubId stub_id,
         std::uint64_t arg0 = 0,
         std::uint64_t arg1 = 0,
         std::uint64_t arg2 = 0,
         std::uint64_t arg3 = 0,
         std::uint64_t arg4 = 0,
         std::uint64_t arg5 = 0) noexcept;

  [[nodiscard]] static const std::vector<NidBinding>& builtin_nids() noexcept;
};

// grokie iter11 diagnostics: active only when PS5_SYNC_COUNTERS or PS5_TRACE_POLL
// is set; otherwise both are cheap no-ops and behaviour is unchanged.
/// Records the guest return address of the HLE import about to be dispatched on this thread.
void hle_diag_note_caller(std::uint64_t guest_ret_addr, std::uint64_t guest_rbp = 0) noexcept;
/// Formats " gtid=<n> gname=\"...\" last=<stub>(a0,a1,a2)->rc" for the calling thread
/// (used by the timed-stop BBCPU_SNAP signal handler). Writes "" and returns 0 when off.
int hle_diag_format_current_thread(char* buf, std::size_t cap) noexcept;

}  // namespace ps5::hle_os
