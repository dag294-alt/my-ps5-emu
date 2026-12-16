#include "ps5/hle_os/app_files.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <cerrno>
#include <fcntl.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace ps5::hle_os {

AppFiles::~AppFiles() {
  for (int fd : files_) {
    if (fd >= 0) ::close(fd);
  }
  if (root_ >= 0) ::close(root_);
  if (savedata_root_ >= 0) ::close(savedata_root_);
}

bool AppFiles::mount(const char* directory) noexcept {
  if (root_ >= 0) return false;
  root_ = ::open(directory, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
  return root_ >= 0;
}

bool AppFiles::mount_savedata(const char* directory) noexcept {
  if (savedata_root_ >= 0) return true;
  std::string dir(directory);
  for (std::size_t i = 1; i <= dir.size(); ++i) {
    if (i == dir.size() || dir[i] == '/') {
      const std::string part = dir.substr(0, i);
      (void)::mkdir(part.c_str(), 0755);
    }
  }
  savedata_root_ = ::open(directory, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
  return savedata_root_ >= 0;
}

bool AppFiles::ensure_savedata() noexcept {
  if (savedata_root_ >= 0) return true;
  if (const char* env = std::getenv("PS5_SAVEDATA_DIR"); env != nullptr && env[0] != '\0')
    return mount_savedata(env);
  const char* home = std::getenv("HOME");
  if (home == nullptr || home[0] == '\0') return false;
  return mount_savedata((std::string(home) + "/my-ps5-emu-savedata/default").c_str());
}

int AppFiles::track(int fd) noexcept {
  auto free_slot = std::find(files_.begin(), files_.end(), -1);
  if (free_slot != files_.end()) {
    *free_slot = fd;
    return static_cast<int>(free_slot - files_.begin()) + 3;
  }
  files_.push_back(fd);
  return static_cast<int>(files_.size()) + 2;
}

int AppFiles::open_savedata(const char* rel, unsigned flags) noexcept {
  std::string_view suffix(rel);
  if (suffix.empty() || suffix.front() == '/' || suffix == ".." || suffix.starts_with("../") ||
      suffix.ends_with("/..") || suffix.find("/../") != suffix.npos) {
    errno = EACCES;
    return -1;
  }
  if (!ensure_savedata()) {
    errno = ENOENT;
    return -1;
  }
  // Orbis (FreeBSD) and Darwin agree on these bits: O_WRONLY 1, O_RDWR 2, O_APPEND 8,
  // O_CREAT 0x200, O_TRUNC 0x400, O_EXCL 0x800.
  const int host_flags = static_cast<int>(flags & (3U | 0x8U | 0x200U | 0x400U | 0x800U));
  const int fd = ::openat(savedata_root_, std::string(suffix).c_str(),
                          host_flags | O_CLOEXEC | O_NOFOLLOW_ANY, 0644);
  static std::atomic<std::uint32_t> s_sd_logs{0U};
  if (s_sd_logs.fetch_add(1U, std::memory_order_relaxed) < 32U) {
    std::fprintf(stderr, "[savedata-io] open rel=\"%s\" flags=%#x -> fd=%d errno=%d\n",
                 rel, flags, fd, fd < 0 ? errno : 0);
  }
  if (fd < 0) return -1;
  struct stat info{};
  if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
    ::close(fd);
    errno = EISDIR;
    return -1;
  }
  return track(fd);
}

int AppFiles::open(const char* path, unsigned flags) noexcept {
  std::string_view suffix(path);
  if (suffix.starts_with("/savedata0/")) {
    suffix.remove_prefix(11);
    return open_savedata(std::string(suffix).c_str(), flags);
  }
  if (root_ < 0 || !suffix.starts_with("/app0/")) {
    errno = ENOENT;
    return -1;
  }
  if (flags != 0) {
    errno = (flags & 3) ? EROFS : EINVAL;
    return -1;
  }
  suffix.remove_prefix(6);
  if (suffix.empty() || suffix.front() == '/' || suffix == ".." ||
      suffix.starts_with("../") || suffix.ends_with("/..") ||
      suffix.find("/../") != suffix.npos) {
    errno = EACCES;
    return -1;
  }
  const int fd = ::openat(root_, suffix.data(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW_ANY | O_NONBLOCK);
  if (fd < 0) return -1;
  struct stat info{};
  const bool has_stat = ::fstat(fd, &info) == 0;
  if (!has_stat || !S_ISREG(info.st_mode)) {
    const int error = has_stat ? EISDIR : errno;
    ::close(fd);
    errno = error;
    return -1;
  }
  return track(fd);
}

int AppFiles::native_fd(std::uint64_t descriptor) const noexcept {
  if (descriptor < 3 || descriptor - 3 >= files_.size() || files_[descriptor - 3] < 0) {
    errno = EBADF;
    return -1;
  }
  return files_[descriptor - 3];
}

int AppFiles::close(std::uint64_t descriptor) noexcept {
  const int fd = native_fd(descriptor);
  if (fd < 0) return -1;
  files_[descriptor - 3] = -1;
  return ::close(fd);
}

}  // namespace ps5::hle_os
