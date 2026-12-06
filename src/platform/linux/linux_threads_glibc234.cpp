// alloc8/src/platform/linux/linux_threads_glibc234.cpp
// Exports the pthread_create interposer at GLIBC_2.34 as well.
//
// glibc 2.34 moved pthread_create into libc at GLIBC_2.34, so binaries built
// since reference pthread_create@GLIBC_2.34. ld.so does not bind that to the
// base-version definition in linux_threads.cpp: without this export, every
// application thread bypassed alloc8's trampoline and never ran
// xxthread_init / xxthread_cleanup.
//
// Part of ALLOC8_THREAD_SOURCES; enabled by alloc8::interpose, which also
// supplies the version node (see glibc_symver.h for why this is a separate
// translation unit).

#ifndef __linux__
#error "This file is for Linux only"
#endif

#include <pthread.h>

#include "glibc_symver.h"

#ifdef ALLOC8_SYMVER_GLIBC_2_34
extern "C" {
  // Forwards to the base-version interposer (linux_threads.cpp), which this
  // library defines, so the call binds locally (-Bsymbolic).
  ALLOC8_GLIBC_SYMVER_FN("pthread_create@GLIBC_2.34")
  int alloc8_pthread_create_glibc234(pthread_t* thread, const pthread_attr_t* attr,
                                     void* (*start_routine)(void*), void* arg) {
    return pthread_create(thread, attr, start_routine, arg);
  }
  ALLOC8_GLIBC_SYMVER_ASM(alloc8_pthread_create_glibc234, "pthread_create@GLIBC_2.34")
}
#endif
