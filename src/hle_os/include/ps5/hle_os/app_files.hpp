#pragma once

#include <cstdint>
#include <vector>

namespace ps5::hle_os {

// The dump is mounted read-only at /app0. Guest descriptors never alias host
// descriptors, including the three standard streams.
class AppFiles {
 public:
  AppFiles() = default;
  ~AppFiles();
  AppFiles(const AppFiles&) = delete;
  AppFiles& operator=(const AppFiles&) = delete;

  bool mount(const char* directory) noexcept;
  // grokie iter20: writable host directory behind /savedata0 (sceSaveDataMount3). Lazily
  // created at $PS5_SAVEDATA_DIR or $HOME/my-ps5-emu-savedata/default.
  bool mount_savedata(const char* directory) noexcept;
  bool ensure_savedata() noexcept;
  int open(const char* path, unsigned flags) noexcept;
  int native_fd(std::uint64_t descriptor) const noexcept;
  int close(std::uint64_t descriptor) noexcept;

 private:
  int root_ = -1;
  int savedata_root_ = -1;
  int open_savedata(const char* rel, unsigned flags) noexcept;
  int track(int fd) noexcept;
  std::vector<int> files_;
};

}  // namespace ps5::hle_os
