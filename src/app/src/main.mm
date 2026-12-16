#import <Cocoa/Cocoa.h>
#import "bundled_game.hpp"
#import <QuartzCore/CADisplayLink.h>
#import <QuartzCore/CAMetalLayer.h>

#include "ps5/cpu_x86/cpu.hpp"
#include "ps5/cpu_x86/rosetta.hpp"
#include "ps5/gpu_metal/metal_backend.hpp"
#include "ps5/gpu_metal/pm4.hpp"
#include "ps5/hle_os/stubs.hpp"
#include "ps5/loader/elf64.hpp"
#include "ps5/shader_rdna2/compiler.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <unistd.h>
#include <cstdio>
#if PS5_ENABLE_BBCPU
extern "C" void bbcpu_get_live_stats(std::uint64_t* threads, std::uint64_t* decoded_blocks,
                                     std::uint64_t* decoded_insns, std::uint64_t* translated_blocks,
                                     std::uint64_t* fallbacks);
extern "C" void bbcpu_set_stop(int stop);
#endif
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

extern "C" {
extern std::atomic<std::uint64_t> ps5_vo_submit_flip_calls;
extern std::atomic<std::uint64_t> ps5_vo_submit_flip_rejects;
extern std::atomic<std::uint64_t> ps5_vo_flip_done_events;
void ps5_hle_dump_last_flip_thread(std::int64_t frozen_ms, std::uint64_t stuck_flips) noexcept;
extern "C" std::uint64_t ps5_hle_last_flip_host_tid() noexcept;
extern "C" __attribute__((weak)) int ps5_r300_flip_pc_sample(std::uint64_t, const char*, std::uint64_t*, int) noexcept { return 0; }  // R300: strong def in bbcpu builds
extern "C" void ps5_gpu_r300_label_report(const std::uint64_t* addrs, int n, const char* tag) noexcept;
std::uint32_t ps5_hle_prompt_active_flip() noexcept;
void ps5_gpu_dump_label_census(const char* tag, std::uint32_t flip) noexcept;
}

@interface MetalHostView : NSView
@property(nonatomic, assign) ps5::gpu_metal::TriangleRenderer* renderer;
@end

@implementation MetalHostView

- (instancetype)initWithFrame:(NSRect)frameRect {
  self = [super initWithFrame:frameRect];
  if (self != nil) {
    self.wantsLayer = YES;
  }
  return self;
}

- (CALayer*)makeBackingLayer {
  return [CAMetalLayer layer];
}

- (void)syncDrawableSize {
  if (self.renderer == nullptr) {
    return;
  }
  const CGSize backing = [self convertSizeToBacking:self.bounds.size];
  self.renderer->resize(static_cast<std::uint32_t>(backing.width),
                        static_cast<std::uint32_t>(backing.height));
}

- (void)setFrameSize:(NSSize)newSize {
  [super setFrameSize:newSize];
  [self syncDrawableSize];
}

- (void)viewDidChangeBackingProperties {
  [super viewDidChangeBackingProperties];
  [self syncDrawableSize];
}

@end

@interface AppController : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property(nonatomic, strong) NSWindow* window;
@property(nonatomic, strong) MetalHostView* metalView;
@property(nonatomic, strong) CADisplayLink* displayLink;
@end

@implementation AppController {
  std::unique_ptr<ps5::gpu_metal::TriangleRenderer> _renderer;
  ps5::hle_os::HleRuntime _hleRuntime;
  std::int32_t _videoHandle;
  CFTimeInterval _startTime;
}

- (void)applicationDidFinishLaunching:(NSNotification*)notification {
  (void)notification;

  if (_hleRuntime.initialize() != ps5::hle_os::kOrbisOk) {
    std::fprintf(stderr, "Failed to initialize HLE OS stubs\n");
    [NSApp terminate:nil];
    return;
  }

  _videoHandle = 1;
  (void)_hleRuntime.video_out.register_buffers(_videoHandle, 2, 1280, 720);

  const NSRect frame = NSMakeRect(0.0, 0.0, 1280.0, 720.0);
  const NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                  NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;

  self.window = [[NSWindow alloc] initWithContentRect:frame
                                            styleMask:style
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  self.window.title = @"my-ps5-emu — Milestone 1 (PM4 -> Native Metal)";
  self.window.delegate = self;

  self.metalView = [[MetalHostView alloc] initWithFrame:frame];
  self.window.contentView = self.metalView;

  CAMetalLayer* metalLayer = (CAMetalLayer*)self.metalView.layer;
  auto rendererResult = ps5::gpu_metal::TriangleRenderer::create((__bridge void*)metalLayer);
  if (!rendererResult.has_value()) {
    std::fprintf(stderr, "Failed to initialize Metal TriangleRenderer\n");
    [NSApp terminate:nil];
    return;
  }

  _renderer = std::move(*rendererResult);
  self.metalView.renderer = _renderer.get();
  [self.metalView syncDrawableSize];

  std::fprintf(stdout, "Metal device active: %.*s\n",
               static_cast<int>(_renderer->device_name().size()),
               _renderer->device_name().data());

  _startTime = CACurrentMediaTime();
  self.displayLink = [self.metalView displayLinkWithTarget:self selector:@selector(onDisplayLink:)];
  self.displayLink.preferredFrameRateRange = CAFrameRateRangeMake(60.0f, 60.0f, 60.0f);
  [self.displayLink addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];

  [self.window center];
  [self.window makeKeyAndOrderFront:nil];
  [NSApp activateIgnoringOtherApps:YES];
}

- (void)onDisplayLink:(CADisplayLink*)sender {
  (void)sender;
  if (_renderer) {
    const double elapsed = CACurrentMediaTime() - _startTime;
    _renderer->render_frame(elapsed);
    const std::uint32_t buf_idx =
        static_cast<std::uint32_t>(_hleRuntime.video_out.flip_count() & 1U);
    (void)_hleRuntime.video_out.submit_flip(_videoHandle, buf_idx);
  }
}

- (void)windowWillClose:(NSNotification*)notification {
  (void)notification;
  [self.displayLink invalidate];
  self.displayLink = nil;
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)sender {
  (void)sender;
  return YES;
}

@end

namespace {

int inspect_binary(const char* path, std::uint64_t dump_vaddr = 0, std::size_t dump_len = 0) noexcept {
  const auto loaded = ps5::loader::load_self_or_elf64_file(path, true);
  if (!loaded.has_value()) {
    std::fprintf(stderr, "Failed to inspect '%s' (loader error %u)\n",
                 path, static_cast<unsigned>(loaded.error()));
    return 1;
  }

  if (dump_len > 0U && !loaded->segments.empty()) {
    const auto& seg = loaded->segments[0];
    if (dump_vaddr >= seg.vaddr && (dump_vaddr - seg.vaddr) < seg.memory.size()) {
      const std::size_t off = static_cast<std::size_t>(dump_vaddr - seg.vaddr);
      const std::size_t n = std::min(dump_len, seg.memory.size() - off);
      for (std::size_t i = 0; i < n; ++i) {
        std::fprintf(stdout, "%02x%c", seg.memory[off + i], ((i + 1U) % 16U == 0U || i + 1U == n) ? '\n' : ' ');
      }
      return 0;
    }
  }

  std::fprintf(stdout, "Binary: %s\n", path);
  std::fprintf(stdout, "  Format: %s (magic=0x%08x)\n",
               loaded->is_self ? "PS5/PS4 FSELF" : "Raw ELF64",
               loaded->self_magic);
  std::fprintf(stdout, "  Entry: 0x%llx\n", static_cast<unsigned long long>(loaded->entry));
  std::fprintf(stdout, "  Segments: %zu (init=0x%llx)\n",
               loaded->segments.size(), static_cast<unsigned long long>(loaded->init_vaddr));
  for (std::size_t i = 0; i < loaded->segments.size(); ++i) {
    const auto& seg = loaded->segments[i];
    std::fprintf(stdout, "    SEG[%zu] vaddr=0x%08llx..0x%08llx size=0x%zx flags=%u (%c%c%c)\n",
                 i,
                 static_cast<unsigned long long>(seg.vaddr),
                 static_cast<unsigned long long>(seg.vaddr + seg.memory.size()),
                 seg.memory.size(),
                 seg.flags,
                 (seg.flags & 4U) ? 'R' : '-',
                 (seg.flags & 2U) ? 'W' : '-',
                 (seg.flags & 1U) ? 'X' : '-');
  }
  std::fprintf(stdout, "  SELF entries: %zu\n", loaded->self_entries.size());
  std::fprintf(stdout, "  DT_NEEDED PRXs: %zu\n", loaded->needed_libraries.size());
  std::fprintf(stdout, "  Import libraries: %zu\n", loaded->import_libraries.size());
  std::fprintf(stdout, "  Resolved NID imports: %zu\n", loaded->resolved_imports.size());

  std::size_t supported_libs = 0;
  for (const auto& [id, name] : loaded->import_libraries) {
    const bool ok = ps5::hle_os::HleRuntime::is_library_supported(name);
    if (ok) {
      ++supported_libs;
    }
    std::fprintf(stdout, "    LIB[%u] %-34s %s\n",
                 id, name.c_str(), ok ? "[HLE stubbed]" : "[unimplemented]");
  }
  std::fprintf(stdout, "  HLE library baseline coverage: %zu / %zu\n",
               supported_libs, loaded->import_libraries.size());

  const std::size_t preview = std::min<std::size_t>(10, loaded->resolved_imports.size());
  for (std::size_t i = 0; i < preview; ++i) {
    const auto& imp = loaded->resolved_imports[i];
    std::fprintf(stdout, "    NID 0x%016llx (%s / %s)\n",
                 static_cast<unsigned long long>(imp.nid),
                 imp.raw_symbol.c_str(),
                 imp.library_name.c_str());
  }
  for (const auto& imp : loaded->resolved_imports) {
    if (imp.library_name == "libSceVideoOut" || imp.library_name == "libSceSysmodule" ||
        (imp.library_name == "libkernel" && imp.raw_symbol.rfind("sce", 0) == 0)) {
      std::fprintf(stdout, "    SAMPLE %s: %s (0x%016llx)\n",
                   imp.library_name.c_str(), imp.raw_symbol.c_str(),
                   static_cast<unsigned long long>(imp.nid));
    }
  }
  return 0;
}

int trace_game_entry(const char* game_dir, std::uint64_t max_steps) noexcept {
  const std::string dir(game_dir);
  const std::string eboot_path = dir + "/eboot.bin";
  const std::string libc_path = dir + "/sce_module/libc.prx";

  const auto eboot = ps5::loader::load_self_or_elf64_file(eboot_path, true);
  if (!eboot.has_value()) {
    std::fprintf(stderr, "Failed to load '%s' (error %u)\n",
                 eboot_path.c_str(), static_cast<unsigned>(eboot.error()));
    return 1;
  }

  ps5::hle_os::HleRuntime hle;
  (void)hle.initialize();
  if (!hle.app_files.mount(game_dir)) {
    std::perror("mount /app0");
    return 1;
  }

  ps5::cpu_x86::X86Interpreter cpu;
  cpu.bind_hle_runtime(&hle);
  cpu.set_trace_unimplemented_nids(true);

  constexpr std::uint64_t kEbootBias = 0x0000000200000000ULL;
  constexpr std::uint64_t kLibcBias = 0x0000000400000000ULL;
  std::unordered_map<std::uint64_t, std::uint64_t> prx_exports;

  if (const auto libc = ps5::loader::load_self_or_elf64_file(libc_path, true); libc.has_value()) {
    if (cpu.memory.map_loaded_image(*libc, kLibcBias).has_value()) {
      const auto libc_link = cpu.link_image(*libc, kLibcBias, {});
      if (libc_link.has_value()) {
        for (const auto& exp : libc->exports) {
          prx_exports[exp.nid] = kLibcBias + exp.vaddr;
        }
        hle.register_module_exports("/app0/sce_module/libc.prx", prx_exports);
        std::fprintf(stdout,
                     "Linked libc.prx: exports=%zu relocs=%zu hle_stubs=%zu trace_stubs=%zu\n",
                     libc->exports.size(),
                     libc_link->relative_relocs_applied,
                     libc_link->bound_to_hle_stubs,
                     libc_link->bound_to_trace_stubs);
      }
    }
  }

  if (!cpu.memory.map_loaded_image(*eboot, kEbootBias).has_value()) {
    std::fprintf(stderr, "Failed to map eboot.bin segments into guest memory\n");
    return 1;
  }

  const auto eboot_link = cpu.link_image(*eboot, kEbootBias, prx_exports);
  if (!eboot_link.has_value()) {
    std::fprintf(stderr, "Failed to relocate/link eboot.bin (error %u)\n",
                 static_cast<unsigned>(eboot_link.error()));
    return 1;
  }

  ps5::hle_os::ModuleExports main_exports;
  for (const auto& exp : eboot->exports) {
    main_exports[exp.nid] = kEbootBias + exp.vaddr;
  }
  hle.register_module_exports("/app0/eboot.bin", std::move(main_exports));

  std::fprintf(stdout,
               "Linked eboot.bin: segments=%zu relocs=%zu prx_resolved=%zu hle_stubs=%zu trace_stubs=%zu\n",
               eboot->segments.size(),
               eboot_link->relative_relocs_applied,
               eboot_link->resolved_to_prx_exports,
               eboot_link->bound_to_hle_stubs,
               eboot_link->bound_to_trace_stubs);

  constexpr std::uint64_t kStackBase = 0x0000007000000000ULL;
  constexpr std::size_t kStackSize = 64U * 1024U;
  if (!cpu.setup_stack(kStackBase, kStackSize).has_value()) {
    std::fprintf(stderr, "Failed to map guest stack\n");
    return 1;
  }

  // Orbis TLS/FS page at 0x5000000000 (self pointer + stack_chk_guard at +0x28)
  constexpr std::uint64_t kFsBase = 0x0000005000000000ULL;
  std::vector<std::uint8_t> fs_mem(4096, 0);
  if (!cpu.memory.map_region(kFsBase, std::move(fs_mem), 6).has_value()) {
    return 1;
  }
  (void)cpu.memory.write_u64(kFsBase + 0x00, kFsBase);
  (void)cpu.memory.write_u64(kFsBase + 0x28, 0xCAFEBABEDEADBEEFULL);
  cpu.regs.fs_base = kFsBase;

  // Orbis entry argument struct at 0x6000000000: [0]=argc(1), [8]=argv[0], [16]=0, [24]="eboot.bin"
  constexpr std::uint64_t kArgPage = 0x0000006000000000ULL;
  std::vector<std::uint8_t> arg_mem(4096, 0);
  const char* arg0 = "eboot.bin";
  std::memcpy(arg_mem.data() + 64, arg0, std::strlen(arg0) + 1);
  if (!cpu.memory.map_region(kArgPage, std::move(arg_mem), 6).has_value()) {
    return 1;
  }
  (void)cpu.memory.write_u64(kArgPage + 0, 1ULL);
  (void)cpu.memory.write_u64(kArgPage + 8, kArgPage + 64);

  auto print_run = [&](const char* label, std::uint64_t target_vaddr) {
    cpu.clear_nid_trace();
    cpu.regs.gpr[ps5::cpu_x86::RDI] = kArgPage;
    cpu.regs.gpr[ps5::cpu_x86::RSI] = 0;
    cpu.regs.rip = target_vaddr;

    struct TraceStep {
      std::uint64_t rip = 0;
      std::uint64_t rsp = 0;
      std::uint64_t rdi = 0;
      std::uint64_t rax = 0;
      std::uint8_t bytes[8] = {};
    };
    std::vector<TraceStep> ring(24);
    std::size_t ring_idx = 0;

    std::uint64_t steps = 0;
    for (std::uint64_t i = 0; i < max_steps; ++i) {
      TraceStep cur{};
      cur.rip = cpu.regs.rip;
      cur.rsp = cpu.regs.gpr[ps5::cpu_x86::RSP];
      cur.rdi = cpu.regs.gpr[ps5::cpu_x86::RDI];
      cur.rax = cpu.regs.gpr[ps5::cpu_x86::RAX];
      for (std::size_t b = 0; b < 8; ++b) {
        const auto bv = cpu.memory.read_u8(cur.rip + b);
        cur.bytes[b] = bv.has_value() ? *bv : 0U;
      }
      ring[ring_idx % ring.size()] = cur;
      ++ring_idx;

      const auto st = cpu.step();
      if (!st.has_value()) {
        const auto op_byte = cpu.memory.read_u8(cpu.regs.rip);
        std::fprintf(stdout,
                     "  [%s] stopped after %llu steps: cpu_error=%u rip=0x%llx op=0x%02x fault=0x%llx rdi=0x%llx rsi=0x%llx rdx=0x%llx rcx=0x%llx rax=0x%llx\n",
                     label,
                     static_cast<unsigned long long>(steps),
                     static_cast<unsigned>(st.error()),
                     static_cast<unsigned long long>(cpu.regs.rip),
                     op_byte.has_value() ? *op_byte : 0U,
                     static_cast<unsigned long long>(cpu.memory.last_fault_addr()),
                     static_cast<unsigned long long>(cpu.regs.gpr[ps5::cpu_x86::RDI]),
                     static_cast<unsigned long long>(cpu.regs.gpr[ps5::cpu_x86::RSI]),
                     static_cast<unsigned long long>(cpu.regs.gpr[ps5::cpu_x86::RDX]),
                     static_cast<unsigned long long>(cpu.regs.gpr[ps5::cpu_x86::RCX]),
                     static_cast<unsigned long long>(cpu.regs.gpr[ps5::cpu_x86::RAX]));
        const std::size_t count = std::min<std::size_t>(ring_idx, ring.size());
        const std::size_t start = (ring_idx > ring.size()) ? (ring_idx - ring.size()) : 0U;
        for (std::size_t k = 0; k < count; ++k) {
          const auto& s = ring[(start + k) % ring.size()];
          std::fprintf(stdout,
                       "    [-%zu] rip=0x%llx (rel=0x%llx) bytes=%02x %02x %02x %02x %02x %02x rsp=0x%llx rdi=0x%llx rax=0x%llx\n",
                       count - 1U - k,
                       static_cast<unsigned long long>(s.rip),
                       static_cast<unsigned long long>(s.rip - kEbootBias),
                       s.bytes[0], s.bytes[1], s.bytes[2], s.bytes[3], s.bytes[4], s.bytes[5],
                       static_cast<unsigned long long>(s.rsp),
                       static_cast<unsigned long long>(s.rdi),
                       static_cast<unsigned long long>(s.rax));
        }
        break;
      }
      ++steps;
      if (*st != ps5::cpu_x86::HaltReason::Running) {
        std::fprintf(stdout,
                     "  [%s] halted cleanly (%u) after %llu steps, rax=0x%llx\n",
                     label,
                     static_cast<unsigned>(*st),
                     static_cast<unsigned long long>(steps),
                     static_cast<unsigned long long>(cpu.regs.gpr[ps5::cpu_x86::RAX]));
        break;
      }
      if (i + 1 == max_steps) {
        std::fprintf(stdout, "  [%s] reached step budget (%llu steps), rip=0x%llx (rel=0x%llx)\n",
                     label,
                     static_cast<unsigned long long>(steps),
                     static_cast<unsigned long long>(cpu.regs.rip),
                     static_cast<unsigned long long>(cpu.regs.rip - kEbootBias));
      }
    }

    std::fprintf(stdout, "  [%s] NID calls traced: %zu\n", label, cpu.nid_trace().size());
    std::unordered_map<std::uint64_t, std::size_t> nid_counts;
    std::vector<std::size_t> unique_indices;
    for (std::size_t k = 0; k < cpu.nid_trace().size(); ++k) {
      const auto nid = cpu.nid_trace()[k].nid;
      if (nid_counts[nid]++ == 0U) {
        unique_indices.push_back(k);
      }
    }
    const std::size_t max_print = std::min<std::size_t>(25, unique_indices.size());
    for (std::size_t u = 0; u < max_print; ++u) {
      const auto& c = cpu.nid_trace()[unique_indices[u]];
      std::fprintf(stdout,
                   "    -> %s NID=0x%016llx (%s) calls=%zu rdi=0x%llx rsi=0x%llx [%s]\n",
                   c.library_name.c_str(),
                   static_cast<unsigned long long>(c.nid),
                   c.raw_symbol.c_str(),
                   nid_counts[c.nid],
                   static_cast<unsigned long long>(c.arg0_rdi),
                   static_cast<unsigned long long>(c.arg1_rsi),
                   c.handled_by_hle ? "HLE" : "TRACE-STUB");
    }
  };

  if (eboot->init_vaddr != 0) {
    print_run("DT_INIT", kEbootBias + eboot->init_vaddr);
    // Reset stack sentinel if DT_INIT stopped early.
    (void)cpu.memory.write_u64(kStackBase + kStackSize - 8, ps5::cpu_x86::X86Interpreter::kSentinelReturnAddr);
    cpu.regs.gpr[ps5::cpu_x86::RSP] = kStackBase + kStackSize - 8;
  }
  print_run("e_entry", kEbootBias + eboot->entry);
  return 0;
}

int run_game_flat_impl(const char* game_dir, bool use_bbcpu, std::uint64_t dispatch_budget,
                       const BundledRunOptions* options) noexcept {
  setvbuf(stdout, nullptr, _IONBF, 0);
  BundledRunProgress* shared_progress = options != nullptr ? options->progress : nullptr;
#if !PS5_ENABLE_BBCPU
  (void)dispatch_budget;
  if (use_bbcpu) {
    std::fprintf(stderr, "--arm64-run requires an arm64 build with PS5_ENABLE_BBCPU=ON\n");
    return 1;
  }
#else
  if (use_bbcpu) {
    bbcpu_set_stop(0);
  }
#endif
  if (!use_bbcpu && !ps5::cpu_x86::RosettaExecutor::is_rosetta_host_build()) {
    std::fprintf(stderr, "--rosetta-run requires the x86_64 (build/rosetta-debug) binary under Rosetta 2\n");
    return 1;
  }

  const std::string dir(game_dir);
  const std::string eboot_path = dir + "/eboot.bin";
  const std::string libc_path = dir + "/sce_module/libc.prx";

  const auto eboot = ps5::loader::load_self_or_elf64_file(eboot_path, true);
  if (!eboot.has_value()) {
    std::fprintf(stderr, "Failed to load '%s' (error %u)\n",
                 eboot_path.c_str(), static_cast<unsigned>(eboot.error()));
    return 1;
  }

  ps5::hle_os::HleRuntime hle;
  (void)hle.initialize();
  if (!hle.app_files.mount(game_dir)) {
    std::perror("mount /app0");
    return 1;
  }

  struct MetalSubmitContext {
    std::unique_ptr<ps5::gpu_metal::TriangleRenderer> owned_renderer;
    ps5::gpu_metal::TriangleRenderer* renderer = nullptr;
    std::mutex owned_mu;
    std::mutex* mu = nullptr;
    BundledRunProgress* progress = nullptr;
    std::atomic<std::uint64_t> metal_submits{0ULL};
    std::atomic<std::uint64_t> metal_errors{0ULL};
    std::atomic<std::uint32_t> trace_draw_logs{0U};
    std::atomic<std::uint32_t> trace_disp_logs{0U};
    std::atomic<std::uint32_t> trace_flip_logs{0U};
    bool trace_gpu = false;
  } metal_ctx;
  metal_ctx.mu = &metal_ctx.owned_mu;
  metal_ctx.progress = shared_progress;
  metal_ctx.trace_gpu = (std::getenv("PS5_TRACE_GPU") != nullptr);
  if (options != nullptr && options->external_renderer != nullptr) {
    metal_ctx.renderer = options->external_renderer;
    if (options->external_renderer_mutex != nullptr) {
      metal_ctx.mu = options->external_renderer_mutex;
    }
  } else if (auto metal_res = ps5::gpu_metal::TriangleRenderer::create_headless(1280, 720);
             metal_res.has_value()) {
    metal_ctx.owned_renderer = std::move(*metal_res);
    metal_ctx.renderer = metal_ctx.owned_renderer.get();
  }
  if (metal_ctx.renderer != nullptr || metal_ctx.trace_gpu) {
    hle.gnm_submit_user_data = &metal_ctx;
    hle.gnm_submit_hook = [](void* user_data,
                             std::uint64_t cmd_addr,
                             std::uint32_t cmd_bytes) noexcept -> ps5::hle_os::OrbisResult {
      auto* ctx = static_cast<MetalSubmitContext*>(user_data);
      if (ctx == nullptr || cmd_addr == 0ULL || cmd_bytes < 4U) {
        return ps5::hle_os::kOrbisOk;
      }
      const auto* words =
          reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(cmd_addr));
      const std::span<const std::uint32_t> dwords(words, cmd_bytes / sizeof(std::uint32_t));
      if (ctx->trace_gpu) {
        auto parsed = ps5::gpu_metal::process_pm4_stream(dwords, true);
        if (parsed.has_value()) {
          if (!parsed->draws.empty() && ctx->trace_draw_logs.fetch_add(1U) < 15U) {
            const auto& d = parsed->draws.front();
            std::fprintf(stderr,
                         "[gpu] DCB draws=%zu (vtx=%u inst=%u idx=%d) ind_sh=%u ind_cx=%u vs=%#llx gs=%#llx ps=%#llx cb0=%#llx info=%#x a2=%#x scis=%#x gs_ud=[%#x,%#x,%#x,%#x] ps_ud=[%#x,%#x,%#x,%#x]\n",
                         parsed->draws.size(), d.vertex_count, d.instance_count, d.indexed ? 1 : 0,
                         parsed->indirect_sh_tables, parsed->indirect_cx_tables,
                         static_cast<unsigned long long>(d.vs_addr),
                         static_cast<unsigned long long>(d.gs_addr),
                         static_cast<unsigned long long>(d.ps_addr),
                         static_cast<unsigned long long>(d.cb0_base),
                         d.cb0_info, d.cb0_attrib2, d.scissor_br,
                         d.gs_user_data[0], d.gs_user_data[1], d.gs_user_data[2], d.gs_user_data[3],
                         d.ps_user_data[0], d.ps_user_data[1], d.ps_user_data[2], d.ps_user_data[3]);
            if (std::getenv("PS5_TRACE_GPU_SHADERS") != nullptr) {
              if (auto pkts = ps5::gpu_metal::parse_pm4_stream(dwords); pkts.has_value()) {
                for (const auto& p : *pkts) {
                  if (p.opcode == ps5::gpu_metal::kPm4SetShReg && p.payload.size() >= 2U) {
                    const std::uint32_t base_reg = p.payload[0] & 0xFFFFU;
                    std::fprintf(stderr, "  [dir SH reg=%#x n=%zu]:", base_reg, p.payload.size() - 1U);
                    for (std::size_t j = 1; j < std::min<std::size_t>(p.payload.size(), 17U); ++j) {
                      std::fprintf(stderr, " %#x", p.payload[j]);
                    }
                    std::fprintf(stderr, "\n");
                  }
                  if ((p.opcode == ps5::gpu_metal::kPm4SetShRegIndirect ||
                       p.opcode == ps5::gpu_metal::kPm4SetCxRegIndirect) &&
                      p.payload.size() >= 4U) {
                    const std::uint64_t tbl = static_cast<std::uint64_t>(p.payload[0] & ~3U) |
                                              (static_cast<std::uint64_t>(p.payload[1]) << 32U);
                    const std::uint32_t cnt = p.payload[3] & 0x3FFFU;
                    const auto* pairs = reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(tbl));
                    std::fprintf(stderr, "  [ind %s cnt=%u tbl=%#llx]:",
                                 p.opcode == ps5::gpu_metal::kPm4SetShRegIndirect ? "SH" : "CX",
                                 cnt, static_cast<unsigned long long>(tbl));
                    for (std::uint32_t j = 0; j < std::min<std::uint32_t>(cnt, 24U); ++j) {
                      std::fprintf(stderr, " %#x=%#x", pairs[j * 2U], pairs[j * 2U + 1U]);
                    }
                    std::fprintf(stderr, "\n");
                  }
                }
              }
            }
          } else if (!parsed->dispatches.empty() && ctx->trace_disp_logs.fetch_add(1U) < 40U) {
            const auto& disp = parsed->dispatches.front();
            std::fprintf(stderr,
                         "[gpu] DCB dispatches=%zu (%ux%ux%u tg=%ux%ux%u) ind_sh=%u cs=%#llx ud=[%#x,%#x,%#x,%#x,%#x,%#x,%#x,%#x]\n",
                         parsed->dispatches.size(), disp.dim_x, disp.dim_y, disp.dim_z,
                         disp.tg_x, disp.tg_y, disp.tg_z,
                         parsed->indirect_sh_tables,
                         static_cast<unsigned long long>(disp.cs_addr),
                         disp.cs_user_data[0], disp.cs_user_data[1],
                         disp.cs_user_data[2], disp.cs_user_data[3],
                         disp.cs_user_data[4], disp.cs_user_data[5],
                         disp.cs_user_data[6], disp.cs_user_data[7]);
          }
          if (std::getenv("PS5_TRACE_GPU_SHADERS") != nullptr) {
            for (const auto& disp : parsed->dispatches) {
              for (int k = 0; k + 1 < 16; ++k) {
                const std::uint64_t a256 = (static_cast<std::uint64_t>(disp.cs_user_data[k]) << 8U) |
                                           (static_cast<std::uint64_t>(disp.cs_user_data[k + 1] & 0xFFU) << 40U);
                if (a256 == 0x7125f00000ULL || a256 == 0x7127ee0000ULL) {
                  std::fprintf(stderr, "[MATCH] CS=%#llx references VideoOut buf %#llx at cs_ud[%d]!\n",
                               static_cast<unsigned long long>(disp.cs_addr),
                               static_cast<unsigned long long>(a256), k);
                }
              }
            }
            for (const auto& d : parsed->draws) {
              if (d.cb0_base == 0x7125f00000ULL || d.cb0_base == 0x7127ee0000ULL) {
                std::fprintf(stderr, "[MATCH] DRAW gs=%#llx ps=%#llx cb0=%#llx!\n",
                             static_cast<unsigned long long>(d.gs_addr),
                             static_cast<unsigned long long>(d.ps_addr),
                             static_cast<unsigned long long>(d.cb0_base));
              }
            }
          }
        }
      }
      if (ctx->renderer == nullptr) {
        return ps5::hle_os::kOrbisOk;
      }
      std::lock_guard<std::mutex> lock(*ctx->mu);
      if (ctx->renderer->submit_pm4_guest(dwords).has_value()) {
        const auto v = ctx->metal_submits.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
        if (ctx->progress != nullptr) {
          ctx->progress->metal_submits.store(v, std::memory_order_relaxed);
        }
      } else {
        const auto v = ctx->metal_errors.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
        if (ctx->progress != nullptr) {
          ctx->progress->metal_errors.store(v, std::memory_order_relaxed);
        }
      }
      return ps5::hle_os::kOrbisOk;
    };
    hle.video_out_flip_user_data = &metal_ctx;
    hle.video_out_flip_hook = [](void* user_data,
                                 std::uint32_t buf_idx,
                                 const ps5::hle_os::VideoOutBufferSlot& slot,
                                 std::int64_t flip_arg) noexcept {
      auto* ctx = static_cast<MetalSubmitContext*>(user_data);
      if (ctx == nullptr) {
        return;
      }
      if (ctx->trace_gpu && ctx->trace_flip_logs.fetch_add(1U) < 10U) {
        std::size_t nonzero = 0U;
        if (slot.registered && slot.addr >= 0x10000ULL) {
          const auto* p = reinterpret_cast<const std::uint32_t*>(static_cast<std::uintptr_t>(slot.addr));
          for (std::size_t k = 0U; k < 4096U; ++k) {
            if (p[k] != 0U) ++nonzero;
          }
        }
        std::fprintf(stderr,
                     "[gpu] FLIP idx=%u arg=%lld reg=%d addr=%#llx %ux%u fmt=%#llx tile=%u nonzero_first16k=%zu\n",
                     buf_idx, static_cast<long long>(flip_arg), slot.registered ? 1 : 0,
                     static_cast<unsigned long long>(slot.addr), slot.width, slot.height,
                     static_cast<unsigned long long>(slot.pixel_format), slot.tiling_mode, nonzero);
      }
      if (ctx->renderer != nullptr) {
        std::lock_guard<std::mutex> lock(*ctx->mu);
        ctx->renderer->present_video_out(slot.addr, slot.width, slot.height,
                                         slot.pitch_in_pixel, slot.pixel_format);
      }
    };
  }

  std::unique_ptr<ps5::cpu_x86::FlatGuestExecutor> executor;
#if PS5_ENABLE_BBCPU
  if (use_bbcpu) {
    auto native = std::make_unique<ps5::cpu_x86::BbcpuExecutor>();
    native->set_dispatch_budget(dispatch_budget);
    executor = std::move(native);
  } else
#endif
  {
    executor = std::make_unique<ps5::cpu_x86::RosettaExecutor>();
  }
  auto& cpu = *executor;
  const char* backend = use_bbcpu ? "bbcpu" : "Rosetta";

  std::atomic<bool> progress_stop{false};
  std::atomic<const char*> progress_phase{"Linking modules"};
  if (shared_progress != nullptr) {
    shared_progress->phase.store("Linking modules", std::memory_order_release);
  }
  std::thread progress_thread;
  const bool emit_progress = (std::getenv("PS5_PROGRESS") != nullptr);
  const bool stop_on_stall = (std::getenv("PS5_STOP_ON_STALL") != nullptr);
  const char* stop_after_env = std::getenv("PS5_STOP_AFTER_MS");
  const std::int64_t stop_after_ms =
      stop_after_env != nullptr ? std::strtoll(stop_after_env, nullptr, 10) : 0LL;
  const auto start_tp = std::chrono::steady_clock::now();
  if (emit_progress || shared_progress != nullptr || stop_after_ms > 0LL || stop_on_stall) {
    progress_thread = std::thread([&]() {
      bool shutdown_triggered = false;
      std::uint64_t last_flips = 0;
      std::int64_t last_flip_ms = 0;
      std::int64_t stall_snap_ms = 0;
      std::unordered_map<std::uint64_t, std::size_t> snap_calls;
      bool took_snap = false;
      while (!progress_stop.load(std::memory_order_acquire)) {
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start_tp).count();
        std::uint64_t threads = 0, decoded_blocks = 0, decoded_insns = 0, translated_blocks = 0, fallbacks = 0;
#if PS5_ENABLE_BBCPU
        if (use_bbcpu) {
          bbcpu_get_live_stats(&threads, &decoded_blocks, &decoded_insns, &translated_blocks, &fallbacks);
        }
#endif
        (void)fallbacks;
        const auto dcbs = hle.agc.dcb_submissions();
        const auto flips = hle.video_out.flip_count();
        const auto submits = metal_ctx.metal_submits.load(std::memory_order_relaxed);
        const auto errors = metal_ctx.metal_errors.load(std::memory_order_relaxed);
        const char* cur_phase = progress_phase.load(std::memory_order_acquire);
        static std::uint32_t s_tb_dump_mask = 0U;
        static bool s_prompt_snap_taken = false;
        static bool s_prompt_delta_dumped = false;
        static std::int64_t s_prompt_snap_ms = 0;
        static std::unordered_map<std::uint64_t, std::size_t> s_prompt_snap;
        const std::uint32_t p_flip = ps5_hle_prompt_active_flip();
        if (p_flip != 0U && !s_prompt_snap_taken) {
          s_prompt_snap_taken = true;
          s_prompt_snap_ms = elapsed_ms;
          for (const auto& c : cpu.nid_calls()) s_prompt_snap[c.nid] = c.calls;
        }
        auto dump_prompt_nid_delta = [&](const char* reason) {
          if (!s_prompt_snap_taken || s_prompt_delta_dumped) return;
          s_prompt_delta_dumped = true;
          const auto calls = cpu.nid_calls();
          std::vector<std::pair<std::size_t, std::size_t>> dvec;
          for (std::size_t i = 0; i < calls.size(); ++i) {
            const std::size_t prev = s_prompt_snap.contains(calls[i].nid) ? s_prompt_snap[calls[i].nid] : 0U;
            if (calls[i].calls > prev) dvec.emplace_back(i, calls[i].calls - prev);
          }
          std::sort(dvec.begin(), dvec.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
          if (FILE* pf = std::fopen("/tmp/wolv-prompt-nid-delta.txt", "wb")) {
            std::fprintf(pf, "reason=%s prompt_flip=%u cur_flip=%llu active_nids=%zu\n",
                         reason, p_flip, static_cast<unsigned long long>(flips), dvec.size());
            for (const auto& [i, delta] : dvec) {
              const auto& c = calls[i];
              std::fprintf(pf, "%s\t0x%016llx\t%s\tdelta=%zu\ttotal=%zu\t[%s]\n",
                           c.library_name.c_str(), static_cast<unsigned long long>(c.nid),
                           c.raw_symbol.c_str(), delta, c.calls,
                           c.handled_by_hle ? "HLE" : "TRACE-STUB");
            }
            std::fclose(pf);
          }
          std::fprintf(stderr, "[prompt-nid-delta] reason=%s prompt_flip=%u cur_flip=%llu active_nids=%zu -> /tmp/wolv-prompt-nid-delta.txt\n",
                       reason, p_flip, static_cast<unsigned long long>(flips), dvec.size());
        };
        if (flips != last_flips) {
          last_flips = flips;
          last_flip_ms = elapsed_ms;
          s_tb_dump_mask = 0U;
        }
        if (s_prompt_snap_taken && !s_prompt_delta_dumped && (elapsed_ms - s_prompt_snap_ms) >= 5000LL &&
            (elapsed_ms - last_flip_ms) < 2000LL) {
          dump_prompt_nid_delta("clean+5s");
        }
        // gemini 32u/32v (Claude Round 99/100/101): at +5s and +10s of flip freeze, dump flip thread, label census, CB counts, and prompt NID delta.
        if (flips > 0ULL && (elapsed_ms - last_flip_ms) >= 5000LL && (s_tb_dump_mask & 1U) == 0U) {
          s_tb_dump_mask |= 1U;
          ps5_hle_dump_last_flip_thread(elapsed_ms - last_flip_ms, flips);
          ps5_gpu_dump_label_census("typeb+5s", static_cast<std::uint32_t>(flips));
          dump_prompt_nid_delta("typeb+5s");
        }
        if (flips > 0ULL && (elapsed_ms - last_flip_ms) >= 10000LL && (s_tb_dump_mask & 2U) == 0U) {
          s_tb_dump_mask |= 2U;
          ps5_hle_dump_last_flip_thread(elapsed_ms - last_flip_ms, flips);
          ps5_gpu_dump_label_census("typeb+10s", static_cast<std::uint32_t>(flips));
        }
        // R300 (PS5_FLIP_PC_SAMPLE=1): sample the stuck flip thread's guest PC/regs at +6 s and +20 s of a freeze, then look up
        // the GPU label/EOP/release_mem writes near each pointer register.
        if (flips > 0ULL && (elapsed_ms - last_flip_ms) >= 6000LL && (s_tb_dump_mask & 0x100U) == 0U) {
          s_tb_dump_mask |= 0x100U;
          std::uint64_t r300a[16] = {};
          const int r300n = ps5_r300_flip_pc_sample(ps5_hle_last_flip_host_tid(), "freeze+6s", r300a, 16);
          if (r300n > 0) ps5_gpu_r300_label_report(r300a, r300n, "freeze+6s");
        }
        if (flips > 0ULL && (elapsed_ms - last_flip_ms) >= 20000LL && (s_tb_dump_mask & 0x200U) == 0U) {
          s_tb_dump_mask |= 0x200U;
          std::uint64_t r300a[16] = {};
          const int r300n = ps5_r300_flip_pc_sample(ps5_hle_last_flip_host_tid(), "freeze+20s", r300a, 16);
          if (r300n > 0) ps5_gpu_r300_label_report(r300a, r300n, "freeze+20s");
          // R300b (same switch): snapshot every guest thread (BBCPU_SNAP lines) + the HLE stall tables (PS5_PEEK, sync
          // counters / per-thread last HLE call when PS5_SYNC_COUNTERS=1) so the thread that should release the flip
          // thread can be identified. Diagnostics only.
          if (const char* fe = std::getenv("PS5_FLIP_PC_SAMPLE"); fe != nullptr && fe[0] == '1') {
            std::fprintf(stderr, "[r300-allthreads] begin freeze+20s flips=%llu\n", static_cast<unsigned long long>(flips));
            std::fflush(stderr);
            cpu.dump_worker_snapshots();
            hle.dump_stall_diagnostics(stderr);
            if (cpu.r300_main_host_tid() != 0ULL) { std::uint64_t r300m[16] = {}; (void)ps5_r300_flip_pc_sample(cpu.r300_main_host_tid(), "main+20s", r300m, 16); }
            std::fprintf(stderr, "[r300-allthreads] end\n");
            std::fflush(stderr);
          }
        }
        // gemini r42-s3 (Claude Round 42 Step 3): during a flip freeze (>=10 s), log submit_flip
        // vs flip-done event rates every 5 s to distinguish stuck flip path vs guest waiting on X.
        if (flips > 0ULL && (elapsed_ms - last_flip_ms) >= 10000LL) {
          static std::int64_t s_last_ff_ms = 0;
          static std::uint64_t s_last_sub = 0, s_last_rej = 0, s_last_done = 0;
          if (s_last_ff_ms == 0 || (elapsed_ms - s_last_ff_ms) >= 5000LL) {
            const std::uint64_t cur_sub = ps5_vo_submit_flip_calls.load(std::memory_order_relaxed);
            const std::uint64_t cur_rej = ps5_vo_submit_flip_rejects.load(std::memory_order_relaxed);
            const std::uint64_t cur_done = ps5_vo_flip_done_events.load(std::memory_order_relaxed);
            const double dt = (s_last_ff_ms == 0) ? 1.0 : std::max(0.001, (elapsed_ms - s_last_ff_ms) / 1000.0);
            if (s_last_ff_ms != 0) {
              std::fprintf(stderr,
                           "[flip-freeze] elapsed_ms=%lld stuck_flips=%llu frozen_ms=%lld submit_flips/s=%.1f rejects/s=%.1f flip_done/s=%.1f total_submit=%llu total_done=%llu dcbs=%llu\n",
                           static_cast<long long>(elapsed_ms), static_cast<unsigned long long>(flips),
                           static_cast<long long>(elapsed_ms - last_flip_ms),
                           (cur_sub - s_last_sub) / dt, (cur_rej - s_last_rej) / dt, (cur_done - s_last_done) / dt,
                           static_cast<unsigned long long>(cur_sub), static_cast<unsigned long long>(cur_done),
                           static_cast<unsigned long long>(dcbs));
            }
            s_last_ff_ms = elapsed_ms;
            s_last_sub = cur_sub;
            s_last_rej = cur_rej;
            s_last_done = cur_done;
          }
        }
        if (stop_on_stall && !took_snap && decoded_blocks >= 700000ULL &&
            (elapsed_ms - last_flip_ms) >= 3000LL) {
          took_snap = true;
          stall_snap_ms = elapsed_ms;
          for (const auto& c : cpu.nid_calls()) {
            snap_calls[c.nid] = c.calls;
          }
        }
        if (shared_progress != nullptr) {
          shared_progress->phase.store(cur_phase, std::memory_order_release);
          shared_progress->threads.store(threads, std::memory_order_relaxed);
          shared_progress->blocks_decoded.store(decoded_blocks, std::memory_order_relaxed);
          shared_progress->blocks_translated.store(translated_blocks, std::memory_order_relaxed);
          shared_progress->insns.store(decoded_insns, std::memory_order_relaxed);
          shared_progress->dcbs.store(dcbs, std::memory_order_relaxed);
          shared_progress->flips.store(flips, std::memory_order_relaxed);
          shared_progress->metal_submits.store(submits, std::memory_order_relaxed);
          shared_progress->metal_errors.store(errors, std::memory_order_relaxed);
        }
        if (emit_progress) {
          std::fprintf(stdout,
                       "[PROGRESS] phase=%s|elapsed_ms=%lld|threads=%llu|blocks_decoded=%llu|blocks_translated=%llu|insns=%llu|dcbs=%llu|flips=%llu|metal_submits=%llu|metal_errors=%llu\n",
                       cur_phase,
                       static_cast<long long>(elapsed_ms),
                       static_cast<unsigned long long>(threads),
                       static_cast<unsigned long long>(decoded_blocks),
                       static_cast<unsigned long long>(translated_blocks),
                       static_cast<unsigned long long>(decoded_insns),
                       static_cast<unsigned long long>(dcbs),
                       static_cast<unsigned long long>(flips),
                       static_cast<unsigned long long>(submits),
                       static_cast<unsigned long long>(errors));
        }
        for (int s = 0; s < 5 && !progress_stop.load(std::memory_order_acquire); ++s) {
          if (!stop_on_stall && stop_after_ms > 5000LL && !took_snap &&
              elapsed_ms >= stop_after_ms - 5000LL) {
            took_snap = true;
            for (const auto& c : cpu.nid_calls()) {
              snap_calls[c.nid] = c.calls;
            }
          }
          const bool stall_ready =
              (stop_on_stall && took_snap && (elapsed_ms - stall_snap_ms) >= 4000LL);
          const bool timed_stop =
              stall_ready || (stop_after_ms > 0LL && elapsed_ms >= stop_after_ms);
          if (!shutdown_triggered &&
              (timed_stop || (shared_progress != nullptr &&
                              shared_progress->stop_requested.load(std::memory_order_acquire)))) {
            shutdown_triggered = true;
            if (timed_stop) {
              const auto calls = cpu.nid_calls();
              std::vector<std::size_t> stub_idx;
              std::vector<std::pair<std::size_t, std::size_t>> delta_idx;
              for (std::size_t i = 0; i < calls.size(); ++i) {
                if (!calls[i].handled_by_hle) stub_idx.push_back(i);
                const std::size_t prev = snap_calls.contains(calls[i].nid) ? snap_calls[calls[i].nid] : 0U;
                if (calls[i].calls > prev) {
                  delta_idx.emplace_back(i, calls[i].calls - prev);
                }
              }
              std::sort(stub_idx.begin(), stub_idx.end(), [&](std::size_t a, std::size_t b) {
                return calls[a].calls > calls[b].calls;
              });
              std::sort(delta_idx.begin(), delta_idx.end(), [](const auto& a, const auto& b) {
                return a.second > b.second;
              });
              if (FILE* sf = std::fopen("/tmp/wolv-trace-stubs.txt", "wb")) {
                std::fprintf(sf, "total_nids=%zu trace_stubs=%zu\n", calls.size(), stub_idx.size());
                for (std::size_t i : stub_idx) {
                  const auto& c = calls[i];
                  std::fprintf(sf, "%s\t0x%016llx\t%s\tcalls=%zu\tcaller=m%zu:0x%llx\trdi=0x%llx\trsi=0x%llx\n",
                               c.library_name.c_str(), static_cast<unsigned long long>(c.nid),
                               c.raw_symbol.c_str(), c.calls, c.first_caller_mod,
                               static_cast<unsigned long long>(c.first_caller_rel),
                               static_cast<unsigned long long>(c.first_rdi),
                               static_cast<unsigned long long>(c.first_rsi));
                }
                std::fclose(sf);
              }
              if (FILE* df = std::fopen("/tmp/wolv-stall-delta.txt", "wb")) {
                std::fprintf(df, "active_nids_last_5s=%zu\n", delta_idx.size());
                for (const auto& [i, delta] : delta_idx) {
                  const auto& c = calls[i];
                  std::fprintf(df, "%s\t0x%016llx\t%s\tdelta=%zu\ttotal=%zu\t[%s]\tfirst=m%zu:0x%llx\tlast=m%zu:0x%llx\n",
                               c.library_name.c_str(), static_cast<unsigned long long>(c.nid),
                               c.raw_symbol.c_str(), delta, c.calls,
                               c.handled_by_hle ? "HLE" : "TRACE-STUB", c.first_caller_mod,
                               static_cast<unsigned long long>(c.first_caller_rel),
                               c.last_caller_mod,
                               static_cast<unsigned long long>(c.last_caller_rel));
                }
                std::fclose(df);
              }
              if (FILE* bf = std::fopen("/tmp/wolv-blocked.txt", "wb")) {
                hle.dump_stall_diagnostics(bf);
                std::fclose(bf);
              }
              cpu.dump_worker_snapshots();
              _exit(0);
            }
            hle.request_shutdown();
#if PS5_ENABLE_BBCPU
            if (use_bbcpu) {
              bbcpu_set_stop(1);
            }
#endif
          }
          usleep(50000U);
        }
      }
    });
  }
  struct ProgressGuard {
    std::atomic<bool>& stop;
    std::thread& t;
    ~ProgressGuard() {
      stop.store(true, std::memory_order_release);
      if (t.joinable()) t.join();
    }
  } progress_guard{progress_stop, progress_thread};
  std::unordered_map<std::uint64_t, std::uint64_t> prx_exports;
  ps5::hle_os::ModuleExports libc_exports;
  bool has_libc = false;
  std::uint64_t libc_init_vaddr = 0;

  if (const auto libc = ps5::loader::load_self_or_elf64_file(libc_path, true); libc.has_value()) {
    const auto libc_stats = cpu.load_module("libc.prx", *libc, hle, {}, &libc_exports);
    if (!libc_stats.has_value()) {
      std::fprintf(stderr, "[%s] load_module(libc.prx) failed (%u)\n",
                   backend, static_cast<unsigned>(libc_stats.error()));
      return 1;
    }
    prx_exports = libc_exports;
    has_libc = true;
    libc_init_vaddr = libc->init_vaddr;
    std::fprintf(stdout,
                 "[%s] Linked libc.prx: base=0x%llx size=0x%zx rel=%zu hle=%zu trace=%zu data=%zu exports=%zu\n", backend,
                 static_cast<unsigned long long>(libc_stats->arena_base),
                 libc_stats->arena_size,
                 libc_stats->relative_relocs,
                 libc_stats->hle_stubs_bound,
                 libc_stats->trace_stubs_bound,
                 libc_stats->data_stubs_bound,
                 prx_exports.size());
  }

  struct LoadedPrxInit {
    std::string name;
    std::size_t mod_idx = 0;
    std::uint64_t init_vaddr = 0;
  };
  std::vector<LoadedPrxInit> prx_inits;
  std::unordered_set<std::string> visited_prxs{"libc.prx", "libc.sprx"};

  auto load_needed_prxs = [&](auto& self, const std::vector<std::string>& needed) -> bool {
    for (const auto& lib_name : needed) {
      if (lib_name.empty() || visited_prxs.contains(lib_name)) {
        continue;
      }
      visited_prxs.insert(lib_name);
      if (lib_name.rfind("libSce", 0) == 0 || lib_name == "libkernel.prx" ||
          lib_name == "libkernel.sprx") {
        continue;
      }
      std::string found_path;
      for (const std::string& candidate : {dir + "/" + lib_name, dir + "/sce_module/" + lib_name}) {
        if (access(candidate.c_str(), F_OK) == 0) {
          found_path = candidate;
          break;
        }
      }
      if (found_path.empty()) {
        continue;
      }
      const auto prx = ps5::loader::load_self_or_elf64_file(found_path, true);
      if (!prx.has_value()) {
        std::fprintf(stderr, "[%s] Could not load PRX %s\n", backend, found_path.c_str());
        return false;
      }
      if (!self(self, prx->needed_libraries)) {
        return false;
      }
      const std::size_t mod_idx = cpu.module_count();
      std::unordered_map<std::uint64_t, std::uint64_t> exports;
      const auto linked = cpu.load_module(lib_name, *prx, hle, prx_exports, &exports);
      if (!linked.has_value()) {
        std::fprintf(stderr, "[%s] Could not link PRX %s (%u)\n",
                     backend, lib_name.c_str(), static_cast<unsigned>(linked.error()));
        return false;
      }
      prx_exports.insert(exports.begin(), exports.end());
      const auto export_count = exports.size();
      hle.register_module_exports("/app0" + found_path.substr(dir.size()), std::move(exports));
      if (prx->init_vaddr != 0ULL) {
        prx_inits.push_back(LoadedPrxInit{
            .name = lib_name,
            .mod_idx = mod_idx,
            .init_vaddr = prx->init_vaddr,
        });
      }
      std::fprintf(stdout,
                   "[%s] Linked %s: module=%zu base=0x%llx size=0x%zx rel=%zu prx=%zu hle=%zu trace=%zu exports=%zu\n",
                   backend, lib_name.c_str(), mod_idx,
                   static_cast<unsigned long long>(linked->arena_base),
                   linked->arena_size,
                   linked->relative_relocs,
                   linked->prx_resolved,
                   linked->hle_stubs_bound,
                   linked->trace_stubs_bound,
                   export_count);
    }
    return true;
  };
  if (!load_needed_prxs(load_needed_prxs, eboot->needed_libraries)) {
    return 1;
  }

  // The userspace AGC library builds the console's register tables and command
  // buffers. Its driver imports still cross the host device boundary.
  std::size_t agc_index = 0;
  std::uint64_t agc_init = 0;
  const bool needs_agc = std::any_of(eboot->resolved_imports.begin(), eboot->resolved_imports.end(),
      [](const auto& imp) { return imp.library_name == "libSceAgc"; });
  if (use_bbcpu && needs_agc && std::getenv("PS5_LOAD_FAKE_AGC") != nullptr) {
    for (const char* relative : {"/sce_module/libSceAgc.prx", "/fakelib/libSceAgc.sprx"}) {
      const std::string path = dir + relative;
      if (access(path.c_str(), F_OK) != 0) continue;
      const auto agc = ps5::loader::load_self_or_elf64_file(path, true);
      if (!agc) { std::fprintf(stderr, "Could not load %s\n", relative); return 1; }
      agc_index = cpu.module_count();
      std::unordered_map<std::uint64_t, std::uint64_t> exports;
      auto linked = cpu.load_module("libSceAgc", *agc, hle, prx_exports, &exports);
      if (!linked) { std::fprintf(stderr, "Could not link %s\n", relative); return 1; }
      prx_exports.insert(exports.begin(), exports.end());
      agc_init = agc->init_vaddr;
      std::fprintf(stdout, "[%s] Linked %s: module=%zu base=%#llx exports=%zu\n",
                   backend, relative, agc_index, linked->arena_base, exports.size());
      hle.register_module_exports(std::string("/app0") + relative, std::move(exports));
      break;
    }
  }
  // Publish libc after the application PRXs to preserve their existing guest handles.
  if (has_libc) hle.register_module_exports("/app0/sce_module/libc.prx", std::move(libc_exports));
  const auto eboot_mod_idx = cpu.module_count();
  ps5::hle_os::ModuleExports main_exports;
  const auto eboot_stats = cpu.load_module("eboot.bin", *eboot, hle, prx_exports, &main_exports);
  if (!eboot_stats.has_value()) {
    std::fprintf(stderr, "[%s] load_module(eboot.bin) failed (%u)\n",
                 backend, static_cast<unsigned>(eboot_stats.error()));
    return 1;
  }
  hle.register_module_exports("/app0/eboot.bin", std::move(main_exports));
  {  // iter21 (grokie): PS5_PEEK "E+<vaddr>" items resolve against this (diag only).
    char eb[32];
    std::snprintf(eb, sizeof(eb), "%#llx", static_cast<unsigned long long>(eboot_stats->arena_base));
    setenv("PS5_EBOOT_BASE", eb, 1);
  }
  std::fprintf(stdout,
               "[%s] Linked eboot.bin: base=0x%llx size=0x%zx rel=%zu prx=%zu hle=%zu trace=%zu data=%zu\n", backend,
               static_cast<unsigned long long>(eboot_stats->arena_base),
               eboot_stats->arena_size,
               eboot_stats->relative_relocs,
               eboot_stats->prx_resolved,
               eboot_stats->hle_stubs_bound,
               eboot_stats->trace_stubs_bound,
               eboot_stats->data_stubs_bound);

  // Allocate Orbis entry argument struct in dedicated guest region (not on C++ host stack).
  struct OrbisEntryArgs {
    std::uint64_t argc = 1ULL;
    std::uint64_t argv0 = 0;
    std::uint64_t argv_end = 0;
    std::uint64_t envp_end = 0;
    char exe_name[32] = "eboot.bin";
  };
  const auto arg_region = cpu.map_guest_region(0ULL, 4096U, 3);
  if (!arg_region.has_value()) {
    std::fprintf(stderr, "[%s] map_guest_region(entry_args) failed\n", backend);
    return 1;
  }
  auto* entry_args = reinterpret_cast<OrbisEntryArgs*>(*arg_region);
  *entry_args = OrbisEntryArgs{};
  entry_args->argv0 = reinterpret_cast<std::uint64_t>(entry_args->exe_name);
  const auto arg0_va = *arg_region;

  auto print_phase = [&](const char* label, std::size_t mod_idx, std::uint64_t vaddr,
                         std::uint64_t first_arg) {
    progress_phase.store(label, std::memory_order_release);
    if (shared_progress != nullptr) {
      shared_progress->phase.store(label, std::memory_order_release);
    }
    cpu.clear_nid_calls();
    std::fprintf(stdout, "  [%s] starting at module %zu + 0x%llx\n",
                 label, mod_idx, static_cast<unsigned long long>(vaddr));
    const auto res = cpu.call_module_vaddr(mod_idx, vaddr, first_arg, 0ULL);
    const auto& traps = cpu.trap_stats();
    if (!res && res.error() == ps5::cpu_x86::GuestExecutorError::DispatchBudgetExhausted) {
      const auto& f = cpu.last_fault();
      std::fprintf(stdout, "  [%s] dispatch budget exhausted, RIP=0x%llx (module %zu + 0x%llx)\n",
                   label, static_cast<unsigned long long>(f.rip), f.module_index,
                   static_cast<unsigned long long>(f.module_rel_rip));
    } else if (!res && res.error() != ps5::cpu_x86::GuestExecutorError::GuestFault) {
      std::fprintf(stdout, "  [%s] executor error %u\n", label, static_cast<unsigned>(res.error()));
    } else if (!res) {
      const auto& f = cpu.last_fault();
      std::fprintf(stdout,
                   "  [%s] fault sig=%d rip=0x%llx (mod=%zu rel=0x%llx caller=m%zu:0x%llx) addr=0x%llx "
                   "bytes=%02x %02x %02x %02x %02x %02x rax=0x%llx rbx=0x%llx rcx=0x%llx rdx=0x%llx "
                   "rdi=0x%llx rsi=0x%llx rbp=0x%llx rsp=0x%llx\n",
                   label,
                   f.signal,
                   static_cast<unsigned long long>(f.rip),
                   f.module_index,
                   static_cast<unsigned long long>(f.module_rel_rip),
                   f.caller_module_index,
                   static_cast<unsigned long long>(f.caller_module_rel_rip),
                   static_cast<unsigned long long>(f.fault_addr),
                   f.code_bytes[0], f.code_bytes[1], f.code_bytes[2],
                   f.code_bytes[3], f.code_bytes[4], f.code_bytes[5],
                   static_cast<unsigned long long>(f.rax),
                   static_cast<unsigned long long>(f.rbx),
                   static_cast<unsigned long long>(f.rcx),
                   static_cast<unsigned long long>(f.rdx),
                   static_cast<unsigned long long>(f.rdi),
                   static_cast<unsigned long long>(f.rsi),
                   static_cast<unsigned long long>(f.rbp),
                   static_cast<unsigned long long>(f.rsp));
    } else {
      std::fprintf(stdout, "  [%s] returned cleanly rax=0x%llx\n",
                   label, static_cast<unsigned long long>(*res));
    }
    std::fprintf(stdout,
                 "  [%s] traps: fs_tls=%llu sigill=%llu (rdseed=%llu clwb=%llu rdpid=%llu andn=%llu extrq=%llu)\n",
                 label,
                 static_cast<unsigned long long>(traps.fs_tls_traps),
                 static_cast<unsigned long long>(traps.zen2_sigill_traps),
                 static_cast<unsigned long long>(traps.rdseed_emulated),
                 static_cast<unsigned long long>(traps.clwb_emulated),
                 static_cast<unsigned long long>(traps.rdpid_emulated),
                 static_cast<unsigned long long>(traps.andn_emulated),
                 static_cast<unsigned long long>(traps.extrq_emulated));
    const auto& calls = cpu.nid_calls();
    std::fprintf(stdout, "  [%s] unique NIDs invoked: %zu\n", label, calls.size());
    const std::size_t max_print = std::min<std::size_t>(40U, calls.size());
    for (std::size_t i = 0; i < max_print; ++i) {
      const auto& c = calls[i];
      std::fprintf(stdout,
                   "    -> %s NID=0x%016llx (%s) calls=%zu caller=m%zu:0x%llx rdi=0x%llx rsi=0x%llx [%s]\n",
                   c.library_name.c_str(),
                   static_cast<unsigned long long>(c.nid),
                   c.raw_symbol.c_str(),
                   c.calls,
                   c.first_caller_mod,
                   static_cast<unsigned long long>(c.first_caller_rel),
                   static_cast<unsigned long long>(c.first_rdi),
                   static_cast<unsigned long long>(c.first_rsi),
                   c.handled_by_hle ? "HLE" : "TRACE-STUB");
    }
    if (std::strcmp(label, "eboot e_entry") == 0) {
      std::vector<std::size_t> stub_idx;
      for (std::size_t i = 0; i < calls.size(); ++i) {
        if (!calls[i].handled_by_hle) stub_idx.push_back(i);
      }
      std::sort(stub_idx.begin(), stub_idx.end(), [&](std::size_t a, std::size_t b) {
        return calls[a].calls > calls[b].calls;
      });
      if (FILE* sf = std::fopen("/tmp/wolv-trace-stubs.txt", "wb")) {
        std::fprintf(sf, "total_nids=%zu trace_stubs=%zu\n", calls.size(), stub_idx.size());
        for (std::size_t i : stub_idx) {
          const auto& c = calls[i];
          std::fprintf(sf, "%s\t0x%016llx\t%s\tcalls=%zu\tcaller=m%zu:0x%llx\trdi=0x%llx\trsi=0x%llx\n",
                       c.library_name.c_str(),
                       static_cast<unsigned long long>(c.nid),
                       c.raw_symbol.c_str(),
                       c.calls,
                       c.first_caller_mod,
                       static_cast<unsigned long long>(c.first_caller_rel),
                       static_cast<unsigned long long>(c.first_rdi),
                       static_cast<unsigned long long>(c.first_rsi));
        }
        std::fclose(sf);
      }
    }
    return res.has_value();
  };

  if (has_libc && libc_init_vaddr != 0ULL) {
    if (!print_phase("libc DT_INIT", 0U, libc_init_vaddr, 0) && use_bbcpu) {
      return 1;
    }
  }
  for (const auto& prx_init : prx_inits) {
    const std::string label = prx_init.name + " DT_INIT";
    if (!print_phase(label.c_str(), prx_init.mod_idx, prx_init.init_vaddr, 0) && use_bbcpu) {
      return 1;
    }
  }
  if (agc_init && !print_phase("AGC DT_INIT", agc_index, agc_init, 0)) return 1;
  // The executable CRT invokes its own constructors from e_entry.
  if (!use_bbcpu) {
    const char* to_env = std::getenv("PS5_TIMEOUT_SECONDS");
    const unsigned timeout_s = to_env != nullptr ? static_cast<unsigned>(std::strtoul(to_env, nullptr, 10)) : 5U;
    cpu.set_timeout_seconds(timeout_s);
    cpu.set_live_trace(true);
  } else {
    cpu.set_live_trace(std::getenv("PS5_TRACE_NIDS") != nullptr);
  }
  const bool ok = print_phase("eboot e_entry", eboot_mod_idx, eboot->entry, arg0_va);
  const auto tel = metal_ctx.renderer != nullptr ? metal_ctx.renderer->telemetry() : ps5::gpu_metal::GpuTelemetry{};
  std::fprintf(stdout,
               "[%s] Video/Metal summary: dcbs=%llu flips=%llu metal_submits=%llu metal_errors=%llu pso_tr=%llu pso_fb=%llu rts=%llu draws=%llu dispatches=%llu presents=%llu cmdbufs=%llu\n",
               backend,
               static_cast<unsigned long long>(hle.agc.dcb_submissions()),
               static_cast<unsigned long long>(hle.video_out.flip_count()),
               static_cast<unsigned long long>(metal_ctx.metal_submits.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(metal_ctx.metal_errors.load(std::memory_order_relaxed)),
               static_cast<unsigned long long>(tel.translated_pipelines),
               static_cast<unsigned long long>(tel.fallback_pipelines),
               static_cast<unsigned long long>(tel.render_targets),
               static_cast<unsigned long long>(tel.draws_executed),
               static_cast<unsigned long long>(tel.dispatches_seen),
               static_cast<unsigned long long>(tel.video_out_presents),
               static_cast<unsigned long long>(tel.command_buffers_committed));
  return ok || !use_bbcpu ? 0 : 1;
}

int run_game_flat(const char* game_dir, bool use_bbcpu, std::uint64_t dispatch_budget) noexcept {
  return run_game_flat_impl(game_dir, use_bbcpu, dispatch_budget, nullptr);
}

}  // namespace

int run_game_flat_ex(const char* game_dir, bool use_bbcpu, std::uint64_t dispatch_budget,
                     const BundledRunOptions* options) noexcept {
  return run_game_flat_impl(game_dir, use_bbcpu, dispatch_budget, options);
}

int main(int argc, const char* argv[]) {
  if (argc == 2 && std::strcmp(argv[1], "--native-backend") == 0) {
#if PS5_ENABLE_BBCPU
    std::puts("arm64-bbcpu");
    return 0;
#else
    std::puts("unavailable");
    return 1;
#endif
  }
  @autoreleasepool {
    NSURL* game = bundled_game_directory();
    if (argc == 2 && std::strcmp(argv[1], "--bundled-run") == 0) {
      if (!game) { std::fprintf(stderr, "No game bundle found\n"); return 1; }
      const char* budget_env = std::getenv("PS5_DISPATCH_BUDGET");
      const std::uint64_t budget = budget_env != nullptr ? std::strtoull(budget_env, nullptr, 10) : 0ULL;
      return run_game_flat(game.fileSystemRepresentation, true, budget);
    }
    if (game && (argc == 1 || (argc == 2 && std::strncmp(argv[1], "-psn_", 5) == 0)))
      return launch_bundled_game();
  }
  if (argc >= 3 && std::strcmp(argv[1], "--inspect") == 0) {
    const std::uint64_t dv = (argc >= 5) ? std::strtoull(argv[3], nullptr, 16) : 0ULL;
    const std::size_t dl = (argc >= 5) ? static_cast<std::size_t>(std::strtoull(argv[4], nullptr, 0)) : 0U;
    return inspect_binary(argv[2], dv, dl);
  }
  if (argc >= 3 && std::strcmp(argv[1], "--trace-entry") == 0) {
    const std::uint64_t steps = (argc >= 4) ? std::strtoull(argv[3], nullptr, 10) : 200000ULL;
    return trace_game_entry(argv[2], steps);
  }
  if (argc >= 3 && std::strcmp(argv[1], "--rosetta-run") == 0) {
    return run_game_flat(argv[2], false, 0);
  }
  if (argc >= 3 && std::strcmp(argv[1], "--arm64-run") == 0) {
    const std::uint64_t budget = argc >= 4 ? std::strtoull(argv[3], nullptr, 10) : 3'000'000;
    return run_game_flat(argv[2], true, budget);
  }
  @autoreleasepool {
    NSApplication* app = [NSApplication sharedApplication];
    [app setActivationPolicy:NSApplicationActivationPolicyRegular];
    AppController* controller = [[AppController alloc] init];
    app.delegate = controller;
    [app run];
  }
  return 0;
}
