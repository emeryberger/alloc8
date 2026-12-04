// test_passthrough_apis.c - in passthrough mode every interposed allocation
// API must hand out libSystem memory.
//
// alloc8 puts a process in passthrough (ALLOC8_PASSTHROUGH=1, or the Firefox
// child-process names) so that it runs on libSystem alone; replace_free then
// forwards every pointer straight to libSystem's free. An entry point that
// still called the user allocator (replace_strdup, replace_aligned_alloc,
// replace_valloc did) produced pointers libSystem's free does not know:
// "BUG IN CLIENT OF LIBMALLOC: POINTER BEING FREED WAS NOT ALLOCATED" -- in
// libxpc's environment collection during libSystem_initializer, before main,
// with any allocator not layered on the system malloc (measured: libsmash).
//
// Run under DYLD_INSERT_LIBRARIES=<mmap_heap> with ALLOC8_PASSTHROUGH=1 (the
// heap's memory is not libSystem's). Every pointer must belong to a libSystem
// zone (malloc_zone_from_ptr != NULL) and free() must not abort.
#include <malloc/malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

static void check(const char* what, void* p) {
  if (!p) { printf("FAIL: %s returned NULL\n", what); failures++; return; }
  malloc_zone_t* z = malloc_zone_from_ptr(p);
  printf("%-16s %p zone=%s\n", what, p, z ? (malloc_get_zone_name(z) ? malloc_get_zone_name(z) : "?") : "NONE");
  if (!z) {
    printf("FAIL: %s pointer is not libSystem's (would abort in free)\n", what);
    failures++;
    return;  // do not free: libSystem would abort
  }
  free(p);
}

int main(void) {
  void* pm = NULL;
  check("malloc", malloc(40));
  check("calloc", calloc(3, 40));
  check("realloc", realloc(NULL, 72));
  check("strdup", strdup("alloc8 passthrough"));
  check("aligned_alloc", aligned_alloc(64, 128));
  check("valloc", valloc(100));
  if (posix_memalign(&pm, 64, 200) == 0) check("posix_memalign", pm);
  else { printf("FAIL: posix_memalign\n"); failures++; }
  if (failures) { printf("%d failure(s)\n", failures); return 1; }
  puts("PASS");
  return 0;
}
