// thread_hook_heap.cpp - Linux test allocator for test_glibc_versions.
//
// A bump allocator over a private mmap'd arena (so its pointers are never
// glibc's), plus xxthread_init / xxthread_cleanup hooks. Each block carries a
// magic word in its header, so the test can tell an alloc8-served pointer from
// one that glibc's own allocator handed out after ld.so bypassed the
// interposer. The hooks, and every free of one of the heap's own pointers,
// report to the test program through weak callbacks the executable exports.
// (They are callbacks INTO the executable because alloc8's version script
// exports only the allocator API from the heap.)
#include <alloc8/alloc8.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <sys/mman.h>

// Must match test_glibc_versions.c.
#define THREAD_HOOK_HEAP_MAGIC 0xa110c8a110c8a110ULL

extern "C" {
__attribute__((weak, visibility("default"))) void alloc8_test_on_thread_init(void);
__attribute__((weak, visibility("default"))) void alloc8_test_on_thread_cleanup(void);
__attribute__((weak, visibility("default"))) void alloc8_test_on_free(void* p);
}

namespace {

class ThreadHookHeap {
  static constexpr size_t kArena = size_t{256} << 20;
  static constexpr size_t kHdr = 16;  // [-2] magic, [-1] size
  std::atomic<char*> base_{nullptr};
  std::atomic<size_t> next_{0};

  char* arena() {
    char* a = base_.load(std::memory_order_acquire);
    if (a) return a;
    void* m = mmap(nullptr, kArena, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) return nullptr;
    char* expected = nullptr;
    if (!base_.compare_exchange_strong(expected, static_cast<char*>(m))) {
      munmap(m, kArena);
      return expected;
    }
    return static_cast<char*>(m);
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
    reinterpret_cast<uint64_t*>(u)[-2] = THREAD_HOOK_HEAP_MAGIC;
    reinterpret_cast<uint64_t*>(u)[-1] = sz;
    return reinterpret_cast<void*>(u);
  }
  void* malloc(size_t sz) { return memalign(16, sz); }
  // Bump allocator: never reuses memory, but reports each free of one of its
  // own pointers, so tests can check that a deallocation reached the heap.
  void free(void* p) {
    char* a = base_.load(std::memory_order_acquire);
    auto u = reinterpret_cast<uintptr_t>(p);
    auto b = reinterpret_cast<uintptr_t>(a);
    if (a && u >= b + kHdr && u < b + kArena && alloc8_test_on_free) alloc8_test_on_free(p);
  }
  size_t getSize(void* p) { return p ? reinterpret_cast<uint64_t*>(p)[-1] : 0; }
  void lock() {}
  void unlock() {}
};

}  // namespace

using ThreadHookRedirect = alloc8::HeapRedirect<ThreadHookHeap>;
ALLOC8_REDIRECT(ThreadHookRedirect);

extern "C" {
ALLOC8_EXPORT void xxthread_init(void) {
  if (alloc8_test_on_thread_init) alloc8_test_on_thread_init();
}
ALLOC8_EXPORT void xxthread_cleanup(void) {
  if (alloc8_test_on_thread_cleanup) alloc8_test_on_thread_cleanup();
}
}
