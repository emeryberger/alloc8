// test_glibc_versions.c - Linux: alloc8 must catch symbols at the version a
// glibc-linked binary actually references, not only at the base version.
//
// Run with LD_PRELOAD=libthread_hook_heap.so. ld.so binds a versioned
// reference (pthread_create@GLIBC_2.34) only to a definition with that exact
// version; one exported at the base version (GLIBC_2.2.5 / GLIBC_2.17) is
// silently skipped and the call goes to libc. glibc >= 2.34 moved
// pthread_create into libc at GLIBC_2.34, so binaries built since reference
// that version and, before the fix, never reached alloc8's thread trampoline:
// xxthread_init / xxthread_cleanup did not run for any application thread.
//
// Checks:
//   1. pthread_create runs xxthread_init in the new thread, and returning
//      from the thread runs xxthread_cleanup.
//   2. pthread_exit runs xxthread_cleanup.
//   3. reallocarray (GLIBC_2.26) is served by alloc8's heap.
//   4. dlvsym finds every (symbol, version) glibc defines for the interposed
//      entry points inside the preloaded library, independent of which glibc
//      this binary was built against (free_sized@GLIBC_2.43 is newer than
//      the CI and test hosts' glibc).
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <gnu/libc-version.h>

#ifndef ALLOC8_TEST_GLIBC_BASE
#error "ALLOC8_TEST_GLIBC_BASE must name the base GLIBC version (e.g. GLIBC_2.2.5)"
#endif
#ifndef ALLOC8_TEST_ALIGNED_ALLOC_VERSION
#error "ALLOC8_TEST_ALIGNED_ALLOC_VERSION must be set"
#endif

// Must match thread_hook_heap.cpp.
#define THREAD_HOOK_HEAP_MAGIC 0xa110c8a110c8a110ULL

static atomic_int g_inits, g_cleanups;
static __thread int t_init_ran, t_cleanup_ran;

// Called by the preloaded heap's xxthread_init / xxthread_cleanup.
__attribute__((visibility("default"))) void alloc8_test_on_thread_init(void) {
  atomic_fetch_add(&g_inits, 1);
  t_init_ran = 1;
}
__attribute__((visibility("default"))) void alloc8_test_on_thread_cleanup(void) {
  atomic_fetch_add(&g_cleanups, 1);
  t_cleanup_ran = 1;
}

static int failures;
#define CHECK(cond, ...)                         \
  do {                                           \
    if (cond) {                                  \
      printf("  ok    ");                        \
    } else {                                     \
      printf("  FAIL  ");                        \
      failures++;                                \
    }                                            \
    printf(__VA_ARGS__);                         \
    printf("\n");                                \
  } while (0)

static void* returning_thread(void* arg) {
  (void)arg;
  return (void*)(intptr_t)t_init_ran;
}

static void* exiting_thread(void* arg) {
  (void)arg;
  pthread_exit((void*)(intptr_t)(t_init_ran ? 2 : 0));
  return NULL;
}

static int heap_owns(const void* p) {
  return p && ((const uint64_t*)p)[-2] == THREAD_HOOK_HEAP_MAGIC;
}

// The preloaded heap's load address, taken from a symbol only it defines.
static const void* heap_base(void) {
  Dl_info info;
  void* x = dlsym(RTLD_DEFAULT, "xxmalloc");
  if (!x || !dladdr(x, &info)) return NULL;
  return info.dli_fbase;
}

static void check_version(const void* base, const char* name, const char* version) {
  void* sym = dlvsym(RTLD_DEFAULT, name, version);
  Dl_info info;
  const char* where = "(not found)";
  int in_heap = 0;
  if (sym && dladdr(sym, &info)) {
    where = info.dli_fname ? info.dli_fname : "?";
    in_heap = info.dli_fbase == base;
  }
  CHECK(in_heap, "%s@%s -> %s", name, version, where);
}

int main(void) {
  printf("glibc %s, base version %s\n", gnu_get_libc_version(), ALLOC8_TEST_GLIBC_BASE);

  const void* base = heap_base();
  if (!base) {
    printf("FAIL: xxmalloc not found; run with LD_PRELOAD=libthread_hook_heap.so\n");
    return 1;
  }

  // 1. pthread_create -> trampoline -> xxthread_init, return -> xxthread_cleanup
  pthread_t t;
  void* ret = NULL;
  int before_i = atomic_load(&g_inits), before_c = atomic_load(&g_cleanups);
  CHECK(pthread_create(&t, NULL, returning_thread, NULL) == 0, "pthread_create");
  pthread_join(t, &ret);
  CHECK(ret == (void*)1, "xxthread_init ran in the created thread");
  CHECK(atomic_load(&g_inits) == before_i + 1, "xxthread_init ran once (%d)",
        atomic_load(&g_inits) - before_i);
  CHECK(atomic_load(&g_cleanups) == before_c + 1,
        "xxthread_cleanup ran when the thread returned (%d)",
        atomic_load(&g_cleanups) - before_c);

  // 2. pthread_exit -> xxthread_cleanup
  before_c = atomic_load(&g_cleanups);
  CHECK(pthread_create(&t, NULL, exiting_thread, NULL) == 0, "pthread_create (exiting thread)");
  pthread_join(t, &ret);
  CHECK(ret == (void*)2, "xxthread_init ran in the pthread_exit thread");
  CHECK(atomic_load(&g_cleanups) >= before_c + 1,
        "xxthread_cleanup ran on pthread_exit (%d)", atomic_load(&g_cleanups) - before_c);

  // 3. reallocarray: this binary references reallocarray@GLIBC_2.26.
  void* (*volatile ra)(void*, size_t, size_t) = reallocarray;
  void* p = ra(NULL, 4, 8);
  CHECK(heap_owns(p), "reallocarray served by the preloaded heap");
  void* q = malloc(16);
  CHECK(heap_owns(q), "malloc served by the preloaded heap");
  free(q);
  free(p);

  // 4. Every version glibc defines for the interposed entry points.
  check_version(base, "malloc", ALLOC8_TEST_GLIBC_BASE);
  check_version(base, "free", ALLOC8_TEST_GLIBC_BASE);
  check_version(base, "aligned_alloc", ALLOC8_TEST_ALIGNED_ALLOC_VERSION);
  check_version(base, "reallocarray", "GLIBC_2.26");
  check_version(base, "pthread_create", ALLOC8_TEST_GLIBC_BASE);
  check_version(base, "pthread_create", "GLIBC_2.34");
  check_version(base, "pthread_exit", ALLOC8_TEST_GLIBC_BASE);
  check_version(base, "free_sized", "GLIBC_2.43");
  check_version(base, "free_aligned_sized", "GLIBC_2.43");

  printf("%s (%d failure%s)\n", failures ? "FAILED" : "PASSED", failures, failures == 1 ? "" : "s");
  return failures ? 1 : 0;
}
