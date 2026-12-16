// Host services required by the bbcpu runtime.
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>

uint64_t bb_image_base;

void *runtime_low_map(size_t size, int protection) {
    void *mapping = mmap(NULL, size, protection, MAP_PRIVATE | MAP_ANON, -1, 0);
    return mapping == MAP_FAILED ? NULL : mapping;
}
