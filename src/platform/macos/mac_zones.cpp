// alloc8/src/platform/macos/mac_zones.cpp
// macOS malloc_zone_t implementation
//
// This file is included by mac_wrapper.cpp
// Reference: Heap-Layers macwrapper.cpp by Emery Berger

#ifndef __APPLE__
#error "This file is for macOS only"
#endif

#include <atomic>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <signal.h>
#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>

// ─── ALLOCATION OWNERSHIP TABLE ───────────────────────────────────────────────
//
// We keep a (ptr -> size) entry for every pointer the user allocator returns.
// Two jobs:
//   1. Ownership probe. xxmalloc_usable_size and xxfree are unsafe to call on
//      pointers the user allocator did not issue (DieHard / Heap-Layers /
//      Hoard happily dereference whatever we pass). A non-zero size lookup
//      proves the user allocator owns the pointer; anything else routes back
//      to libSystem.
//   2. Size fallback. Some allocators (DieHard's CombineHeap) return 0 from
//      getSize even on pointers they validly issued, which breaks libobjc's
//      `malloc_size(cls) >= sizeof(objc_class)` class-realization assert. The
//      stored size is the source of truth when xxmalloc_usable_size returns 0.
//
// Storage: sharded open-addressed table, one mmap per shard, lazily allocated.
// Sharding is the key concurrency guard — without it, every alloc/free across
// every thread fights over the same atomic cache lines. With kShardCount = 256
// the home shard is selected by the high bits of the splitmix hash, so
// uncontended allocator paths spread across all shards.

namespace {
constexpr size_t kShardCount      = 256;
constexpr size_t kShardBuckets    = 1u << 14;     // 16 K slots / shard → 4 M total
constexpr size_t kShardMask       = kShardBuckets - 1;
constexpr size_t kShardProbeLimit = 64;

struct SizeEntry {
  std::atomic<uintptr_t> key;     // 0 = empty, kTombstone = deleted
  std::atomic<size_t>    value;
};
constexpr uintptr_t kTombstone = ~uintptr_t(0);

struct Shard {
  std::atomic<SizeEntry*> table{nullptr};
};

static Shard g_shards[kShardCount];

inline uint64_t splitmix64(uintptr_t p) {
  uint64_t x = static_cast<uint64_t>(p);
  x ^= x >> 30;
  x *= 0xbf58476d1ce4e5b9ULL;
  x ^= x >> 27;
  x *= 0x94d049bb133111ebULL;
  x ^= x >> 31;
  return x;
}

inline size_t shard_for(uint64_t h) { return (h >> 32) % kShardCount; }
inline size_t bucket_for(uint64_t h) { return h & kShardMask; }

static SizeEntry* ensure_shard_table(Shard& sh) {
  SizeEntry* t = sh.table.load(std::memory_order_acquire);
  if (t) return t;
  size_t bytes = kShardBuckets * sizeof(SizeEntry);
  void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANON, -1, 0);
  if (p == MAP_FAILED) return nullptr;
  SizeEntry* nt = reinterpret_cast<SizeEntry*>(p);
  SizeEntry* expected = nullptr;
  if (!sh.table.compare_exchange_strong(expected, nt,
                                        std::memory_order_acq_rel)) {
    munmap(p, bytes);
    return expected;
  }
  return nt;
}
}  // namespace

static void record_size(const void* ptr, size_t sz) {
  if (!ptr || !sz) return;
  uint64_t h = splitmix64(reinterpret_cast<uintptr_t>(ptr));
  Shard& sh = g_shards[shard_for(h)];
  SizeEntry* t = ensure_shard_table(sh);
  if (!t) return;
  uintptr_t key = reinterpret_cast<uintptr_t>(ptr);
  size_t home = bucket_for(h);
  for (size_t i = 0; i < kShardProbeLimit; ++i) {
    SizeEntry& e = t[(home + i) & kShardMask];
    uintptr_t k = e.key.load(std::memory_order_acquire);
    if (k == 0 || k == kTombstone || k == key) {
      uintptr_t expect = k;
      if (e.key.compare_exchange_strong(expect, key,
                                        std::memory_order_acq_rel)) {
        e.value.store(sz, std::memory_order_release);
        return;
      }
      --i;  // someone else took the slot; retry the same index
    }
  }
  // Shard saturated within probe window. Don't overwrite — losing an entry
  // means a future malloc_size returns 0 and libobjc aborts. We choose to
  // accept the (rare) untracked allocation; the same pointer will get a
  // best-effort `1` from owned_size() once we can't find it.
}

static size_t lookup_size(const void* ptr) {
  if (!ptr) return 0;
  uint64_t h = splitmix64(reinterpret_cast<uintptr_t>(ptr));
  Shard& sh = g_shards[shard_for(h)];
  SizeEntry* t = sh.table.load(std::memory_order_acquire);
  if (!t) return 0;
  uintptr_t key = reinterpret_cast<uintptr_t>(ptr);
  size_t home = bucket_for(h);
  for (size_t i = 0; i < kShardProbeLimit; ++i) {
    SizeEntry& e = t[(home + i) & kShardMask];
    uintptr_t k = e.key.load(std::memory_order_acquire);
    if (k == 0) return 0;
    if (k == key) return e.value.load(std::memory_order_acquire);
  }
  return 0;
}

static void forget_size(const void* ptr) {
  if (!ptr) return;
  uint64_t h = splitmix64(reinterpret_cast<uintptr_t>(ptr));
  Shard& sh = g_shards[shard_for(h)];
  SizeEntry* t = sh.table.load(std::memory_order_acquire);
  if (!t) return;
  uintptr_t key = reinterpret_cast<uintptr_t>(ptr);
  size_t home = bucket_for(h);
  for (size_t i = 0; i < kShardProbeLimit; ++i) {
    SizeEntry& e = t[(home + i) & kShardMask];
    uintptr_t k = e.key.load(std::memory_order_acquire);
    if (k == 0) return;
    if (k == key) {
      e.key.store(kTombstone, std::memory_order_release);
      return;
    }
  }
}

// Ownership probe = "we have a non-zero size record for this pointer".
// No coarser bitmap layer because that produced false positives whenever
// libsystem and the user allocator shared a memory region — DieHard's
// internal STL containers got fed libsystem pointers and corrupted state.
static inline bool maybe_owned(const void* ptr) {
  return lookup_size(ptr) != 0;
}

static inline void mark_owned(const void* ptr, size_t sz) {
  record_size(ptr, sz);
}

// ─── DEFAULT ZONE ─────────────────────────────────────────────────────────────

static const char* theOneTrueZoneName = "alloc8DefaultZone";

static bool initializeZone(malloc_zone_t& zone);

static malloc_zone_t* getDefaultZone() {
  static malloc_zone_t theDefaultZone;
  static bool initialized = initializeZone(theDefaultZone);
  (void)initialized;
  return &theDefaultZone;
}

// ─── LIBSYSTEM ZONE CAPTURE (foreign-pointer routing) ─────────────────────────
//
// Modern libobjc / CoreFoundation validate heap pointers via malloc_size() and
// expect a non-zero size for any pointer they hold. Many of those pointers are
// allocated through libSystem-internal paths that DYLD interposition cannot
// see (intra-libSystem calls bypass __DATA,__interpose). When such a pointer
// later flows back through an interposed entry point (malloc_size, free,
// realloc, malloc_zone_from_ptr), we must NOT hand it to the user allocator —
// the user allocator typically cannot recognize foreign pointers and will
// either return 0 (DieHard: triggers libobjc's "corrupt data pointer" abort)
// or dereference garbage (Hoard: PAC-auth SIGSEGV).
//
// To route foreign pointers correctly we keep a captured pointer to libSystem's
// real default zone and ask it first. Each malloc_zone_t carries a `size`
// callback that returns 0 for pointers it does not own — this is the canonical
// safe ownership probe.

// Lazy because we may be called from an interposer before our constructor
// has run (e.g., during a system framework's own dyld initializer chain).
// std::atomic-on-pointer is the entire synchronization budget — capture is
// idempotent and the only racy scenario is two threads doing the same scan.
#include <atomic>

using ZoneFromPtrFn = malloc_zone_t* (*)(const void*);

static ZoneFromPtrFn resolve_libsystem_zone_from_ptr();

// Sentinel meaning "we already tried to resolve and it's unavailable."
static ZoneFromPtrFn const kZoneFromPtrUnavailable =
    reinterpret_cast<ZoneFromPtrFn>(uintptr_t{1});

static std::atomic<ZoneFromPtrFn> g_libsystem_zone_from_ptr{nullptr};

// Returns the libSystem zone that owns ptr (default, helper, scalable,
// purgeable, …) or nullptr if no libSystem zone owns it. Probes via
// libSystem's own malloc_zone_from_ptr, which walks every registered libSystem
// zone and asks each one's size callback. We never register our own zone, so a
// non-null return is guaranteed to be a libSystem zone — exactly the routing
// signal we need to keep foreign pointers out of the user allocator.
static inline malloc_zone_t* libsystem_zone_for(const void* ptr) {
  if (!ptr) return nullptr;
  ZoneFromPtrFn fn = g_libsystem_zone_from_ptr.load(std::memory_order_acquire);
  if (!fn) {
    fn = resolve_libsystem_zone_from_ptr();
    g_libsystem_zone_from_ptr.store(fn ? fn : kZoneFromPtrUnavailable,
                                    std::memory_order_release);
    if (!fn) fn = kZoneFromPtrUnavailable;
  }
  if (fn == kZoneFromPtrUnavailable) return nullptr;
  malloc_zone_t* z = fn(ptr);
  // Once our zone is registered (see alloc8_promote_zone), libSystem's walk
  // can find it; callers of this helper want a *libSystem* zone only.
  return z == getDefaultZone() ? nullptr : z;
}

// True once alloc8's zone has been registered with libmalloc and promoted to
// be the default zone (malloc_zones[0]). See alloc8_promote_zone().
static std::atomic<bool> g_zone_promoted{false};

// libSystem's default zone as it was before promotion. Requests that the user
// allocator itself makes for "system" memory are served from here.
static malloc_zone_t* g_sys_zone = nullptr;

// [lo, hi) of the __TEXT of our own image (alloc8 + the user allocator, which
// are always linked into one dylib) and of libsystem_malloc.
static uintptr_t g_self_lo = 0, g_self_hi = 0;
static uintptr_t g_libmalloc_lo = 0, g_libmalloc_hi = 0;
// libdyld: allocates thread-local variable storage (_tlv_get_addr ->
// instantiateVariable -> malloc) the first time a thread touches a TLV. The
// user allocator (and alloc8's caller-RA hint) use TLVs, so serving those
// allocations from the user allocator recurses on every new thread.
static uintptr_t g_libdyld_lo = 0, g_libdyld_hi = 0;
// Exported by libdyld (any symbol in it would do; used only to find its range).
extern "C" void _tlv_atexit(void (*)(void*), void*);

static void text_range_of(const void* addr, uintptr_t& lo, uintptr_t& hi) {
  Dl_info info;
  if (!dladdr(addr, &info) || !info.dli_fbase) return;
  auto* hdr = static_cast<const struct mach_header_64*>(info.dli_fbase);
  unsigned long size = 0;
  uint8_t* text = getsegmentdata(hdr, "__TEXT", &size);
  if (!text || !size) return;
  lo = reinterpret_cast<uintptr_t>(text);
  hi = lo + size;
}

static inline uintptr_t strip_pac(uintptr_t ra) {
  return ra & 0x0000007FFFFFFFFFull;  // drop PAC / TBI bits (47-bit user VA)
}

// Called from our zone callbacks, which are only reached through libmalloc's
// dispatch. Returns true when the request must be served by the original
// system zone: it comes from our own image (see below) or from libdyld's TLV
// setup.
//
// dispatch (malloc(), malloc_zone_malloc(), ...). Walk up past libmalloc's own
// frames to the first caller outside it. If that caller is our own image, the
// user allocator (or alloc8's passthrough) is asking libSystem for memory —
// e.g. SimpleHeap's real_malloc or smash's g_system_alloc — and must get the
// original system zone, not itself (infinite recursion). Every other caller
// (libSystem internals, SQLite, CoreFoundation, ...) gets the user allocator.
// macOS always keeps frame pointers, so the walk is a few loads.
__attribute__((noinline))
static bool zone_call_from_self() {
  if (!g_self_lo) return false;
  auto** fp = static_cast<void**>(__builtin_frame_address(0));
  // fp[0] = caller's frame record, fp[1] = return address. Skip our own
  // frames (this helper + the zone callback), then libmalloc's.
  for (int depth = 0; fp && depth < 12; ++depth) {
    uintptr_t ra = strip_pac(reinterpret_cast<uintptr_t>(fp[1]));
    bool in_self = ra >= g_self_lo && ra < g_self_hi;
    bool in_libmalloc = ra >= g_libmalloc_lo && ra < g_libmalloc_hi;
    if (depth >= 1 && !in_self && !in_libmalloc)
      return ra >= g_libdyld_lo && ra < g_libdyld_hi;
    if (depth >= 2 && in_self) {
      // Our image again, above at least one libmalloc frame: a self call.
      return true;
    }
    auto** next = static_cast<void**>(fp[0]);
    if (next <= fp) break;  // frame chain must grow upward
    fp = next;
  }
  return false;
}

// Resolve libSystem's default malloc zone, bypassing our own interposers.
//
// dyld processes __DATA,__interpose entries before running our constructors,
// so by the time we run, calls to malloc_default_zone() are already routed
// to replace_malloc_default_zone() — including symbol lookups via
// dlsym(RTLD_DEFAULT/handle, "malloc_default_zone"), which return our wrapper.
//
// To recover the real libsystem function pointer, we scan our own image's
// __interpose section. Each entry is a (replacement, original) pair where
// `original` was bound by the static linker to libsystem's actual
// malloc_default_zone — that pointer is *not* rewritten by dyld at load time.
// On ARM64e the section lives in __AUTH_CONST instead of __DATA.
static void* find_interpose_original(void* replacement) {
  // Modern toolchains place __interpose in __DATA_CONST; older ones use __DATA;
  // ARM64e uses __AUTH_CONST. Check all three.
  static const char* segments[] = {"__DATA_CONST", "__AUTH_CONST", "__DATA"};
  uint32_t n = _dyld_image_count();
  for (uint32_t i = 0; i < n; i++) {
    auto* hdr = reinterpret_cast<const struct mach_header_64*>(
        _dyld_get_image_header(i));
    if (!hdr) continue;
    for (auto* seg : segments) {
      unsigned long sz = 0;
      auto* data = getsectiondata(hdr, seg, "__interpose", &sz);
      if (!data || sz == 0) continue;
      size_t count = sz / (2 * sizeof(void*));
      auto* entries = reinterpret_cast<void* const*>(data);
      for (size_t j = 0; j < count; j++) {
        if (entries[j * 2] == replacement) {
          return entries[j * 2 + 1];
        }
      }
    }
  }
  return nullptr;
}

extern "C" malloc_zone_t* replace_malloc_zone_from_ptr(const void*);

static ZoneFromPtrFn resolve_libsystem_zone_from_ptr() {
  auto fn = reinterpret_cast<ZoneFromPtrFn>(
      find_interpose_original(reinterpret_cast<void*>(&replace_malloc_zone_from_ptr)));
  if (getenv("ALLOC8_DEBUG")) {
    fprintf(stderr, "[alloc8] resolve_libsystem_zone_from_ptr: replace=%p orig=%p\n",
            (void*)&replace_malloc_zone_from_ptr, (void*)fn);
  }
  return fn;
}

// ─── PASSTHROUGH MODE ─────────────────────────────────────────────────────────
//
// Firefox child processes (plugin-container, Nightly GPU Helper, ...) run
// libsandbox's scheme parser during sandbox profile compilation. That parser
// uses its own libSystem malloc zones; if our interposers (or any user
// allocator we route through) get involved, libsandbox aborts with
// "BUG IN CLIENT OF LIBMALLOC: POINTER BEING FREED WAS NOT ALLOCATED".
//
// We therefore detect Firefox child processes at constructor time and switch
// alloc8 into "passthrough" mode: every replace_* entry point becomes a thin
// trampoline to libSystem's real implementation, captured via the same
// __interpose-section scan we use for malloc_zone_from_ptr. The user
// allocator (Hoard / DieHard / smash / ...) is never called in those
// processes; the parent firefox process keeps using it as before.
//
// Override with ALLOC8_PASSTHROUGH=0 (force off) or ALLOC8_PASSTHROUGH=1
// (force on) for debugging.

extern "C" {
  void* replace_malloc(size_t);
  void  replace_free(void*);
  void* replace_calloc(size_t, size_t);
  void* replace_realloc(void*, size_t);
  int   replace_posix_memalign(void**, size_t, size_t);
  size_t replace_malloc_usable_size(void*);
}

bool   g_passthrough = false;
void* (*g_sys_malloc)(size_t)                      = nullptr;
void  (*g_sys_free)(void*)                         = nullptr;
void* (*g_sys_calloc)(size_t, size_t)              = nullptr;
void* (*g_sys_realloc)(void*, size_t)              = nullptr;
int   (*g_sys_posix_memalign)(void**, size_t, size_t) = nullptr;
size_t(*g_sys_malloc_size)(const void*)            = nullptr;

// Detected once, on the first interposed allocator call. We can't rely on a
// constructor for this — system constructors at the default priority start
// allocating before our priority-101 init runs, so we'd already have routed
// some allocations through the user allocator by the time we know we should
// be in passthrough. Once `g_init_state` is INIT_DONE, the values above are
// stable.
namespace {
constexpr int INIT_PENDING  = 0;
constexpr int INIT_RUNNING  = 1;
constexpr int INIT_DONE     = 2;
}
std::atomic<int> g_init_state{INIT_PENDING};

// Single hot-path gate. True only when init is DONE *and* we are not in
// passthrough *and* stats are off -- i.e. exactly when an interposed call can
// go straight to the user allocator with no bookkeeping at all.
//
// This lets every replace_* entry make ONE acquire load instead of three
// separate checks (init state, passthrough, stats), each of which was paid on
// every malloc and free. The release/acquire pair is unchanged: g_fast is
// published with release AFTER everything above it, so any thread that reads
// it true has also seen the captured g_sys_* pointers, g_passthrough and the
// zone table. When it is false the call takes the original slow path, which
// still does ensure_init() and re-checks passthrough/stats -- so passthrough
// and ALLOC8_STATS keep working exactly as before, just off the fast path.
std::atomic<bool> g_fast{false};

// Counters. Bumped from every replace_* entry point so we can prove the user
// allocator is being exercised (vs. silently passthrough'd to libSystem).
// Enabled only when ALLOC8_STATS is set in the environment, to avoid the
// per-call atomic write in normal use.
std::atomic<bool>     g_stats_enabled{false};
std::atomic<uint64_t> g_count_malloc_user{0};
std::atomic<uint64_t> g_count_malloc_pass{0};
std::atomic<uint64_t> g_count_calloc_user{0};
std::atomic<uint64_t> g_count_calloc_pass{0};
std::atomic<uint64_t> g_count_realloc_user{0};
std::atomic<uint64_t> g_count_realloc_pass{0};
std::atomic<uint64_t> g_count_memalign_user{0};
std::atomic<uint64_t> g_count_memalign_pass{0};
std::atomic<uint64_t> g_count_free_user{0};
std::atomic<uint64_t> g_count_free_pass{0};
std::atomic<uint64_t> g_count_free_libsys{0};
std::atomic<uint64_t> g_count_free_dropped{0};
std::atomic<uint64_t> g_count_size_user{0};
std::atomic<uint64_t> g_count_size_libsys{0};
std::atomic<uint64_t> g_count_size_pass{0};

// Allocation-size histogram. Bucket b counts requests where the requested
// size falls in [2^b, 2^(b+1)). Bucket 0 includes zero-size requests. 32
// buckets cover 1 byte through 4 GB, plenty for any realistic allocator.
constexpr int kHistBuckets = 32;
std::atomic<uint64_t> g_size_hist[kHistBuckets]{};

static bool detect_passthrough() {
  if (const char* env = getenv("ALLOC8_PASSTHROUGH")) {
    if (env[0] == '0') return false;
    if (env[0] == '1') return true;
  }
  // Auto-detect Firefox child processes. The parent is `firefox`; children
  // are `plugin-container` or "Nightly XXX Helper" launched via the .app
  // helper bundles.
  const char* prog = getprogname();
  if (!prog) return false;
  static const char* const kChildren[] = {
    "plugin-container",
    "Nightly GPU Helper",
    "Nightly Media Plugin Helper",
    "Nightly Security Module Helper",
  };
  for (auto* p : kChildren) {
    size_t n = 0; while (p[n]) ++n;
    size_t m = 0; while (prog[m]) ++m;
    if (m >= n) {
      bool eq = true;
      for (size_t i = 0; i < n; ++i) if (p[i] != prog[i]) { eq = false; break; }
      if (eq) return true;
    }
  }
  return false;
}

static void capture_system_allocs() {
  using MFn = void* (*)(size_t);
  using FFn = void  (*)(void*);
  using CFn = void* (*)(size_t, size_t);
  using RFn = void* (*)(void*, size_t);
  using PFn = int   (*)(void**, size_t, size_t);
  using SFn = size_t(*)(const void*);
  g_sys_malloc  = reinterpret_cast<MFn>(find_interpose_original(reinterpret_cast<void*>(&replace_malloc)));
  g_sys_free    = reinterpret_cast<FFn>(find_interpose_original(reinterpret_cast<void*>(&replace_free)));
  g_sys_calloc  = reinterpret_cast<CFn>(find_interpose_original(reinterpret_cast<void*>(&replace_calloc)));
  g_sys_realloc = reinterpret_cast<RFn>(find_interpose_original(reinterpret_cast<void*>(&replace_realloc)));
  g_sys_posix_memalign = reinterpret_cast<PFn>(find_interpose_original(reinterpret_cast<void*>(&replace_posix_memalign)));
  g_sys_malloc_size    = reinterpret_cast<SFn>(find_interpose_original(reinterpret_cast<void*>(&replace_malloc_usable_size)));
}

// Force zone initialization very early during library load.
// Priority 101 runs after basic C++ runtime setup (priority ~100) but before
// most other constructors. This ensures the zone is ready before dyld triggers
// any interposed malloc calls.
extern "C" void alloc8_dump_stats(int);

// Initialize the libSystem-zone capture, the system-malloc function table,
// and the passthrough flag. Idempotent — the first caller wins; later callers
// spin until INIT_DONE so they observe the captured pointers.
static void alloc8_init_once() {
  int expected = INIT_PENDING;
  if (g_init_state.compare_exchange_strong(expected, INIT_RUNNING,
                                           std::memory_order_acq_rel)) {
    (void)getDefaultZone();
    if (auto fn = resolve_libsystem_zone_from_ptr()) {
      g_libsystem_zone_from_ptr.store(fn, std::memory_order_release);
    }
    capture_system_allocs();
    g_passthrough = detect_passthrough();
    g_stats_enabled.store(getenv("ALLOC8_STATS") != nullptr,
                          std::memory_order_release);
    if (g_passthrough && getenv("ALLOC8_DEBUG")) {
      fprintf(stderr, "[alloc8] passthrough enabled for proc=%s\n",
              getprogname() ? getprogname() : "?");
    }
    g_init_state.store(INIT_DONE, std::memory_order_release);
    // Publish the fast gate LAST, with release: readers that observe it true
    // are guaranteed to see everything above.
    g_fast.store(!g_passthrough &&
                 !g_stats_enabled.load(std::memory_order_relaxed),
                 std::memory_order_release);
  } else {
    while (g_init_state.load(std::memory_order_acquire) != INIT_DONE) {
      // Spin: another thread is initializing. Allocator interposers may be
      // called concurrently from multiple dyld constructors.
    }
  }
}

// Children inherit DYLD_INSERT_LIBRARIES by default, like LD_PRELOAD on
// Linux: an exec'd child (sh -c, a Python subprocess, clang -> ld, git's
// helpers) loads the allocator too, unless it is a SIP-restricted or
// hardened-runtime binary, for which dyld ignores DYLD_* regardless.
//
// alloc8 used to unsetenv DYLD_INSERT_LIBRARIES here, because Firefox child
// processes aborted with "BUG IN CLIENT OF LIBMALLOC: POINTER BEING FREED WAS
// NOT ALLOCATED" while libsandbox compiled their sandbox profile in early
// init. That predates the registered default-zone takeover below, which
// lets libmalloc's pointer->zone lookups find the right zone for every
// pointer. Firefox's own children are still put in passthrough by name
// (detect_passthrough); Firefox itself has not been re-tested. Measured on macOS 26
// (arm64/arm64e) with injection left on: bash, Python, clang -> ld, git and
// its helpers, osascript, mdls, security, codesign and swift-frontend run
// cleanly as injected children, as do children that call sandbox_init() or
// carry the app-sandbox entitlement (tests/test_child_inherit.c).
//
// The strip was also harmful: removing DYLD_INSERT_LIBRARIES in an injected
// app-sandboxed process makes its exec'd children die with SIGTRAP in
// libsecinit (SYSCALL_SET_USERLAND_PROFILE). The parent's sandbox was set
// up with the dylib inserted, and the likely cause is that an uninjected
// child's profile no longer matches the one it inherits. Not stripping
// avoids it.
//
// ALLOC8_STRIP=1 restores the old behavior: drop DYLD_INSERT_LIBRARIES so
// only this process is instrumented. ALLOC8_NO_STRIP=1, the old opt-out, is
// still accepted and overrides ALLOC8_STRIP.
__attribute__((constructor(102)))
static void alloc8_strip_dyld_for_children() {
  const char* strip = getenv("ALLOC8_STRIP");
  if (!strip || strip[0] != '1') return;
  if (getenv("ALLOC8_NO_STRIP")) return;
  if (detect_passthrough()) return;  // we ARE a child; nothing to do
  unsetenv("DYLD_INSERT_LIBRARIES");
}

// ─── DEFAULT-ZONE TAKEOVER ────────────────────────────────────────────────────
//
// Symbol interposition catches malloc/free/... calls that cross an image
// boundary, but not code that allocates through the zone API: SQLite's
// amalgamation on macOS calls malloc_zone_malloc(malloc_default_zone(), n),
// CoreFoundation and libobjc allocate through zones, and libSystem's own
// internal malloc() calls never reach our interposers at all.
//
// So, like mimalloc, jemalloc and Firefox's mozjemalloc, we register a real
// zone with libmalloc and promote it to malloc_zones[0]. malloc_default_zone()
// returns libmalloc's virtual default zone, which forwards to zones[0], so all
// default-zone traffic now reaches the user allocator, and libmalloc's own
// pointer->zone lookups (free, malloc_size, malloc_zone_from_ptr) find our
// zone for our pointers via its size() callback. Pointers allocated before
// promotion stay with libSystem's zones, which remain registered.
//
// Earlier alloc8 versions interposed malloc_default_zone() to return an
// *unregistered* zone; libmalloc did not know about it and libsandbox aborted.
// Registration is the difference.
//
// Opt out with ALLOC8_ZONE=0. Skipped in passthrough mode.
static void alloc8_promote_zone() {
  if (g_passthrough) return;
  if (const char* env = getenv("ALLOC8_ZONE"))
    if (env[0] == '0') return;
  malloc_zone_t* ours = getDefaultZone();
  vm_address_t* zones = nullptr;
  unsigned count = 0;
  if (malloc_get_all_zones(mach_task_self(), nullptr, &zones, &count) != KERN_SUCCESS ||
      count == 0)
    return;
  malloc_zone_t* dflt = reinterpret_cast<malloc_zone_t*>(zones[0]);
  g_sys_zone = dflt;
  text_range_of(reinterpret_cast<const void*>(&alloc8_promote_zone), g_self_lo, g_self_hi);
  text_range_of(reinterpret_cast<const void*>(&malloc_zone_register), g_libmalloc_lo, g_libmalloc_hi);
  text_range_of(reinterpret_cast<const void*>(&_tlv_atexit), g_libdyld_lo, g_libdyld_hi);
  if (!g_self_lo || !g_libmalloc_lo || !g_libdyld_lo) return;  // cannot classify callers: stay off
  // Creating the purgeable zone lazily later could otherwise put it first.
  malloc_zone_t* purgeable = malloc_default_purgeable_zone();
  malloc_zone_register(ours);
  // Unregistering and re-registering the current default moves it to the end
  // of the list; repeat until ours is first (the same dance as jemalloc's
  // zone_promote). Bounded so a hostile layout cannot loop forever.
  for (int tries = 0; tries < 16; ++tries) {
    malloc_zone_unregister(dflt);
    malloc_zone_register(dflt);
    if (purgeable && purgeable != dflt) {
      malloc_zone_unregister(purgeable);
      malloc_zone_register(purgeable);
    }
    if (malloc_get_all_zones(mach_task_self(), nullptr, &zones, &count) != KERN_SUCCESS ||
        count == 0)
      break;
    dflt = reinterpret_cast<malloc_zone_t*>(zones[0]);
    if (dflt == ours) {
      g_zone_promoted.store(true, std::memory_order_release);
      break;
    }
  }
  if (getenv("ALLOC8_DEBUG")) {
    fprintf(stderr, "[alloc8] default-zone takeover: %s (zones=%u)\n",
            g_zone_promoted.load() ? "promoted" : "FAILED", count);
  }
}

__attribute__((constructor(101)))
static void alloc8_early_zone_init() {
  alloc8_init_once();
  alloc8_promote_zone();
}

// Bump the histogram bucket for a size argument. Called on every malloc /
// calloc / realloc / posix_memalign that lands in the user allocator (we
// don't care about the size of pointers we passthrough or free, since those
// don't tell us anything about the user allocator's load).
extern "C" void alloc8_record_alloc_size(size_t sz) {
  if (!g_stats_enabled.load(std::memory_order_relaxed)) return;
  int b = (sz <= 1) ? 0 : (63 - __builtin_clzll(sz));
  if (b < 0) b = 0;
  if (b >= kHistBuckets) b = kHistBuckets - 1;
  g_size_hist[b].fetch_add(1, std::memory_order_relaxed);
}

extern "C" void alloc8_dump_stats(int /*sig*/) {
  if (!g_stats_enabled.load(std::memory_order_acquire)) return;
  auto load = [](std::atomic<uint64_t>& a) {
    return a.load(std::memory_order_relaxed);
  };
  uint64_t mu = load(g_count_malloc_user),    mp = load(g_count_malloc_pass);
  uint64_t cu = load(g_count_calloc_user),    cp = load(g_count_calloc_pass);
  uint64_t ru = load(g_count_realloc_user),   rp = load(g_count_realloc_pass);
  uint64_t au = load(g_count_memalign_user),  ap = load(g_count_memalign_pass);
  uint64_t fu = load(g_count_free_user),      fp = load(g_count_free_pass);
  uint64_t fl = load(g_count_free_libsys),    fd = load(g_count_free_dropped);
  uint64_t su = load(g_count_size_user);
  uint64_t sl = load(g_count_size_libsys),    sp = load(g_count_size_pass);
  uint64_t total_user = mu + cu + ru + au + fu + su;
  uint64_t total_pass = mp + cp + rp + ap + fp + sp;
  fprintf(stderr,
    "\n=== alloc8 stats (proc=%s, pid=%d, passthrough=%d) ===\n"
    "  malloc:           %12llu user  %12llu passthrough\n"
    "  calloc:           %12llu user  %12llu passthrough\n"
    "  realloc:          %12llu user  %12llu passthrough\n"
    "  posix_memalign:   %12llu user  %12llu passthrough\n"
    "  free:             %12llu user  %12llu passthrough\n"
    "  free → libSystem: %12llu  free dropped (foreign): %llu\n"
    "  malloc_size:      %12llu user  %12llu libSystem  %12llu passthrough\n"
    "  --------------------------------------------------\n"
    "  total user-allocator calls:     %llu\n"
    "  total passthrough calls:        %llu\n",
    getprogname() ? getprogname() : "?", (int)getpid(), (int)g_passthrough,
    (unsigned long long)mu, (unsigned long long)mp,
    (unsigned long long)cu, (unsigned long long)cp,
    (unsigned long long)ru, (unsigned long long)rp,
    (unsigned long long)au, (unsigned long long)ap,
    (unsigned long long)fu, (unsigned long long)fp,
    (unsigned long long)fl, (unsigned long long)fd,
    (unsigned long long)su, (unsigned long long)sl, (unsigned long long)sp,
    (unsigned long long)total_user, (unsigned long long)total_pass);

  // Histogram of requested sizes (user-allocator path only). Skip leading
  // and trailing empty buckets to keep the table compact.
  uint64_t hist[kHistBuckets];
  uint64_t hist_total = 0;
  int first = -1, last = -1;
  for (int i = 0; i < kHistBuckets; ++i) {
    hist[i] = g_size_hist[i].load(std::memory_order_relaxed);
    hist_total += hist[i];
    if (hist[i]) {
      if (first < 0) first = i;
      last = i;
    }
  }
  if (hist_total > 0) {
    fprintf(stderr,
      "  --------------------------------------------------\n"
      "  alloc-size histogram (request size at malloc/calloc/realloc/memalign):\n");
    for (int i = first; i <= last; ++i) {
      if (hist[i] == 0) continue;
      // Bucket i spans [2^i, 2^(i+1)).  Bucket 0 is "≤1 byte".
      char range[64];
      if (i == 0) {
        snprintf(range, sizeof(range), "          ≤ 1 B");
      } else if (i < 10) {
        snprintf(range, sizeof(range), "  %4llu B – %4llu B",
                 (unsigned long long)(1ULL << i),
                 (unsigned long long)((1ULL << (i + 1)) - 1));
      } else if (i < 20) {
        snprintf(range, sizeof(range), " %4llu KB – %4llu KB",
                 (unsigned long long)(1ULL << (i - 10)),
                 (unsigned long long)((1ULL << (i + 1 - 10)) - 1));
      } else if (i < 30) {
        snprintf(range, sizeof(range), " %4llu MB – %4llu MB",
                 (unsigned long long)(1ULL << (i - 20)),
                 (unsigned long long)((1ULL << (i + 1 - 20)) - 1));
      } else {
        snprintf(range, sizeof(range), " %4llu GB+",
                 (unsigned long long)(1ULL << (i - 30)));
      }
      double pct = 100.0 * (double)hist[i] / (double)hist_total;
      // Crude bar chart: one '#' per ~2.5%.
      char bar[42] = {0};
      int bars = (int)(pct / 2.5);
      if (bars > 40) bars = 40;
      for (int j = 0; j < bars; ++j) bar[j] = '#';
      fprintf(stderr, "  %s  %12llu  %5.1f%%  %s\n",
              range, (unsigned long long)hist[i], pct, bar);
    }
    fprintf(stderr, "  total sized requests: %llu\n",
            (unsigned long long)hist_total);
  }
  fprintf(stderr, "===================================================\n");
}

// ─── ZONE FUNCTION IMPLEMENTATIONS ────────────────────────────────────────────

// Size of a pointer our zone does not own, as seen by a DIRECT caller of our
// size callback. libmalloc's virtual default zone (what malloc_default_zone()
// returns) forwards size/realloc/free straight to malloc_zones[0] — us, once
// promoted — without an ownership lookup, and its size forwarder is a tail
// call, so the return address is the application's. SQLite's mem1.c is the
// canonical such caller: it allocates with malloc_zone_malloc(default_zone)
// and sizes blocks with default_zone->size(). Pointers our zone hands out but
// does not own (an allocator that passes some requests through to the system
// zone, e.g. smash's large-only mode) would otherwise size as 0, and SQLite's
// growOpArray() then spins forever (nOpAlloc = 0 / sizeof(Op)).
//
// libmalloc's own ownership walk (malloc_zone_from_ptr, free, malloc_size,
// realloc: find_registered_zone) calls us from inside libmalloc and must keep
// getting 0 for foreign pointers, or every system pointer would be attributed
// to our zone — and asking libsystem_zone_for() from there would recurse.
static size_t foreign_size_for_direct_caller(const void* ptr, void* ra_raw) {
  uintptr_t ra = strip_pac(reinterpret_cast<uintptr_t>(ra_raw));
  if (!g_libmalloc_lo || (ra >= g_libmalloc_lo && ra < g_libmalloc_hi)) return 0;
  // From here libmalloc's walk asks our callback again, but from inside
  // libmalloc, so it gets 0 and moves on to the zone that really owns ptr.
  malloc_zone_t* z = libsystem_zone_for(ptr);
  return z ? z->size(z, ptr) : 0;
}

extern "C" {

size_t replace_internal_malloc_zone_size(malloc_zone_t*, const void* ptr) {
  // This is OUR zone's size callback. Return non-zero ONLY if the pointer is
  // owned by the user allocator and we actually issued it (the bitmap proves
  // it). If libSystem owns it, return 0 so libSystem (not we) gets to satisfy
  // the query. If the bitmap doesn't recognize it, also return 0 — calling
  // xxmalloc_usable_size() on a non-issued pointer is undefined behavior.
  //
  // Do NOT consult libsystem_zone_for() here: once our zone is registered,
  // libSystem's malloc_zone_from_ptr walks the zone list (ours first) and
  // calls this very callback, so asking it would recurse. is_owned() is
  // precise on its own (the allocator's xxowns hook, or alloc8's size table).
  if (!ptr) return 0;
  if (!is_owned(ptr)) return foreign_size_for_direct_caller(ptr, __builtin_return_address(0));
  // A size query from our own image is the user allocator asking libSystem
  // about its backing memory (e.g. SimpleHeap wraps system malloc and calls
  // the real malloc_size). Answer 0 so libmalloc asks the next zone, which
  // really owns it; answering via xxmalloc_usable_size would recurse.
  // Only reached for owned pointers via libmalloc, never on the interposed
  // malloc_size path.
  if (g_zone_promoted.load(std::memory_order_relaxed) && zone_call_from_self()) return 0;
  size_t s = xxmalloc_usable_size((void*)ptr);
  if (s) return s;
  if (have_owns_hook()) return 1;  // owned but unsized; table is unused.
  s = lookup_size(ptr);
  return s ? s : 1;
}

malloc_zone_t* replace_malloc_create_zone(vm_size_t, unsigned) {
  return getDefaultZone();
}

malloc_zone_t* replace_malloc_default_zone() {
  return getDefaultZone();
}

malloc_zone_t* replace_malloc_default_purgeable_zone() {
  return getDefaultZone();
}

void replace_malloc_destroy_zone(malloc_zone_t*) {
  // NOP - we don't actually destroy zones
}

kern_return_t replace_malloc_get_all_zones(
    task_t,
    memory_reader_t,
    vm_address_t** addresses,
    unsigned* count) {
  *addresses = nullptr;
  *count = 0;
  return KERN_SUCCESS;
}

const char* replace_malloc_get_zone_name(malloc_zone_t* zone) {
  return zone->zone_name;
}

void replace_malloc_set_zone_name(malloc_zone_t*, const char*) {
  // NOP
}

int replace_malloc_jumpstart(int) {
  return 1;
}

// ─── ZONE ALLOCATION FUNCTIONS ────────────────────────────────────────────────

// Our zone's allocation callbacks. When the request comes from our own image
// (the user allocator asking libSystem for backing memory), serve it from the
// original system zone; see zone_call_from_self().
void* replace_malloc_zone_malloc(malloc_zone_t*, size_t size) {
  if (g_sys_zone && zone_call_from_self()) return g_sys_zone->malloc(g_sys_zone, size);
  return replace_malloc(size);
}

void* replace_malloc_zone_calloc(malloc_zone_t*, size_t count, size_t size) {
  if (g_sys_zone && zone_call_from_self()) return g_sys_zone->calloc(g_sys_zone, count, size);
  return replace_calloc(count, size);
}

void* replace_malloc_zone_realloc(malloc_zone_t*, void* ptr, size_t size) {
  // realloc() dispatches only to the zone that owns ptr (or to us for NULL),
  // but malloc_zone_realloc(malloc_default_zone(), p, n) forwards ANY p to us
  // (SQLite does this). replace_realloc routes foreign pointers itself, so
  // only the NULL-from-self case needs the system zone here.
  if (!ptr && g_sys_zone && zone_call_from_self()) return g_sys_zone->malloc(g_sys_zone, size);
  return replace_realloc(ptr, size);
}

void* replace_malloc_zone_valloc(malloc_zone_t*, size_t size) {
  if (g_sys_zone && zone_call_from_self()) return g_sys_zone->valloc(g_sys_zone, size);
  return replace_valloc(size);
}

void* replace_malloc_zone_memalign(malloc_zone_t*, size_t alignment, size_t size) {
  if (g_sys_zone && zone_call_from_self()) return g_sys_zone->memalign(g_sys_zone, alignment, size);
  return replace_memalign(alignment, size);
}

// Free a pointer that arrived through our zone. Once we are the default zone,
// libmalloc hands us frees for pointers it allocated before promotion (or
// through private zones), so check ownership first and route anything else to
// the libSystem zone that owns it. Unknown pointers are dropped, as in
// replace_free (libSystem would abort on them).
static void zone_free_ptr(void* ptr) {
  if (!ptr) return;
  if (is_owned(ptr)) {
    untrack_owned(ptr);
    xxfree(ptr);
    return;
  }
  if (malloc_zone_t* z = libsystem_zone_for(ptr)) z->free(z, ptr);
}

void replace_malloc_zone_free(malloc_zone_t*, void* ptr) {
  zone_free_ptr(ptr);
}

void replace_malloc_zone_free_definite_size(malloc_zone_t*, void* ptr, size_t sz) {
  if (!ptr) return;
  if (is_owned(ptr)) {
    // Ours: pass the size hint through so allocators that implement free_sized
    // can use the O(1) path; xxfree_sized falls back to xxfree internally.
    untrack_owned(ptr);
    xxfree_sized(ptr, sz);
    return;
  }
  // Foreign pointers go straight to their libSystem zone — we never owned them.
  if (malloc_zone_t* z = libsystem_zone_for(ptr)) {
    if (z->free_definite_size) z->free_definite_size(z, ptr, sz);
    else z->free(z, ptr);
  }
}

// ─── ZONE BATCH OPERATIONS ────────────────────────────────────────────────────

unsigned replace_malloc_zone_batch_malloc(
    malloc_zone_t*,
    size_t size,
    void** results,
    unsigned num_requested) {
  if (g_sys_zone && zone_call_from_self() && g_sys_zone->batch_malloc)
    return g_sys_zone->batch_malloc(g_sys_zone, size, results, num_requested);
  for (unsigned i = 0; i < num_requested; i++) {
    results[i] = replace_malloc(size);
    if (!results[i]) {
      return i;
    }
  }
  return num_requested;
}

void replace_malloc_zone_batch_free(
    malloc_zone_t*,
    void** to_be_freed,
    unsigned num) {
  for (unsigned i = 0; i < num; i++) {
    zone_free_ptr(to_be_freed[i]);
  }
}

// ─── ZONE INTROSPECTION ───────────────────────────────────────────────────────

bool replace_malloc_zone_check(malloc_zone_t*) {
  return true;
}

// Transparent passthrough: this exists only so the __interpose section has an
// entry pointing at libSystem's real malloc_zone_from_ptr (which we recover
// in libsystem_zone_for via the __interpose-section scan). Callers including
// libsandbox depend on the returned zone being a *real* libSystem zone, not
// our fiction — claiming our default zone for owned pointers caused
// libsystem free to abort during plugin-container sandbox compilation.
//
// Once our zone is registered and promoted (alloc8_promote_zone), libmalloc
// itself attributes our pointers to our zone, so answering with it keeps
// every caller consistent with libmalloc's own free()/malloc_size() routing.
malloc_zone_t* replace_malloc_zone_from_ptr(const void* ptr) {
  if (ptr && g_zone_promoted.load(std::memory_order_acquire) && is_owned(ptr))
    return getDefaultZone();
  return libsystem_zone_for(ptr);
}

void replace_malloc_zone_log(malloc_zone_t*, void*) {
  // NOP
}

void replace_malloc_zone_print(malloc_zone_t*, bool) {
  // NOP
}

void replace_malloc_zone_print_ptr_info(void*) {
  // NOP
}

void replace_malloc_zone_register(malloc_zone_t*) {
  // NOP
}

void replace_malloc_zone_unregister(malloc_zone_t*) {
  // NOP
}

} // extern "C"

// ─── ZONE INITIALIZATION ──────────────────────────────────────────────────────

// libmalloc calls force_lock/force_unlock/reinit_lock on every registered zone
// around fork(), and enumerator/statistics from leaks/heap/vmmap, so a
// registered zone must have a complete introspection table.
static kern_return_t zone_enumerator(task_t, void*, unsigned, vm_address_t,
                                     memory_reader_t, vm_range_recorder_t) {
  return KERN_SUCCESS;
}
static size_t zone_good_size(malloc_zone_t*, size_t size) { return size; }
static boolean_t zone_check(malloc_zone_t*) { return true; }
static void zone_print(malloc_zone_t*, boolean_t) {}
static void zone_log(malloc_zone_t*, void*) {}
static void zone_force_lock(malloc_zone_t*) {}
static void zone_force_unlock(malloc_zone_t*) {}
static void zone_reinit_lock(malloc_zone_t*) {}
static void zone_statistics(malloc_zone_t*, malloc_statistics_t* stats) {
  if (stats) *stats = malloc_statistics_t{};
}
static boolean_t zone_locked(malloc_zone_t*) { return false; }

static malloc_introspection_t* zoneIntrospection() {
  static malloc_introspection_t intro = [] {
    malloc_introspection_t i{};
    i.enumerator = zone_enumerator;
    i.good_size = zone_good_size;
    i.check = zone_check;
    i.print = zone_print;
    i.log = zone_log;
    i.force_lock = zone_force_lock;
    i.force_unlock = zone_force_unlock;
    i.statistics = zone_statistics;
    i.zone_locked = zone_locked;
    i.reinit_lock = zone_reinit_lock;
    return i;
  }();
  return &intro;
}

static bool initializeZone(malloc_zone_t& zone) {
  zone.size = replace_internal_malloc_zone_size;
  zone.malloc = replace_malloc_zone_malloc;
  zone.calloc = replace_malloc_zone_calloc;
  zone.valloc = replace_malloc_zone_valloc;
  zone.free = replace_malloc_zone_free;
  zone.realloc = replace_malloc_zone_realloc;
  zone.destroy = replace_malloc_destroy_zone;
  zone.zone_name = theOneTrueZoneName;
  zone.batch_malloc = replace_malloc_zone_batch_malloc;
  zone.batch_free = replace_malloc_zone_batch_free;
  zone.introspect = zoneIntrospection();
  // Version 9: introspection includes reinit_lock (called in the fork child).
  // We do not provide claimed_address (v10) or later callbacks.
  zone.version = 9;
  zone.memalign = replace_malloc_zone_memalign;

#if MAC_OS_X_VERSION_MAX_ALLOWED >= 1060
  zone.free_definite_size = replace_malloc_zone_free_definite_size;
  zone.pressure_relief = nullptr;
#endif

  return true;
}
