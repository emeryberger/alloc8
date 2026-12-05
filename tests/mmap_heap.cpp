// mmap_heap.cpp - a test allocator whose memory is NOT libSystem's.
//
// simple_heap wraps the system malloc, so a pointer it hands out is also a
// valid libSystem pointer: routing mistakes between "user allocator" and
// "libSystem" are invisible with it. This heap bump-allocates from one private
// mmap'd arena (size header before each block; free is a no-op), so handing
// one of its pointers to libSystem's free aborts with "pointer being freed was
// not allocated" -- which is what test_passthrough_apis checks never happens.
#include <alloc8/alloc8.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sys/mman.h>

namespace {

class MmapHeap {
  static constexpr size_t kArena = size_t{256} << 20;
  static constexpr size_t kHdr = 16;
  char* base_ = nullptr;
  std::atomic<size_t> next_{0};

  char* arena() {
    if (!base_) {
      void* m = mmap(nullptr, kArena, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
      base_ = (m == MAP_FAILED) ? nullptr : static_cast<char*>(m);
    }
    return base_;
  }

 public:
  void* memalign(size_t align, size_t sz) {
    char* a = arena();
    if (!a) return nullptr;
    if (align < kHdr) align = kHdr;
    size_t need = sz + kHdr + align;
    size_t off = next_.fetch_add((need + 15) & ~size_t{15});
    if (off + need > kArena) return nullptr;
    uintptr_t u = (reinterpret_cast<uintptr_t>(a) + off + kHdr + align - 1) & ~(uintptr_t)(align - 1);
    reinterpret_cast<size_t*>(u)[-1] = sz;
    return reinterpret_cast<void*>(u);
  }
  void* malloc(size_t sz) { return memalign(16, sz); }
  void free(void*) {}
  size_t getSize(void* p) { return p ? reinterpret_cast<size_t*>(p)[-1] : 0; }
  void lock() {}
  void unlock() {}
};

}  // namespace

using MmapRedirect = alloc8::HeapRedirect<MmapHeap>;
ALLOC8_REDIRECT(MmapRedirect);
