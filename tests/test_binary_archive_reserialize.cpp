#include "ps5/gpu_metal/metal_backend.hpp"

#include <cstdio>

int main(int argc, char** argv) {
  const char* existing_path = (argc > 1 && argv[1] != nullptr && argv[1][0] != '\0') ? argv[1] : nullptr;
  const auto res = ps5::gpu_metal::run_headless_binary_archive_reserialize_test(existing_path);
  if (!res.has_value()) {
    std::fprintf(stdout, "FAIL: MTLBinaryArchive re-serialize test (error code %u)\n",
                 static_cast<unsigned>(res.error()));
    return 1;
  }
  if (existing_path != nullptr) {
    std::fprintf(stdout, "PASS: Round 272 existing MTLBinaryArchive re-serialize test (%s)\n", existing_path);
  } else {
    std::fprintf(stdout, "PASS: Round 267 MTLBinaryArchive re-serialize test (P1 and P2 survived)\n");
  }
  return 0;
}
