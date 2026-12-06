// alloc8/src/platform/linux/gnu_wrapper.cpp
// Linux allocator interposition via strong symbol aliasing
//
// Reference: Heap-Layers gnuwrapper.cpp by Emery Berger

#ifndef __GNUC__
#error "This file requires GCC or Clang"
#endif

#include <alloc8/alloc8.h>

#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <malloc.h>
#include <unistd.h>
#include <pthread.h>
#include <limits.h>
#include <new>

// Direct glibc symbol to avoid dlsym (which can malloc)
extern "C" char* __getcwd(char*, size_t);

// ─── FORWARD DECLARATIONS ─────────────────────────────────────────────────────
// These are provided by the user via ALLOC8_REDIRECT macro

extern "C" {
  void* xxmalloc(size_t);
  void  xxfree(void*);
  void* xxmemalign(size_t, size_t);
  size_t xxmalloc_usable_size(void*);
  void xxmalloc_lock();
  void xxmalloc_unlock();
  void* xxrealloc(void*, size_t);
  void* xxcalloc(size_t, size_t);
  void  xxfree_sized(void*, size_t);
  void  xxfree_aligned_sized(void*, size_t, size_t);
}

// ─── INTERNAL PREFIX ──────────────────────────────────────────────────────────

#define CUSTOM_PREFIX(x) custom##x

#ifndef __THROW
#define __THROW
#endif

// ─── ALIAS MACROS ─────────────────────────────────────────────────────────────

#define ATTRIBUTE_EXPORT __attribute__((visibility("default")))
#define STRONG_ALIAS(target) __attribute__((alias(#target), visibility("default")))

#define STRONG_REDEF1(type, fname, arg1) \
  ATTRIBUTE_EXPORT type fname(arg1) __THROW STRONG_ALIAS(custom##fname)

#define STRONG_REDEF2(type, fname, arg1, arg2) \
  ATTRIBUTE_EXPORT type fname(arg1, arg2) __THROW STRONG_ALIAS(custom##fname)

#define STRONG_REDEF3(type, fname, arg1, arg2, arg3) \
  ATTRIBUTE_EXPORT type fname(arg1, arg2, arg3) __THROW STRONG_ALIAS(custom##fname)


// ─── CORE ALLOCATION FUNCTIONS ────────────────────────────────────────────────

extern "C" ATTRIBUTE_EXPORT __attribute__((flatten))
void* CUSTOM_PREFIX(malloc)(size_t sz) {
  ALLOC8_SET_CALLER_RA();
  return xxmalloc(sz);
}

extern "C" ATTRIBUTE_EXPORT __attribute__((flatten))
void CUSTOM_PREFIX(free)(void* ptr) {
  if (ALLOC8_LIKELY(ptr != nullptr)) {
    xxfree(ptr);
  }
}

extern "C" ATTRIBUTE_EXPORT __attribute__((flatten))
void* CUSTOM_PREFIX(calloc)(size_t nelem, size_t elsize) {
  ALLOC8_SET_CALLER_RA();
  return xxcalloc(nelem, elsize);
}

extern "C" ATTRIBUTE_EXPORT __attribute__((flatten))
void* CUSTOM_PREFIX(realloc)(void* ptr, size_t sz) {
  ALLOC8_SET_CALLER_RA();
  return xxrealloc(ptr, sz);
}

extern "C" ATTRIBUTE_EXPORT __attribute__((flatten))
void* CUSTOM_PREFIX(reallocarray)(void* ptr, size_t nmemb, size_t size) {
  ALLOC8_SET_CALLER_RA();
  // Overflow check
  if (ALLOC8_UNLIKELY(size != 0 && nmemb > SIZE_MAX / size)) {
    errno = ENOMEM;
    return nullptr;
  }
  return xxrealloc(ptr, nmemb * size);
}

extern "C" ATTRIBUTE_EXPORT __attribute__((flatten))
void* CUSTOM_PREFIX(memalign)(size_t alignment, size_t size) __THROW {
  ALLOC8_SET_CALLER_RA();
  return xxmemalign(alignment, size);
}

extern "C" ATTRIBUTE_EXPORT __attribute__((flatten))
int CUSTOM_PREFIX(posix_memalign)(void** memptr, size_t alignment, size_t size) __THROW {
  ALLOC8_SET_CALLER_RA();
  *memptr = nullptr;

  // Alignment must be power of 2 and multiple of sizeof(void*)
  if (ALLOC8_UNLIKELY(alignment == 0 ||
      (alignment % sizeof(void*)) != 0 ||
      (alignment & (alignment - 1)) != 0)) {
    return EINVAL;
  }

  void* ptr = xxmemalign(alignment, size);
  if (ALLOC8_UNLIKELY(!ptr)) {
    return ENOMEM;
  }

  *memptr = ptr;
  return 0;
}

extern "C" ATTRIBUTE_EXPORT __attribute__((flatten))
void* CUSTOM_PREFIX(aligned_alloc)(size_t alignment, size_t size) __THROW {
  ALLOC8_SET_CALLER_RA();
  // C11: size must be multiple of alignment
  if (alignment == 0 || (size % alignment) != 0) {
    return nullptr;
  }
  return xxmemalign(alignment, size);
}

extern "C" ATTRIBUTE_EXPORT __attribute__((flatten))
size_t CUSTOM_PREFIX(malloc_usable_size)(void* ptr) {
  return xxmalloc_usable_size(ptr);
}

// ─── C23 SIZED FREE ──────────────────────────────────────────────────────────

extern "C" ATTRIBUTE_EXPORT __attribute__((flatten))
void CUSTOM_PREFIX(free_sized)(void* ptr, size_t sz) {
  if (ALLOC8_LIKELY(ptr != nullptr)) {
    xxfree_sized(ptr, sz);
  }
}

extern "C" ATTRIBUTE_EXPORT __attribute__((flatten))
void CUSTOM_PREFIX(free_aligned_sized)(void* ptr, size_t alignment, size_t sz) {
  if (ALLOC8_LIKELY(ptr != nullptr)) {
    xxfree_aligned_sized(ptr, alignment, sz);
  }
}

// Legacy cfree
extern "C" ATTRIBUTE_EXPORT
void CUSTOM_PREFIX(cfree)(void* ptr) {
  if (ALLOC8_LIKELY(ptr != nullptr)) {
    xxfree(ptr);
  }
}

// ─── STRING FUNCTIONS ─────────────────────────────────────────────────────────

extern "C" ATTRIBUTE_EXPORT
char* CUSTOM_PREFIX(strdup)(const char* s) {
  ALLOC8_SET_CALLER_RA();
  if (!s) return nullptr;
  size_t len = strlen(s) + 1;
  char* newStr = (char*)xxmalloc(len);
  if (newStr) {
    memcpy(newStr, s, len);
  }
  return newStr;
}

extern "C" ATTRIBUTE_EXPORT
char* CUSTOM_PREFIX(strndup)(const char* s, size_t n) {
  ALLOC8_SET_CALLER_RA();
  if (!s) return nullptr;
  size_t len = strnlen(s, n);
  char* newStr = (char*)xxmalloc(len + 1);
  if (newStr) {
    memcpy(newStr, s, len);
    newStr[len] = '\0';
  }
  return newStr;
}

// ─── PAGE-ALIGNED ALLOCATION ──────────────────────────────────────────────────

extern "C" ATTRIBUTE_EXPORT
void* CUSTOM_PREFIX(valloc)(size_t sz) {
  ALLOC8_SET_CALLER_RA();
  return xxmemalign(ALLOC8_PAGE_SIZE, sz);
}

extern "C" ATTRIBUTE_EXPORT
void* CUSTOM_PREFIX(pvalloc)(size_t sz) {
  ALLOC8_SET_CALLER_RA();
  size_t pagesize = ALLOC8_PAGE_SIZE;
  // Round up to a page multiple, guarding the round-up: for sz within a page
  // of SIZE_MAX it wraps to 0, and the caller would get back one page while
  // believing it owns ~SIZE_MAX bytes. pvalloc(0) yields one page (glibc).
  if (ALLOC8_UNLIKELY(sz > SIZE_MAX - (pagesize - 1))) {
    errno = ENOMEM;
    return nullptr;
  }
  size_t rounded = (sz == 0) ? pagesize : (sz + pagesize - 1) & ~(pagesize - 1);
  return xxmemalign(pagesize, rounded);
}

// ─── GNU EXTENSIONS (STUBS) ───────────────────────────────────────────────────

extern "C" ATTRIBUTE_EXPORT
int CUSTOM_PREFIX(mallopt)(int /* param */, int /* value */) {
  return 1; // success (NOP)
}

extern "C" ATTRIBUTE_EXPORT
int CUSTOM_PREFIX(malloc_trim)(size_t /* pad */) {
  return 0; // no memory released
}

extern "C" ATTRIBUTE_EXPORT
void CUSTOM_PREFIX(malloc_stats)() {
  // NOP
}

#if defined(__GLIBC__)
extern "C" ATTRIBUTE_EXPORT
struct mallinfo CUSTOM_PREFIX(mallinfo)() {
  struct mallinfo m = {};
  return m;
}
#endif

// ─── GETCWD WRAPPER ───────────────────────────────────────────────────────────
// getcwd with NULL buf allocates via malloc, so we intercept it

extern "C" ATTRIBUTE_EXPORT
char* CUSTOM_PREFIX(getcwd)(char* buf, size_t size) {
  ALLOC8_SET_CALLER_RA();
  if (!buf) {
    if (size == 0) {
      size = PATH_MAX;
    }
    buf = (char*)xxmalloc(size);
  }
  return __getcwd(buf, size);
}

// ─── STRONG SYMBOL ALIASES ────────────────────────────────────────────────────
// These create the actual malloc/free symbols that override libc

extern "C" {
  STRONG_REDEF1(void*, malloc, size_t);
  STRONG_REDEF1(void, free, void*);
  STRONG_REDEF1(void, cfree, void*);
  STRONG_REDEF2(void*, calloc, size_t, size_t);
  STRONG_REDEF2(void*, realloc, void*, size_t);
  STRONG_REDEF3(void*, reallocarray, void*, size_t, size_t);
  STRONG_REDEF2(void*, memalign, size_t, size_t);
  STRONG_REDEF3(int, posix_memalign, void**, size_t, size_t);
  STRONG_REDEF2(void*, aligned_alloc, size_t, size_t);
  STRONG_REDEF1(size_t, malloc_usable_size, void*);
  STRONG_REDEF1(char*, strdup, const char*);
  STRONG_REDEF2(char*, strndup, const char*, size_t);
  STRONG_REDEF1(void*, valloc, size_t);
  STRONG_REDEF1(void*, pvalloc, size_t);
  STRONG_REDEF2(void, free_sized, void*, size_t);
  STRONG_REDEF3(void, free_aligned_sized, void*, size_t, size_t);
}

// ─── NEWER GLIBC SYMBOL VERSIONS ──────────────────────────────────────────────
// reallocarray@GLIBC_2.26, free_sized / free_aligned_sized@GLIBC_2.43 are
// exported from glibc_versions.cpp (a separate translation unit; see there).

// ─── GLIBC __libc_* SYMBOLS ───────────────────────────────────────────────────
// Some programs call these directly

#if defined(__GLIBC__)
extern "C" {
  ATTRIBUTE_EXPORT void* __libc_malloc(size_t n) { ALLOC8_SET_CALLER_RA(); return xxmalloc(n); }
  ATTRIBUTE_EXPORT void  __libc_free(void* p) { if (p) xxfree(p); }
  ATTRIBUTE_EXPORT void* __libc_calloc(size_t a, size_t b) { ALLOC8_SET_CALLER_RA(); return xxcalloc(a, b); }
  ATTRIBUTE_EXPORT void* __libc_realloc(void* p, size_t n) { ALLOC8_SET_CALLER_RA(); return xxrealloc(p, n); }
  ATTRIBUTE_EXPORT void* __libc_memalign(size_t m, size_t n) { ALLOC8_SET_CALLER_RA(); return xxmemalign(m, n); }
}
#endif

// ─── FORK SAFETY ──────────────────────────────────────────────────────────────

static void fork_prepare() { xxmalloc_lock(); }
static void fork_parent()  { xxmalloc_unlock(); }
static void fork_child()   { xxmalloc_unlock(); }

__attribute__((constructor))
static void register_fork_handlers() {
  pthread_atfork(fork_prepare, fork_parent, fork_child);
}

// ─── C++ OPERATOR NEW/DELETE ──────────────────────────────────────────────────
// Include from common (separate file to share with macOS)

#include "../../common/new_delete.inc"
