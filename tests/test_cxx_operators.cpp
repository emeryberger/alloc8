// test_cxx_operators.cpp - Linux: every C++ operator new/delete a program
// references must bind to the preloaded allocator, at whatever symbol
// version the program's C++ runtime requests.
//
// Run with LD_PRELOAD=libthread_hook_heap.so (or any allocator built on alloc8).
//
// Part 2 (--provenance, which ctest passes) checks PROVENANCE against
// libthread_hook_heap.so specifically: every new variant must return memory
// carrying that heap's header magic, and every delete variant must hand
// exactly that pointer back to the heap, which reports it through the
// alloc8_test_on_free callback this executable exports.
//
// A program linked against libstdc++ references the operators at
// libstdc++'s versions (_Znwm@GLIBCXX_3.4, _ZdlPvm@CXXABI_1.3.9, the C++17
// aligned forms @CXXABI_1.3.11, ...). ld.so binds a versioned reference only
// to a definition with that same version or to an unversioned one, so
// operators exported at the GLIBC base version were silently skipped: every
// new and delete went to libstdc++ (which then called the interposed malloc,
// hiding the problem from any test that only checks who served the memory).
//
// This test therefore checks BINDINGS, not allocations: it takes the address
// of each operator in this executable -- which the linker resolves through the
// GOT to whatever definition ld.so bound the reference to -- and asks dladdr
// which object that is. It names no versions, so it tracks whatever versions
// the toolchain's C++ runtime uses, now and later. It must be built as a PIE:
// in a non-PIE executable, taking a function's address makes the
// executable's own PLT stub the canonical address.
#include <dlfcn.h>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>

// Must match thread_hook_heap.cpp.
#define THREAD_HOOK_HEAP_MAGIC 0xa110c8a110c8a110ULL

static size_t g_frees = 0;
static void* g_last_freed = nullptr;
// Called by thread_hook_heap for every free of one of its own pointers.
extern "C" __attribute__((visibility("default"))) void alloc8_test_on_free(void* p) {
  g_frees++;
  g_last_freed = p;
}

static bool heap_owns(const void* p) {
  return p && static_cast<const uint64_t*>(p)[-2] == THREAD_HOOK_HEAP_MAGIC;
}

// The sized forms are declared by <new> only with sized deallocation enabled,
// which clang before 19 leaves off by default; declaring them here (a program
// may declare the replaceable allocation functions) keeps the test portable.
void operator delete(void*, std::size_t) noexcept;
void operator delete[](void*, std::size_t) noexcept;
void operator delete(void*, std::size_t, std::align_val_t) noexcept;
void operator delete[](void*, std::size_t, std::align_val_t) noexcept;

static int failures = 0;

// The preloaded library: whoever provides malloc (it is searched first).
// Not xxmalloc, which allocators built on alloc8 may hide (Hoard does), so
// the test can be run against any of them.
static const void* heap_base() {
  Dl_info info;
  void* x = dlsym(RTLD_DEFAULT, "malloc");
  if (!x || !dladdr(x, &info)) return nullptr;
  return info.dli_fbase;
}

static void check(const void* base, const char* what, const void* fn) {
  Dl_info info;
  const char* where = "(unresolved)";
  bool in_heap = false;
  if (fn && dladdr(fn, &info)) {
    where = info.dli_fname ? info.dli_fname : "?";
    in_heap = info.dli_fbase == base;
  }
  std::printf("  %s  %-70s -> %s\n", in_heap ? "ok  " : "FAIL", what, where);
  if (!in_heap) failures++;
}

// Address of an operator overload, selected by its exact signature.
template <class Sig>
static const void* addr(Sig* f) {
  return reinterpret_cast<const void*>(f);
}

int main(int argc, char** argv) {
  bool provenance = argc > 1 && std::strcmp(argv[1], "--provenance") == 0;
  const void* base = heap_base();
  {
    // Without a preload, malloc is libc's: say so plainly rather than
    // reporting 20 confusing per-operator failures. Compare against libc's
    // own malloc, not some other libc function: allocators may replace
    // those too (Smash interposes printf).
    Dl_info info;
    void* libc = dlopen("libc.so.6", RTLD_NOLOAD | RTLD_LAZY);
    void* libc_malloc = libc ? dlsym(libc, "malloc") : nullptr;
    if (base && libc_malloc && dladdr(libc_malloc, &info) && info.dli_fbase == base) {
      std::printf("FAIL: malloc comes from libc; run with LD_PRELOAD=<allocator>\n");
      return 1;
    }
  }
  if (!base) {
    std::printf("FAIL: malloc not found\n");
    return 1;
  }
  using std::size_t;
  using std::align_val_t;
  using std::nothrow_t;

#define OP(expr, sig) check(base, #expr " " #sig, addr<sig>(expr))
  // Throwing and nothrow new/delete (C++98).
  OP(&::operator new,      void*(size_t));
  OP(&::operator new[],    void*(size_t));
  OP(&::operator new,      void*(size_t, const nothrow_t&) noexcept);
  OP(&::operator new[],    void*(size_t, const nothrow_t&) noexcept);
  OP(&::operator delete,   void(void*) noexcept);
  OP(&::operator delete[], void(void*) noexcept);
  OP(&::operator delete,   void(void*, const nothrow_t&) noexcept);
  OP(&::operator delete[], void(void*, const nothrow_t&) noexcept);
  // Sized delete (C++14).
  OP(&::operator delete,   void(void*, size_t) noexcept);
  OP(&::operator delete[], void(void*, size_t) noexcept);
  // Aligned new/delete (C++17).
  OP(&::operator new,      void*(size_t, align_val_t));
  OP(&::operator new[],    void*(size_t, align_val_t));
  OP(&::operator new,      void*(size_t, align_val_t, const nothrow_t&) noexcept);
  OP(&::operator new[],    void*(size_t, align_val_t, const nothrow_t&) noexcept);
  OP(&::operator delete,   void(void*, align_val_t) noexcept);
  OP(&::operator delete[], void(void*, align_val_t) noexcept);
  OP(&::operator delete,   void(void*, align_val_t, const nothrow_t&) noexcept);
  OP(&::operator delete[], void(void*, align_val_t, const nothrow_t&) noexcept);
  OP(&::operator delete,   void(void*, size_t, align_val_t) noexcept);
  OP(&::operator delete[], void(void*, size_t, align_val_t) noexcept);
#undef OP

  // Provenance. Calls go through volatile function pointers so the compiler
  // cannot elide a new/delete pair or substitute a builtin.
  if (provenance) {
    const align_val_t al{256};
    const nothrow_t& nt = std::nothrow;
    // One check per new variant: the pointer is the heap's, aligned as asked,
    // and writable over its whole extent.
    auto served = [&](const char* what, void* q, size_t n, size_t align) {
      bool ok = heap_owns(q) && reinterpret_cast<uintptr_t>(q) % align == 0;
      if (ok) std::memset(q, 0xab, n);
      std::printf("  %s  %-48s served by the preloaded heap\n", ok ? "ok  " : "FAIL", what);
      if (!ok) failures++;
      return q;
    };
    // One check per delete variant: exactly one free reached the heap, and
    // it was this pointer. (The count is read immediately around the call.)
    void* q;
    auto returned = [&](const char* what, size_t before) {
      size_t d = g_frees - before;
      bool ok = d == 1 && g_last_freed == q;
      std::printf("  %s  %-48s returned to the preloaded heap (%zu)\n",
                  ok ? "ok  " : "FAIL", what, d);
      if (!ok) failures++;
    };
    size_t b;
    void* (*volatile nw)(size_t) = &::operator new;
    void* (*volatile nwa)(size_t) = &::operator new[];
    void* (*volatile nwn)(size_t, const nothrow_t&) noexcept = &::operator new;
    void* (*volatile nwan)(size_t, const nothrow_t&) noexcept = &::operator new[];
    void* (*volatile nwal)(size_t, align_val_t) = &::operator new;
    void* (*volatile nwaal)(size_t, align_val_t) = &::operator new[];
    void* (*volatile nwaln)(size_t, align_val_t, const nothrow_t&) noexcept = &::operator new;
    void* (*volatile nwaaln)(size_t, align_val_t, const nothrow_t&) noexcept = &::operator new[];
    void (*volatile dl)(void*) noexcept = &::operator delete;
    void (*volatile dla)(void*) noexcept = &::operator delete[];
    void (*volatile dln)(void*, const nothrow_t&) noexcept = &::operator delete;
    void (*volatile dlan)(void*, const nothrow_t&) noexcept = &::operator delete[];
    void (*volatile dls)(void*, size_t) noexcept = &::operator delete;
    void (*volatile dlas)(void*, size_t) noexcept = &::operator delete[];
    void (*volatile dlal)(void*, align_val_t) noexcept = &::operator delete;
    void (*volatile dlaal)(void*, align_val_t) noexcept = &::operator delete[];
    void (*volatile dlaln)(void*, align_val_t, const nothrow_t&) noexcept = &::operator delete;
    void (*volatile dlaaln)(void*, align_val_t, const nothrow_t&) noexcept = &::operator delete[];
    void (*volatile dlsal)(void*, size_t, align_val_t) noexcept = &::operator delete;
    void (*volatile dlasal)(void*, size_t, align_val_t) noexcept = &::operator delete[];
    q = served("new(size_t)", nw(40), 40, 16);
    b = g_frees; dl(q); returned("delete(void*)", b);
    q = served("new[](size_t)", nwa(40), 40, 16);
    b = g_frees; dla(q); returned("delete[](void*)", b);
    q = served("new(size_t, nothrow)", nwn(40, nt), 40, 16);
    b = g_frees; dln(q, nt); returned("delete(void*, nothrow)", b);
    q = served("new[](size_t, nothrow)", nwan(40, nt), 40, 16);
    b = g_frees; dlan(q, nt); returned("delete[](void*, nothrow)", b);
    q = served("new(size_t) [for sized delete]", nw(40), 40, 16);
    b = g_frees; dls(q, 40); returned("delete(void*, size_t)", b);
    q = served("new[](size_t) [for sized delete]", nwa(40), 40, 16);
    b = g_frees; dlas(q, 40); returned("delete[](void*, size_t)", b);
    q = served("new(size_t, align_val_t)", nwal(40, al), 40, 256);
    b = g_frees; dlal(q, al); returned("delete(void*, align_val_t)", b);
    q = served("new[](size_t, align_val_t)", nwaal(40, al), 40, 256);
    b = g_frees; dlaal(q, al); returned("delete[](void*, align_val_t)", b);
    q = served("new(size_t, align_val_t, nothrow)", nwaln(40, al, nt), 40, 256);
    b = g_frees; dlaln(q, al, nt); returned("delete(void*, align_val_t, nothrow)", b);
    q = served("new[](size_t, align_val_t, nothrow)", nwaaln(40, al, nt), 40, 256);
    b = g_frees; dlaaln(q, al, nt); returned("delete[](void*, align_val_t, nothrow)", b);
    q = served("new(size_t, align_val_t) [for sized]", nwal(40, al), 40, 256);
    b = g_frees; dlsal(q, 40, al); returned("delete(void*, size_t, align_val_t)", b);
    q = served("new[](size_t, align_val_t) [for sized]", nwaal(40, al), 40, 256);
    b = g_frees; dlasal(q, 40, al); returned("delete[](void*, size_t, align_val_t)", b);

    // New-expressions, as a program writes them.
    struct alignas(256) Big { char c[256]; };
    int* volatile pi = new int(42);
    q = pi;
    served("new int (expression)", pi, sizeof(int), alignof(int));
    b = g_frees; delete pi; returned("delete int (expression)", b);
    Big* volatile pb = new Big[3];
    q = pb;
    served("new Big[3], alignas(256) (expression)", pb, 3 * sizeof(Big), 256);
    b = g_frees; delete[] pb; returned("delete[] Big (expression)", b);
  }

  // The interposed operators must also work.
  int* p = new int(42);
  delete p;
  struct alignas(256) Big { char c[256]; };
  Big* b = new Big[3];
  if (reinterpret_cast<uintptr_t>(b) % 256 != 0) {
    std::printf("  FAIL  aligned new[] returned a misaligned pointer\n");
    failures++;
  }
  delete[] b;

  std::printf("%s (%d failure%s)\n", failures ? "FAILED" : "PASSED", failures,
              failures == 1 ? "" : "s");
  return failures ? 1 : 0;
}
