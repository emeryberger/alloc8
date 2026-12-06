// alloc8/src/platform/linux/glibc_symver.h
// Export an interposer at a newer GLIBC symbol version as well.
//
// ld.so binds a versioned reference (pthread_create@GLIBC_2.34) only to a
// definition with exactly that version. alloc8's version script exports its
// interposers at the base version, which is what binaries built against older
// glibc reference. ALLOC8_GLIBC_SYMVER_FN marks a wrapper that is exported,
// as a non-default version, at the newer version glibc uses. The wrapper name
// must be listed in the matching version node, which CMake generates
// (ALLOC8_GLIBC_SYMVER_NODES) together with the ALLOC8_SYMVER_GLIBC_x_y
// macros that enable each wrapper.
#ifndef ALLOC8_GLIBC_SYMVER_H
#define ALLOC8_GLIBC_SYMVER_H

// GCC >= 10 has the symver attribute, which survives LTO partitioning; clang
// has no such attribute and takes a top-level .symver instead.
#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 10
#define ALLOC8_GLIBC_SYMVER_ATTR(versioned) __attribute__((symver(versioned)))
#define ALLOC8_GLIBC_SYMVER_ASM(name, versioned)
#else
#define ALLOC8_GLIBC_SYMVER_ATTR(versioned)
#define ALLOC8_GLIBC_SYMVER_ASM(name, versioned) \
  __asm__(".symver " #name "," versioned);
#endif

// Attributes for a versioned wrapper: ALLOC8_GLIBC_SYMVER_FN("name@GLIBC_x.y")
// before the definition, ALLOC8_GLIBC_SYMVER_ASM(wrapper, "name@GLIBC_x.y")
// after it. Two constraints, both measured (GNU ld):
//
// - It must be a separate function, not an alias: ld treats `name` and
//   `name@GLIBC_x.y` at the same address as one symbol and drops the
//   base-version `name@@BASE` export (ld 2.41), which would break every older
//   binary. noipa keeps GCC's identical-code folding from turning the wrapper
//   back into an alias of its target.
// - It must live in a different translation unit from `name`'s definition:
//   under LTO, ld 2.34 and 2.38 resolve `name@GLIBC_x.y` and `name` from the
//   same IR module as one symbol and again drop `name@@BASE` (GCC 11 symver
//   attribute and clang 12-15 .symver alike; ld 2.41 and lld are fine).
#if defined(__GNUC__) && !defined(__clang__)
#define ALLOC8_GLIBC_SYMVER_NOFOLD __attribute__((noipa))
#else
#define ALLOC8_GLIBC_SYMVER_NOFOLD __attribute__((noinline))
#endif
#define ALLOC8_GLIBC_SYMVER_FN(versioned) \
  __attribute__((visibility("default"))) ALLOC8_GLIBC_SYMVER_NOFOLD ALLOC8_GLIBC_SYMVER_ATTR(versioned)

#endif  // ALLOC8_GLIBC_SYMVER_H
