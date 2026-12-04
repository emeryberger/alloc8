// Exec'd children inherit the interposed allocator on macOS.
//
//   test_child_inherit inherit [--sandbox]   children must load the allocator
//   test_child_inherit strip                 children must not (ALLOC8_STRIP=1)
//
// Run under DYLD_INSERT_LIBRARIES with ALLOC8_TEST_PRELOAD set to the same
// dylib path. The parent checks that it is interposed, then starts itself as
// a child twice, once with posix_spawn and once with fork + execv, and each
// child reports through its exit status whether the allocator image is
// loaded and its malloc() lands in the alloc8 zone. Children allocate and
// free a mix of sizes, call into libxpc-backed APIs (getpwuid, notify), and
// with --sandbox enter a sandbox_init() sandbox before allocating, as
// Firefox's content processes do.
//
// The same source, linked with an embedded Info.plist and signed with the
// com.apple.security.app-sandbox entitlement, is the app-sandbox variant:
// libsecinit sandboxes every process during libSystem init. If the process
// is not sandboxed after start (the host cannot apply the app sandbox to an
// ad-hoc signed binary), the test skips with 77.
#include <mach-o/dyld.h>
#include <malloc/malloc.h>
#include <notify.h>
#include <pwd.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
int sandbox_init(const char* profile, uint64_t flags, char** errorbuf);
int sandbox_check(pid_t pid, const char* operation, int type, ...);

enum { kInjected = 0, kNotInjected = 10, kBroken = 20 };

static const char* base(const char* p) {
  const char* s = strrchr(p, '/');
  return s ? s + 1 : p;
}

// Is the preloaded allocator image mapped into this process?
static int allocator_loaded(void) {
  const char* want = getenv("ALLOC8_TEST_PRELOAD");
  if (!want || !*want) return 0;
  for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
    const char* name = _dyld_get_image_name(i);
    if (name && strcmp(base(name), base(want)) == 0) return 1;
  }
  return 0;
}

static int in_alloc8_zone(const void* p) {
  malloc_zone_t* z = malloc_zone_from_ptr(p);
  const char* name = z ? malloc_get_zone_name(z) : NULL;
  return name && strcmp(name, "alloc8DefaultZone") == 0;
}

static int takeover_expected(void) {
  const char* z = getenv("ALLOC8_ZONE");
  return !(z && z[0] == '0');
}

// Allocation work done in every process: a spread of sizes, a realloc
// chain, and libxpc-backed lookups. Returns 0 on success.
static int workload(void) {
  void* p[512];
  for (int i = 0; i < 512; ++i) {
    size_t sz = 1 + (size_t)(i * 97) % 9000;
    if (i % 64 == 0) sz = (size_t)1 << 20;
    p[i] = malloc(sz);
    if (!p[i]) return 1;
    memset(p[i], i & 0xff, sz < 64 ? sz : 64);
  }
  char* r = NULL;
  for (size_t n = 8; n < (1u << 18); n *= 2) {
    r = realloc(r, n);
    if (!r) return 1;
    r[n - 1] = 1;
  }
  free(r);
  for (int i = 0; i < 512; i += 2) free(p[i]);
  struct passwd* pw = getpwuid(getuid());
  int tok;
  notify_register_check("org.alloc8.test_child_inherit", &tok);
  for (int i = 1; i < 512; i += 2) free(p[i]);
  return pw ? 0 : 1;
}

static int child_main(int sandbox) {
  if (sandbox) {
    char* err = NULL;
    if (sandbox_init("(version 1)(allow default)(deny network-outbound (remote ip))", 0, &err)) {
      fprintf(stderr, "child: sandbox_init failed: %s\n", err ? err : "?");
      return kBroken;
    }
  }
  if (workload()) return kBroken;
  if (!allocator_loaded()) return kNotInjected;
  void* q = malloc(48);
  int ok = !takeover_expected() || in_alloc8_zone(q);
  free(q);
  if (!ok) {
    fprintf(stderr, "child: allocator loaded but malloc() is not in the alloc8 zone\n");
    return kBroken;
  }
  return kInjected;
}

static const char* describe(int status) {
  static char buf[64];
  if (WIFSIGNALED(status)) snprintf(buf, sizeof buf, "killed by signal %d", WTERMSIG(status));
  else if (WEXITSTATUS(status) == kInjected) snprintf(buf, sizeof buf, "injected");
  else if (WEXITSTATUS(status) == kNotInjected) snprintf(buf, sizeof buf, "not injected");
  else snprintf(buf, sizeof buf, "exit %d", WEXITSTATUS(status));
  return buf;
}

int main(int argc, char** argv) {
  int sandbox = 0, is_child = 0;
  const char* mode = "inherit";
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--child")) is_child = 1;
    else if (!strcmp(argv[i], "--sandbox")) sandbox = 1;
    else mode = argv[i];
  }
  if (is_child) return child_main(sandbox);

  int app_sandboxed = sandbox_check(getpid(), NULL, 0) == 1;
  if (strstr(base(argv[0]), "appsb") && !app_sandboxed) {
    printf("SKIP: app sandbox was not applied to this ad-hoc signed binary\n");
    return 77;
  }
  if (!allocator_loaded()) {
    fprintf(stderr, "FAIL: parent is not interposed (DYLD_INSERT_LIBRARIES / ALLOC8_TEST_PRELOAD)\n");
    return 1;
  }
  if (workload()) {
    fprintf(stderr, "FAIL: parent workload\n");
    return 1;
  }
  if (sandbox) {
    char* err = NULL;
    if (sandbox_init("(version 1)(allow default)(deny network-outbound (remote ip))", 0, &err)) {
      fprintf(stderr, "FAIL: sandbox_init: %s\n", err ? err : "?");
      return 1;
    }
  }
  int want = !strcmp(mode, "strip") ? kNotInjected : kInjected;

  char exe[4096];
  uint32_t esz = sizeof exe;
  if (_NSGetExecutablePath(exe, &esz)) return 1;
  char* cargv[] = {exe, "--child", sandbox ? "--sandbox" : NULL, NULL};
  int failures = 0;

  pid_t pid;
  int rc = posix_spawn(&pid, exe, NULL, NULL, cargv, environ);
  int status = 0;
  if (rc || waitpid(pid, &status, 0) != pid) {
    fprintf(stderr, "FAIL: posix_spawn: %s\n", strerror(rc));
    return 1;
  }
  printf("posix_spawn child: %s\n", describe(status));
  if (!WIFEXITED(status) || WEXITSTATUS(status) != want) ++failures;

  pid = fork();
  if (pid == 0) {
    execv(exe, cargv);
    _exit(127);
  }
  if (pid < 0 || waitpid(pid, &status, 0) != pid) {
    fprintf(stderr, "FAIL: fork/execv\n");
    return 1;
  }
  printf("fork+execv child: %s\n", describe(status));
  if (!WIFEXITED(status) || WEXITSTATUS(status) != want) ++failures;

  if (failures) {
    fprintf(stderr, "FAIL: expected children to be %s (mode=%s%s%s)\n",
            want == kInjected ? "injected" : "not injected", mode,
            sandbox ? ", sandbox_init" : "", app_sandboxed ? ", app sandbox" : "");
    return 1;
  }
  printf("PASS: mode=%s%s%s\n", mode, sandbox ? " sandbox_init" : "",
         app_sandboxed ? " app-sandbox" : "");
  return 0;
}
