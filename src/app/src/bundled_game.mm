#import "bundled_game.hpp"
#import <QuartzCore/CAMetalLayer.h>

#include "ps5/gpu_metal/metal_backend.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

extern "C" void ps5_hle_set_kbd_pad_state(std::uint32_t buttons, std::uint8_t lx, std::uint8_t ly,
                                          std::uint8_t l2, std::uint8_t r2,
                                          const char* key_label, bool pressed) noexcept;

namespace {
// gemini 32v (Claude Round 101): general macOS keyboard -> DualSense pad mapper (all titles).
struct KbdPadMapper {
  enum class Action : std::uint8_t {
    Cross, Circle, Square, Triangle,
    DpadUp, DpadRight, DpadDown, DpadLeft,
    LsUp, LsDown, LsLeft, LsRight,
    L1, R1, L2, R2, Options
  };
  std::unordered_map<std::uint16_t, std::pair<Action, std::string>> code_to_action;
  std::unordered_set<std::uint16_t> held;

  static int parse_key_name(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (s == "enter" || s == "return") return 36;
    if (s == "kp_enter" || s == "keypad_enter") return 76;
    if (s == "esc" || s == "escape") return 53;
    if (s == "tab") return 48;
    if (s == "space") return 49;
    if (s == "up") return 126;
    if (s == "down") return 125;
    if (s == "left") return 123;
    if (s == "right") return 124;
    if (s == "a") return 0;   if (s == "s") return 1;   if (s == "d") return 2;   if (s == "f") return 3;
    if (s == "h") return 4;   if (s == "g") return 5;   if (s == "z") return 6;   if (s == "x") return 7;
    if (s == "c") return 8;   if (s == "v") return 9;   if (s == "b") return 11;  if (s == "q") return 12;
    if (s == "w") return 13;  if (s == "e") return 14;  if (s == "r") return 15;  if (s == "y") return 16;
    if (s == "t") return 17;  if (s == "o") return 31;  if (s == "u") return 32;  if (s == "i") return 34;
    if (s == "p") return 35;  if (s == "l") return 37;  if (s == "j") return 38;  if (s == "k") return 40;
    if (s == "n") return 45;  if (s == "m") return 46;
    return -1;
  }
  static bool parse_action(std::string s, Action& out) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (s == "cross" || s == "x") { out = Action::Cross; return true; }
    if (s == "circle" || s == "o") { out = Action::Circle; return true; }
    if (s == "square") { out = Action::Square; return true; }
    if (s == "triangle") { out = Action::Triangle; return true; }
    if (s == "up" || s == "dpad_up") { out = Action::DpadUp; return true; }
    if (s == "right" || s == "dpad_right") { out = Action::DpadRight; return true; }
    if (s == "down" || s == "dpad_down") { out = Action::DpadDown; return true; }
    if (s == "left" || s == "dpad_left") { out = Action::DpadLeft; return true; }
    if (s == "ls_up") { out = Action::LsUp; return true; }
    if (s == "ls_down") { out = Action::LsDown; return true; }
    if (s == "ls_left") { out = Action::LsLeft; return true; }
    if (s == "ls_right") { out = Action::LsRight; return true; }
    if (s == "l1") { out = Action::L1; return true; }
    if (s == "r1") { out = Action::R1; return true; }
    if (s == "l2") { out = Action::L2; return true; }
    if (s == "r2") { out = Action::R2; return true; }
    if (s == "options" || s == "start") { out = Action::Options; return true; }
    return false;
  }
  void apply_overrides(const std::string& spec) {
    std::size_t pos = 0;
    while (pos < spec.size()) {
      std::size_t sep = spec.find_first_of(",;\n", pos);
      if (sep == std::string::npos) sep = spec.size();
      std::string tok = spec.substr(pos, sep - pos);
      pos = sep + 1;
      const auto eq = tok.find('=');
      if (eq == std::string::npos) continue;
      std::string act_s = tok.substr(0, eq), key_s = tok.substr(eq + 1);
      auto trim = [](std::string& v) {
        while (!v.empty() && std::isspace(static_cast<unsigned char>(v.front()))) v.erase(v.begin());
        while (!v.empty() && std::isspace(static_cast<unsigned char>(v.back()))) v.pop_back();
      };
      trim(act_s); trim(key_s);
      Action a{};
      const int kc = parse_key_name(key_s);
      if (kc >= 0 && parse_action(act_s, a)) {
        code_to_action[static_cast<std::uint16_t>(kc)] = {a, key_s + "(" + act_s + ")"};
      }
    }
  }
  KbdPadMapper() {
    // Default layout (Round 101): Enter/K=Cross, Esc/L=Circle, J=Square, I=Triangle, Arrows=D-pad,
    // WASD=LStick, Q/E=L1/R1, Z/C=L2/R2, Tab=Options.
    code_to_action[36]  = {Action::Cross, "Enter(Cross)"};
    code_to_action[76]  = {Action::Cross, "KpEnter(Cross)"};
    code_to_action[40]  = {Action::Cross, "K(Cross)"};
    code_to_action[53]  = {Action::Circle, "Esc(Circle)"};
    code_to_action[37]  = {Action::Circle, "L(Circle)"};
    code_to_action[38]  = {Action::Square, "J(Square)"};
    code_to_action[34]  = {Action::Triangle, "I(Triangle)"};
    code_to_action[126] = {Action::DpadUp, "Up(DpadUp)"};
    code_to_action[124] = {Action::DpadRight, "Right(DpadRight)"};
    code_to_action[125] = {Action::DpadDown, "Down(DpadDown)"};
    code_to_action[123] = {Action::DpadLeft, "Left(DpadLeft)"};
    code_to_action[13]  = {Action::LsUp, "W(LsUp)"};
    code_to_action[1]   = {Action::LsDown, "S(LsDown)"};
    code_to_action[0]   = {Action::LsLeft, "A(LsLeft)"};
    code_to_action[2]   = {Action::LsRight, "D(LsRight)"};
    code_to_action[12]  = {Action::L1, "Q(L1)"};
    code_to_action[14]  = {Action::R1, "E(R1)"};
    code_to_action[6]   = {Action::L2, "Z(L2)"};
    code_to_action[8]   = {Action::R2, "C(R2)"};
    code_to_action[48]  = {Action::Options, "Tab(Options)"};
    if (const char* kf = std::getenv("PS5_KEYMAP_FILE"); kf != nullptr && *kf != '\0') {
      std::ifstream in(kf);
      if (in) {
        std::string all((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        apply_overrides(all);
      }
    }
    if (const char* km = std::getenv("PS5_KEYMAP"); km != nullptr && *km != '\0') {
      apply_overrides(km);
    }
  }
  void push_state(const char* label, bool pressed) {
    std::uint32_t btns = 0U;
    int sx = 0, sy = 0;
    std::uint8_t l2 = 0U, r2 = 0U;
    for (std::uint16_t kc : held) {
      const auto it = code_to_action.find(kc);
      if (it == code_to_action.end()) continue;
      switch (it->second.first) {
        case Action::Cross:     btns |= 0x4000U; break;
        case Action::Circle:    btns |= 0x2000U; break;
        case Action::Square:    btns |= 0x8000U; break;
        case Action::Triangle:  btns |= 0x1000U; break;
        case Action::DpadUp:    btns |= 0x0010U; break;
        case Action::DpadRight: btns |= 0x0020U; break;
        case Action::DpadDown:  btns |= 0x0040U; break;
        case Action::DpadLeft:  btns |= 0x0080U; break;
        case Action::L1:        btns |= 0x0400U; break;
        case Action::R1:        btns |= 0x0800U; break;
        case Action::L2:        btns |= 0x0100U; l2 = 255U; break;
        case Action::R2:        btns |= 0x0200U; r2 = 255U; break;
        case Action::Options:   btns |= 0x0008U; break;
        case Action::LsUp:      sy -= 1; break;
        case Action::LsDown:    sy += 1; break;
        case Action::LsLeft:    sx -= 1; break;
        case Action::LsRight:   sx += 1; break;
      }
    }
    const std::uint8_t lx = (sx < 0) ? 0U : ((sx > 0) ? 255U : 0x80U);
    const std::uint8_t ly = (sy < 0) ? 0U : ((sy > 0) ? 255U : 0x80U);
    ps5_hle_set_kbd_pad_state(btns, lx, ly, l2, r2, label, pressed);
  }
  bool handle_event(std::uint16_t kc, bool down, bool is_repeat) {
    const auto it = code_to_action.find(kc);
    if (it == code_to_action.end()) return false;
    if (down) {
      const bool newly = held.insert(kc).second;
      if (newly && !is_repeat) push_state(it->second.second.c_str(), true);
    } else {
      if (held.erase(kc) > 0U) push_state(it->second.second.c_str(), false);
    }
    return true;
  }
  void clear_all() {
    if (!held.empty()) {
      held.clear();
      push_state(nullptr, false);
    }
  }
};
KbdPadMapper& kbd_pad_mapper() {
  static KbdPadMapper m;
  return m;
}
}  // namespace

NSURL* bundled_game_directory() {
  NSBundle* bundle = NSBundle.mainBundle;
  if (![[bundle objectForInfoDictionaryKey:@"PS5GameBundle"] isEqual:@YES]) return nil;
  return [bundle.resourceURL URLByAppendingPathComponent:@"Game" isDirectory:YES];
}

@interface BundledMetalView : NSView
@property(nonatomic, assign) ps5::gpu_metal::TriangleRenderer* renderer;
@property(nonatomic, assign) std::mutex* rendererMutex;
- (void)syncDrawableSize;
@end

@implementation BundledMetalView

- (instancetype)initWithFrame:(NSRect)frameRect {
  self = [super initWithFrame:frameRect];
  if (self != nil) {
    self.wantsLayer = YES;
  }
  return self;
}

- (CALayer*)makeBackingLayer {
  CAMetalLayer* layer = [CAMetalLayer layer];
  layer.backgroundColor = [NSColor colorWithRed:0.06 green:0.06 blue:0.08 alpha:1.0].CGColor;
  return layer;
}

- (void)syncDrawableSize {
  if (self.renderer == nullptr) return;
  const CGSize backing = [self convertSizeToBacking:self.bounds.size];
  if (backing.width <= 0.0 || backing.height <= 0.0) return;
  if (self.rendererMutex != nullptr) {
    std::lock_guard<std::mutex> lock(*self.rendererMutex);
    self.renderer->resize(static_cast<std::uint32_t>(backing.width),
                          static_cast<std::uint32_t>(backing.height));
  } else {
    self.renderer->resize(static_cast<std::uint32_t>(backing.width),
                          static_cast<std::uint32_t>(backing.height));
  }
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

@interface GameLauncher : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property(nonatomic, strong) NSWindow* window;
@property(nonatomic, strong) BundledMetalView* metalView;
@property(nonatomic, strong) NSTextField* status;
@property(nonatomic, strong) NSTextField* countersLabel;
@property(nonatomic, strong) NSTextField* healthLabel;
@property(nonatomic, strong) NSProgressIndicator* progressBar;
@property(nonatomic, strong) NSButton* logButton;
@property(nonatomic, strong) NSButton* stopButton;
@property(nonatomic, strong) NSURL* logURL;
@property(nonatomic, strong) NSTimer* pollTimer;
@property(nonatomic, strong) NSDate* launchDate;
@property(nonatomic, strong) NSDate* lastProgressDate;
@property(nonatomic, assign) unsigned long long lastLogSize;
@property(nonatomic, copy) NSString* lastSignature;
@property(nonatomic, copy) NSString* lastDetailLine;
@property(nonatomic, copy) NSString* metalDeviceLabel;
@property(nonatomic, assign) BOOL finished;
@property(nonatomic, assign) BOOL userStopped;
@end

@implementation GameLauncher {
  std::unique_ptr<ps5::gpu_metal::TriangleRenderer> _renderer;
  std::mutex _rendererMutex;
  BundledRunProgress _progress;
  std::thread _workerThread;
  std::atomic<bool> _workerDone;
}

- (void)applicationDidFinishLaunching:(NSNotification*)notification {
  (void)notification;
  NSBundle* bundle = NSBundle.mainBundle;
  NSString* rawName = [bundle objectForInfoDictionaryKey:@"CFBundleDisplayName"];
  NSString* name = rawName != nil ? rawName : @"PS5 Game";
  NSURL* gameDir = bundled_game_directory();

  constexpr CGFloat kViewportW = 1280.0;
  constexpr CGFloat kViewportH = 720.0;
  constexpr CGFloat kHudH = 116.0;

  const NSRect winRect = NSMakeRect(0, 0, kViewportW, kViewportH + kHudH);
  const NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                  NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
  self.window = [[NSWindow alloc] initWithContentRect:winRect
                                            styleMask:style
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
  self.window.title = name;
  self.window.minSize = NSMakeSize(720.0, 480.0);
  self.window.releasedWhenClosed = NO;
  self.window.delegate = self;

  NSView* content = self.window.contentView;

  // Native Metal display surface on top.
  self.metalView = [[BundledMetalView alloc] initWithFrame:NSMakeRect(0, kHudH, kViewportW, kViewportH)];
  self.metalView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
  [content addSubview:self.metalView];

  // Compact live progress / hang-detector HUD along the bottom.
  NSView* hud = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, kViewportW, kHudH)];
  hud.autoresizingMask = NSViewWidthSizable | NSViewMaxYMargin;
  [content addSubview:hud];

  self.status = [NSTextField labelWithString:@"Starting game runtime…"];
  self.status.font = [NSFont systemFontOfSize:13 weight:NSFontWeightSemibold];
  self.status.frame = NSMakeRect(16, 86, 460, 20);
  self.status.autoresizingMask = NSViewMaxXMargin | NSViewMinYMargin;
  [hud addSubview:self.status];

  self.progressBar = [[NSProgressIndicator alloc] initWithFrame:NSMakeRect(486, 88, 550, 16)];
  self.progressBar.style = NSProgressIndicatorStyleBar;
  self.progressBar.indeterminate = YES;
  self.progressBar.autoresizingMask = NSViewWidthSizable | NSViewMinYMargin;
  [self.progressBar startAnimation:nil];
  [hud addSubview:self.progressBar];

  self.logButton = [NSButton buttonWithTitle:@"Open run log" target:self action:@selector(showLog:)];
  self.logButton.frame = NSMakeRect(kViewportW - 224, 80, 118, 30);
  self.logButton.autoresizingMask = NSViewMinXMargin | NSViewMinYMargin;
  self.logButton.enabled = NO;
  [hud addSubview:self.logButton];

  self.stopButton = [NSButton buttonWithTitle:@"Stop" target:self action:@selector(stopGame:)];
  self.stopButton.frame = NSMakeRect(kViewportW - 100, 80, 84, 30);
  self.stopButton.autoresizingMask = NSViewMinXMargin | NSViewMinYMargin;
  self.stopButton.enabled = NO;
  [hud addSubview:self.stopButton];

  self.countersLabel = [NSTextField wrappingLabelWithString:
      @"Elapsed: 00:00.0 | Threads: 0 | JIT: 0 translated / 0 decoded blocks (0 insns)\n"
       "GPU: 0 DCBs | 0 flips | 0 Metal submits (0 errors)"];
  self.countersLabel.font = [NSFont monospacedSystemFontOfSize:11.5 weight:NSFontWeightRegular];
  self.countersLabel.frame = NSMakeRect(16, 38, kViewportW - 32, 38);
  self.countersLabel.autoresizingMask = NSViewWidthSizable | NSViewMinYMargin;
  [hud addSubview:self.countersLabel];

  self.healthLabel = [NSTextField labelWithString:@"Activity: Initializing…"];
  self.healthLabel.font = [NSFont systemFontOfSize:11.5 weight:NSFontWeightMedium];
  self.healthLabel.textColor = [NSColor secondaryLabelColor];
  self.healthLabel.lineBreakMode = NSLineBreakByTruncatingTail;
  self.healthLabel.frame = NSMakeRect(16, 12, kViewportW - 32, 20);
  self.healthLabel.autoresizingMask = NSViewWidthSizable | NSViewMaxYMargin;
  [hud addSubview:self.healthLabel];

  [self.window center];
  [self.window makeKeyAndOrderFront:nil];
  [NSApp activateIgnoringOtherApps:YES];
  __weak GameLauncher* weakSelfKbd = self;
  [NSEvent addLocalMonitorForEventsMatchingMask:(NSEventMaskKeyDown | NSEventMaskKeyUp)
                                        handler:^NSEvent*(NSEvent* ev) {
    GameLauncher* s = weakSelfKbd;
    if (s == nil || s.window == nil || !s.window.isKeyWindow) return ev;
    const NSEventModifierFlags mods = ev.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagControl);
    if (mods != 0) return ev;
    const bool isDown = (ev.type == NSEventTypeKeyDown);
    const bool isRep = isDown && ev.isARepeat;
    if (kbd_pad_mapper().handle_event(ev.keyCode, isDown, isRep)) {
      return nil;
    }
    return ev;
  }];

  if (!gameDir) {
    self.status.stringValue = @"No bundled game directory found.";
    [self.progressBar stopAnimation:nil];
    return;
  }

  // Create native CAMetalLayer renderer on the main thread.
  CAMetalLayer* metalLayer = (CAMetalLayer*)self.metalView.layer;
  if (auto rendererResult = ps5::gpu_metal::TriangleRenderer::create((__bridge void*)metalLayer);
      rendererResult.has_value()) {
    _renderer = std::move(*rendererResult);
    self.metalView.renderer = _renderer.get();
    self.metalView.rendererMutex = &_rendererMutex;
    [self.metalView syncDrawableSize];
    const auto dev = _renderer->device_name();
    self.metalDeviceLabel = [[NSString alloc] initWithBytes:dev.data()
                                                     length:dev.size()
                                                   encoding:NSUTF8StringEncoding];
  } else {
    self.metalDeviceLabel = @"headless fallback";
  }

  // Prepare per-run log file and redirect stdout/stderr into it.
  NSFileManager* fm = NSFileManager.defaultManager;
  NSURL* library = [fm URLsForDirectory:NSLibraryDirectory inDomains:NSUserDomainMask].firstObject;
  NSString* bundleId = bundle.bundleIdentifier != nil ? bundle.bundleIdentifier : @"com.myps5emu.game";
  NSURL* logs = [[library URLByAppendingPathComponent:@"Logs"] URLByAppendingPathComponent:bundleId];
  NSError* error = nil;
  if (![fm createDirectoryAtURL:logs withIntermediateDirectories:YES attributes:nil error:&error]) {
    self.status.stringValue = error.localizedDescription;
    [self.progressBar stopAnimation:nil];
    return;
  }
  self.logURL = [logs URLByAppendingPathComponent:[NSUUID.UUID.UUIDString stringByAppendingString:@".log"]];
  int logFd = open(self.logURL.fileSystemRepresentation, O_CREAT | O_WRONLY | O_TRUNC, 0644);
  if (logFd < 0) {
    self.status.stringValue = @"Could not create the run log.";
    [self.progressBar stopAnimation:nil];
    return;
  }
  dup2(logFd, STDOUT_FILENO);
  dup2(logFd, STDERR_FILENO);
  close(logFd);

  setenv("PS5_PROGRESS", "1", 0);

  self.logButton.enabled = YES;
  self.stopButton.enabled = YES;
  self.launchDate = [NSDate date];
  self.lastProgressDate = self.launchDate;
  self.lastLogSize = 0;
  self.lastSignature = @"";
  self.lastDetailLine = @"";
  self.finished = NO;
  self.userStopped = NO;
  _workerDone.store(false, std::memory_order_release);

  const char* budgetEnv = std::getenv("PS5_DISPATCH_BUDGET");
  const std::uint64_t dispatchBudget =
      budgetEnv != nullptr ? std::strtoull(budgetEnv, nullptr, 10) : 0ULL;
  std::string gamePath(gameDir.fileSystemRepresentation);

  __weak GameLauncher* weakLauncher = self;
  _workerThread = std::thread([self, weakLauncher, gamePath = std::move(gamePath), dispatchBudget]() {
    BundledRunOptions opts{};
    opts.external_renderer = _renderer.get();
    opts.external_renderer_mutex = &_rendererMutex;
    opts.progress = &_progress;
    const int exitCode = run_game_flat_ex(gamePath.c_str(), true, dispatchBudget, &opts);
    _workerDone.store(true, std::memory_order_release);
    dispatch_async(dispatch_get_main_queue(), ^{
      GameLauncher* launcher = weakLauncher;
      if (!launcher) return;
      launcher.finished = YES;
      [launcher pollProgress];
      [launcher.pollTimer invalidate];
      launcher.pollTimer = nil;
      [launcher.progressBar stopAnimation:nil];
      launcher.progressBar.indeterminate = NO;
      launcher.progressBar.minValue = 0;
      launcher.progressBar.maxValue = 1;
      launcher.progressBar.doubleValue = 1;
      launcher.stopButton.enabled = NO;
      if (launcher.userStopped) {
        launcher.status.stringValue = @"Game execution stopped by user.";
        launcher.healthLabel.textColor = [NSColor secondaryLabelColor];
      } else if (exitCode != 0) {
        launcher.status.stringValue = [NSString stringWithFormat:
            @"Game execution stopped with status %d. Open the run log for details.", exitCode];
        launcher.healthLabel.textColor = [NSColor systemOrangeColor];
      } else {
        launcher.status.stringValue = @"Game execution finished cleanly.";
        launcher.healthLabel.textColor = [NSColor systemGreenColor];
      }
    });
  });

  self.pollTimer = [NSTimer scheduledTimerWithTimeInterval:0.25
                                                    target:self
                                                  selector:@selector(pollProgress)
                                                  userInfo:nil
                                                   repeats:YES];
}

- (void)pollProgress {
  unsigned long long fileSize = self.lastLogSize;
  NSString* latestDetail = nil;
  if (self.logURL) {
    NSFileHandle* reader = [NSFileHandle fileHandleForReadingFromURL:self.logURL error:nil];
    if (reader) {
      fileSize = [reader seekToEndOfFile];
      unsigned long long readStart = fileSize > 16384 ? (fileSize - 16384) : 0;
      [reader seekToFileOffset:readStart];
      NSData* tailData = [reader readDataToEndOfFile];
      [reader closeFile];

      NSString* text = [[NSString alloc] initWithData:tailData encoding:NSUTF8StringEncoding];
      if (!text) text = [[NSString alloc] initWithData:tailData encoding:NSISOLatin1StringEncoding];
      if (text.length > 0) {
        NSArray<NSString*>* lines = [text componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]];
        for (NSInteger i = (NSInteger)lines.count - 1; i >= 0; --i) {
          NSString* line = [lines[(NSUInteger)i] stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
          if (line.length == 0 || [line hasPrefix:@"[PROGRESS] "]) continue;
          latestDetail = line;
          break;
        }
      }
    }
  }

  BOOL progressed = (fileSize != self.lastLogSize);
  self.lastLogSize = fileSize;
  if (latestDetail.length > 0) {
    self.lastDetailLine = latestDetail;
  }

  const char* rawPhase = _progress.phase.load(std::memory_order_acquire);
  NSString* phase = rawPhase != nullptr ? [NSString stringWithUTF8String:rawPhase] : @"Running";
  const unsigned long long threads = _progress.threads.load(std::memory_order_relaxed);
  const unsigned long long decoded = _progress.blocks_decoded.load(std::memory_order_relaxed);
  const unsigned long long translated = _progress.blocks_translated.load(std::memory_order_relaxed);
  const unsigned long long insns = _progress.insns.load(std::memory_order_relaxed);
  const unsigned long long dcbs = _progress.dcbs.load(std::memory_order_relaxed);
  const unsigned long long flips = _progress.flips.load(std::memory_order_relaxed);
  const unsigned long long metalSubmits = _progress.metal_submits.load(std::memory_order_relaxed);
  const unsigned long long metalErrors = _progress.metal_errors.load(std::memory_order_relaxed);

  NSString* sig = [NSString stringWithFormat:@"%@|%llu|%llu|%llu|%llu|%llu|%llu",
                   phase, threads, decoded, translated, dcbs, flips, metalSubmits];
  if (![sig isEqualToString:self.lastSignature]) {
    self.lastSignature = sig;
    progressed = YES;
  }

  NSTimeInterval elapsed = self.launchDate ? [[NSDate date] timeIntervalSinceDate:self.launchDate] : 0;
  int mins = (int)(elapsed / 60.0);
  double secs = elapsed - (mins * 60.0);

  static unsigned long long prevFlips = 0;
  static NSTimeInterval prevTime = 0;
  static double liveFps = 0.0;
  if (elapsed < prevTime || flips < prevFlips) {
    prevFlips = flips;
    prevTime = elapsed;
    liveFps = 0.0;
  } else if (elapsed - prevTime >= 0.45) {
    liveFps = (double)(flips - prevFlips) / (elapsed - prevTime);
    prevFlips = flips;
    prevTime = elapsed;
  }

  if (!self.finished && !self.userStopped) {
    self.status.stringValue = [NSString stringWithFormat:@"Phase: %@  (%.1f FPS)", phase, liveFps];
  }
  NSString* gpuName = self.metalDeviceLabel.length > 0 ? self.metalDeviceLabel : @"Metal";
  self.countersLabel.stringValue = [NSString stringWithFormat:
      @"Elapsed: %02d:%04.1f | FPS: %.1f | Threads: %llu | JIT: %llu / %llu blocks (%llu insns)\n"
       "GPU (%@): %llu DCBs | %llu flips | %llu Metal submits (%llu errors)",
      mins, secs, liveFps, threads, translated, decoded, insns, gpuName, dcbs, flips, metalSubmits, metalErrors];

  if (progressed) {
    self.lastProgressDate = [NSDate date];
  }

  if (!self.finished) {
    NSTimeInterval stalled = self.lastProgressDate ? [[NSDate date] timeIntervalSinceDate:self.lastProgressDate] : 0;
    NSString* safeDetail = self.lastDetailLine != nil ? self.lastDetailLine : @"";
    if (stalled >= 5.0) {
      self.healthLabel.textColor = [NSColor systemRedColor];
      self.healthLabel.stringValue = [NSString stringWithFormat:
          @"Possible hang (no progress for %.1fs)%@%@",
          stalled, safeDetail.length > 0 ? @" — Last: " : @"", safeDetail];
    } else {
      self.healthLabel.textColor = [NSColor systemGreenColor];
      self.healthLabel.stringValue = [NSString stringWithFormat:
          @"Activity: Running%@%@",
          safeDetail.length > 0 ? @" — " : @"", safeDetail];
    }
  }
}

- (void)showLog:(id)sender {
  (void)sender;
  if (self.logURL) {
    [NSWorkspace.sharedWorkspace openURL:self.logURL];
  }
}

- (void)stopGame:(id)sender {
  (void)sender;
  self.userStopped = YES;
  self.stopButton.enabled = NO;
  self.status.stringValue = @"Stopping game runtime…";
  _progress.stop_requested.store(true, std::memory_order_release);
}

- (void)windowDidResignKey:(NSNotification*)notification {
  (void)notification;
  kbd_pad_mapper().clear_all();
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)sender {
  (void)sender;
  return YES;
}

- (void)applicationWillTerminate:(NSNotification*)notification {
  (void)notification;
  [self.pollTimer invalidate];
  self.pollTimer = nil;
  _progress.stop_requested.store(true, std::memory_order_release);
  if (_workerThread.joinable()) {
    for (int i = 0; i < 15 && !_workerDone.load(std::memory_order_acquire); ++i) {
      usleep(50000U);
    }
    if (_workerDone.load(std::memory_order_acquire)) {
      _workerThread.join();
    } else {
      _workerThread.detach();
      _exit(0);
    }
  }
}

@end

int launch_bundled_game() {
  NSApplication* app = NSApplication.sharedApplication;
  [app setActivationPolicy:NSApplicationActivationPolicyRegular];
  __attribute__((objc_precise_lifetime)) GameLauncher* launcher = [GameLauncher new];
  app.delegate = launcher;
  [app run];
  return 0;
}
