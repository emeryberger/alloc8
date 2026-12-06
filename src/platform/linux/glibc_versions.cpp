// alloc8/src/platform/linux/glibc_versions.cpp
// Exports malloc-family interposers at the newer GLIBC versions glibc uses.
//
// glibc defines these at a version above the base, and binaries built against
// such a glibc reference that version; ld.so never binds it to the
// base-version definitions in gnu_wrapper.cpp. (glibc's own reallocarray /
// free_sized forward to realloc / free, so a miss still reached the heap, but
// without alloc8's overflow check, caller hint and sized free.)
//
// Enabled by alloc8::interpose, which also supplies the version nodes (see
// glibc_symver.h for why this is a separate translation unit).

#ifndef __linux__
#error "This file is for Linux only"
#endif

#include <stddef.h>

#include "glibc_symver.h"

extern "C" {
  // Defined in gnu_wrapper.cpp.
  void* customreallocarray(void*, size_t, size_t);
  void customfree_sized(void*, size_t);
  void customfree_aligned_sized(void*, size_t, size_t);

#ifdef ALLOC8_SYMVER_GLIBC_2_26
  ALLOC8_GLIBC_SYMVER_FN("reallocarray@GLIBC_2.26")
  void* alloc8_reallocarray_glibc226(void* ptr, size_t nmemb, size_t size) {
    return customreallocarray(ptr, nmemb, size);
  }
  ALLOC8_GLIBC_SYMVER_ASM(alloc8_reallocarray_glibc226, "reallocarray@GLIBC_2.26")
#endif

#ifdef ALLOC8_SYMVER_GLIBC_2_43
  ALLOC8_GLIBC_SYMVER_FN("free_sized@GLIBC_2.43")
  void alloc8_free_sized_glibc243(void* ptr, size_t sz) {
    customfree_sized(ptr, sz);
  }
  ALLOC8_GLIBC_SYMVER_ASM(alloc8_free_sized_glibc243, "free_sized@GLIBC_2.43")

  ALLOC8_GLIBC_SYMVER_FN("free_aligned_sized@GLIBC_2.43")
  void alloc8_free_aligned_sized_glibc243(void* ptr, size_t alignment, size_t sz) {
    customfree_aligned_sized(ptr, alignment, sz);
  }
  ALLOC8_GLIBC_SYMVER_ASM(alloc8_free_aligned_sized_glibc243, "free_aligned_sized@GLIBC_2.43")
#endif
}
