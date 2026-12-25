cmake_minimum_required(VERSION 3.15)
project(alloc8
  VERSION 1.0.0
  LANGUAGES CXX C
  DESCRIPTION "Generic allocator interposition library"
)

# ─── DEFAULT BUILD TYPE ───────────────────────────────────────────────────────
# Default to Release build for optimal performance
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  message(STATUS "Setting build type to 'Release' as none was specified.")
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
  set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS "Debug" "Release" "MinSizeRel" "RelWithDebInfo")
endif()

# ─── OPTIONS ───────────────────────────────────────────────────────────────────
option(ALLOC8_BUILD_TESTS "Build alloc8 tests" OFF)
option(ALLOC8_BUILD_EXAMPLES "Build alloc8 examples" OFF)
option(ALLOC8_WINDOWS_USE_DETOURS "Use Microsoft Detours on Windows (recommended)" ON)
option(ALLOC8_WINDOWS_USE_SYSTEM_DETOURS "Use system-installed Detours instead of fetching" OFF)

set(ALLOC8_PREFIX "" CACHE STRING "Prefix for prefixed mode (e.g., 'hoard' -> hoard_malloc)")

# ─── PLATFORM DETECTION ────────────────────────────────────────────────────────
set(ALLOC8_PLATFORM_LINUX OFF)
set(ALLOC8_PLATFORM_MACOS OFF)
set(ALLOC8_PLATFORM_WINDOWS OFF)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(ALLOC8_PLATFORM_LINUX ON)
elseif(APPLE)
  set(ALLOC8_PLATFORM_MACOS ON)
elseif(WIN32)
  set(ALLOC8_PLATFORM_WINDOWS ON)
endif()

# ─── C++ STANDARD ──────────────────────────────────────────────────────────────
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# ─── COMPILER FLAGS ────────────────────────────────────────────────────────────
if(NOT WIN32)
  add_compile_options(
    -fvisibility=hidden
    -fno-builtin-malloc
    -fno-builtin-free
    -fno-builtin-realloc
    -fno-builtin-calloc
  )
endif()

# Enable LTO if supported
include(CheckIPOSupported)
check_ipo_supported(RESULT ipo_supported OUTPUT ipo_error)
if(ipo_supported)
  set(CMAKE_INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()

# ─── HEADER-ONLY INTERFACE LIBRARY ─────────────────────────────────────────────
add_library(alloc8_headers INTERFACE)
add_library(alloc8::headers ALIAS alloc8_headers)
target_include_directories(alloc8_headers INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>
)
target_compile_features(alloc8_headers INTERFACE cxx_std_20)

# ─── COMMON WRAPPER LIBRARY (OBJECT) ───────────────────────────────────────────
# On Windows, operator new/delete are hooked via Detours, not by redefining them.
# On Linux, gnu_wrapper.cpp already defines them.
if(WIN32 OR ALLOC8_PLATFORM_LINUX)
  add_library(alloc8_common OBJECT
    src/common/wrapper_common.cpp
  )
else()
  add_library(alloc8_common OBJECT
    src/common/wrapper_common.cpp
    src/common/new_delete.cpp
  )
endif()
target_link_libraries(alloc8_common PUBLIC alloc8_headers)
set_target_properties(alloc8_common PROPERTIES
  POSITION_INDEPENDENT_CODE ON
)

# ─── PLATFORM-SPECIFIC INTERPOSITION ───────────────────────────────────────────
if(ALLOC8_PLATFORM_LINUX)
  # Pick the GLIBC base version for the version script. The exported malloc
  # symbol must satisfy what application binaries request: on aarch64 the
  # earliest malloc version is GLIBC_2.17 (aarch64 ABI was added in 2.17), so
  # exporting at 2.2.5 leaves binaries' `malloc@GLIBC_2.17` requests unsatisfied
  # and ld.so silently binds them to libc — LD_PRELOAD never intercepts.
  if(NOT ALLOC8_GLIBC_BASE_VERSION)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
      set(ALLOC8_GLIBC_BASE_VERSION "GLIBC_2.17")
    else()
      set(ALLOC8_GLIBC_BASE_VERSION "GLIBC_2.2.5")
    endif()
  endif()
  set(ALLOC8_GLIBC_BASE_VERSION "${ALLOC8_GLIBC_BASE_VERSION}"
      CACHE INTERNAL "GLIBC base version for exported malloc/etc.")

  # aligned_alloc appeared in glibc 2.16, but a symbol version can never
  # precede the architecture's ABI baseline: on aarch64 (baseline 2.17)
  # binaries reference aligned_alloc@GLIBC_2.17, so exporting it under a
  # hardcoded GLIBC_2.16 node leaves those references unbound and ld.so
  # silently falls back to libc's aligned_alloc -- the resulting pointers
  # then get freed into the interposed allocator (crash or leak).
  # Export aligned_alloc at max(GLIBC_2.16, base version); when that is
  # the base version it must live in the base node (a second node with
  # the same version name would be a duplicate-definition error).
  string(REPLACE "GLIBC_" "" _alloc8_base_ver "${ALLOC8_GLIBC_BASE_VERSION}")
  if(_alloc8_base_ver VERSION_GREATER_EQUAL "2.16")
    set(ALLOC8_ALIGNED_ALLOC_IN_BASE "aligned_alloc;")
    set(ALLOC8_ALIGNED_ALLOC_NODE "")
  else()
    set(ALLOC8_ALIGNED_ALLOC_IN_BASE "")
    set(ALLOC8_ALIGNED_ALLOC_NODE "GLIBC_2.16 {\n  global:\n    aligned_alloc;\n} ${ALLOC8_GLIBC_BASE_VERSION};")
  endif()

  # Interposed entry points that glibc defines at a version newer than the
  # base. A binary linked against a glibc that has the newer version
  # references it (pthread_create@GLIBC_2.34 since glibc 2.34, when libpthread
  # moved into libc), and ld.so binds a versioned reference only to a
  # definition with that exact version: exported only at the base version,
  # the interposer is silently bypassed. So each such symbol gets a .symver
  # wrapper at the newer version (ALLOC8_SYMVER_GLIBC_x_y, see
  # glibc_versions.cpp / linux_threads_glibc234.cpp), keeping the base-version default
  # for older binaries. Versions at or below the base need no wrapper (and a
  # .symver to the base node itself is silently dropped by ld on aarch64).
  #   reallocarray        GLIBC_2.26
  #   pthread_create      GLIBC_2.34
  #   free_sized,
  #   free_aligned_sized  GLIBC_2.43
  # Consumers that link with their own version script instead of
  # alloc8::interpose get none of this unless they add
  # ${ALLOC8_GLIBC_SYMVER_DEFINITIONS} to their compile definitions and
  # define the matching nodes (with the alloc8_*_glibc* names) themselves.
  set(ALLOC8_GLIBC_SYMVER_NODES "")
  set(_alloc8_symver_defs "")
  set(_alloc8_prev_node "${ALLOC8_GLIBC_BASE_VERSION}")
  foreach(_ver_syms "2.26:alloc8_reallocarray_glibc226"
                    "2.34:alloc8_pthread_create_glibc234"
                    "2.43:alloc8_free_sized_glibc243,alloc8_free_aligned_sized_glibc243")
    string(REPLACE ":" ";" _vs "${_ver_syms}")
    list(GET _vs 0 _ver)
    list(GET _vs 1 _syms)
    if(_ver VERSION_GREATER _alloc8_base_ver)
      string(REPLACE "." "_" _ver_id "${_ver}")
      list(APPEND _alloc8_symver_defs "ALLOC8_SYMVER_GLIBC_${_ver_id}=1")
      string(REPLACE "," ";\n    " _syms "${_syms}")
      string(APPEND ALLOC8_GLIBC_SYMVER_NODES
        "GLIBC_${_ver} {\n  global:\n    ${_syms};\n} ${_alloc8_prev_node};\n\n")
      set(_alloc8_prev_node "GLIBC_${_ver}")
    endif()
  endforeach()
  set(ALLOC8_GLIBC_SYMVER_DEFINITIONS "${_alloc8_symver_defs}"
      CACHE INTERNAL "Compile definitions enabling alloc8's newer-GLIBC symbol exports")

  # Generate version script from template
  configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/linux/version_script.map.in
    ${CMAKE_CURRENT_BINARY_DIR}/version_script.map
    @ONLY
  )

  add_library(alloc8_interpose INTERFACE)
  add_library(alloc8::interpose ALIAS alloc8_interpose)

  # Store paths for users to include in their targets
  # The *_glibc* sources hold the newer-version exports; they compile to
  # nothing without ALLOC8_GLIBC_SYMVER_DEFINITIONS.
  set(ALLOC8_INTERPOSE_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/linux/gnu_wrapper.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/linux/glibc_versions.cpp
    CACHE INTERNAL "Platform interpose sources"
  )
  # Optional thread lifecycle hooks - allocators can include this for pthread interposition
  set(ALLOC8_THREAD_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/linux/linux_threads.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/linux/linux_threads_glibc234.cpp
    CACHE INTERNAL "Optional thread interposition sources"
  )
  set(ALLOC8_VERSION_SCRIPT
    ${CMAKE_CURRENT_BINARY_DIR}/version_script.map
    CACHE INTERNAL "Version script path"
  )
  set(ALLOC8_COMMON_SOURCES
    $<TARGET_OBJECTS:alloc8_common>
    CACHE INTERNAL "Common wrapper object files"
  )

  target_link_libraries(alloc8_interpose INTERFACE
    alloc8_headers
    pthread
    dl
  )
  target_link_options(alloc8_interpose INTERFACE
    "LINKER:--version-script=${ALLOC8_VERSION_SCRIPT}"
    "LINKER:-Bsymbolic"
  )
  # The versioned wrappers need the nodes alloc8's version script defines,
  # so they come with it.
  target_compile_definitions(alloc8_interpose INTERFACE
    ${ALLOC8_GLIBC_SYMVER_DEFINITIONS}
  )

elseif(ALLOC8_PLATFORM_MACOS)
  add_library(alloc8_interpose INTERFACE)
  add_library(alloc8::interpose ALIAS alloc8_interpose)

  # Compile-time inline ownership hook (see mac_wrapper.cpp): the consumer
  # names a header defining `static inline bool alloc8_xxowns_inline(const
  # void*)`. Because the interpose sources are compiled inside the consumer's
  # target, the predicate inlines directly into the free/realloc/malloc_size
  # hot paths - no per-call function call, unlike the runtime xxowns() hook.
  set(ALLOC8_XXOWNS_INLINE_HEADER "" CACHE STRING
    "Header defining alloc8_xxowns_inline() for compile-time ownership dispatch")
  if(ALLOC8_XXOWNS_INLINE_HEADER)
    target_compile_definitions(alloc8_interpose INTERFACE
      ALLOC8_XXOWNS_INLINE_HEADER=\"${ALLOC8_XXOWNS_INLINE_HEADER}\")
  endif()

  # Note: mac_zones.cpp is #included by mac_wrapper.cpp, not compiled separately
  set(ALLOC8_INTERPOSE_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/macos/mac_wrapper.cpp
    CACHE INTERNAL "Platform interpose sources"
  )
  # Optional thread lifecycle hooks - allocators can include this for pthread interposition
  set(ALLOC8_THREAD_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/macos/mac_threads.cpp
    CACHE INTERNAL "Optional thread interposition sources"
  )
  set(ALLOC8_COMMON_SOURCES
    $<TARGET_OBJECTS:alloc8_common>
    CACHE INTERNAL "Common wrapper object files"
  )

  target_link_libraries(alloc8_interpose INTERFACE
    alloc8_headers
    pthread
  )
  target_compile_options(alloc8_interpose INTERFACE
    -ftls-model=initial-exec
  )

elseif(ALLOC8_PLATFORM_WINDOWS)
  # Fetch or find Microsoft Detours
  if(ALLOC8_WINDOWS_USE_DETOURS)
    if(ALLOC8_WINDOWS_USE_SYSTEM_DETOURS)
      find_package(Detours REQUIRED)
    else()
      include(FetchContent)
      FetchContent_Declare(
        Detours
        GIT_REPOSITORY https://github.com/microsoft/Detours.git
        GIT_TAG        main
        GIT_SHALLOW    TRUE
      )
      FetchContent_MakeAvailable(Detours)

      # Build Detours as static library
      set(DETOURS_SRC_DIR ${detours_SOURCE_DIR}/src)
      add_library(detours_lib STATIC
        ${DETOURS_SRC_DIR}/detours.cpp
        ${DETOURS_SRC_DIR}/modules.cpp
        ${DETOURS_SRC_DIR}/disasm.cpp
        ${DETOURS_SRC_DIR}/image.cpp
        ${DETOURS_SRC_DIR}/creatwth.cpp
        ${DETOURS_SRC_DIR}/disolx86.cpp
        ${DETOURS_SRC_DIR}/disolx64.cpp
        ${DETOURS_SRC_DIR}/disolia64.cpp
        ${DETOURS_SRC_DIR}/disolarm.cpp
        ${DETOURS_SRC_DIR}/disolarm64.cpp
      )
      target_include_directories(detours_lib PUBLIC ${DETOURS_SRC_DIR})
      target_compile_definitions(detours_lib PRIVATE WIN32_LEAN_AND_MEAN)
      add_library(Detours::Detours ALIAS detours_lib)

      # Build Detours utilities (withdll.exe, setdll.exe)
      set(DETOURS_SAMPLES_DIR ${detours_SOURCE_DIR}/samples)

      # withdll.exe - run a process with a DLL injected.
      #
      # Built from OUR source (tools/withdll.cpp), not the Detours sample. The
      # sample launches the target with a zeroed STARTUPINFO, so it never sets
      # STARTF_USESTDHANDLES and the target does not inherit a REDIRECTED
      # stdout/stderr -- everything the injected process prints is lost:
      #
      #   withdll.exe /d:alloc.dll bench.exe > out.txt
      #   -> out.txt holds withdll's banner and NOTHING from bench.exe
      #
      # That makes it impossible to capture benchmark output on Windows (exit
      # codes become the only signal, so a CI can crash-test but never
      # performance-test). Ours passes the standard handles through explicitly.
      # The command line is unchanged, so callers need no changes.
      add_executable(withdll ${CMAKE_CURRENT_SOURCE_DIR}/tools/withdll.cpp)
      target_link_libraries(withdll PRIVATE detours_lib)
      target_compile_definitions(withdll PRIVATE WIN32_LEAN_AND_MEAN)

      # setdll.exe - add/remove DLL from PE import table
      add_executable(setdll ${DETOURS_SAMPLES_DIR}/setdll/setdll.cpp)
      target_link_libraries(setdll PRIVATE detours_lib)
      target_compile_definitions(setdll PRIVATE WIN32_LEAN_AND_MEAN)
    endif()

    set(ALLOC8_INTERPOSE_SOURCES
      ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/windows/win_wrapper_detours.cpp
      CACHE INTERNAL "Platform interpose sources"
    )
  else()
    set(ALLOC8_INTERPOSE_SOURCES
      ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/windows/win_wrapper_patch.cpp
      CACHE INTERNAL "Platform interpose sources"
    )
  endif()

  # Thread lifecycle hooks for Windows - uses DllMain integration
  set(ALLOC8_THREAD_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/platform/windows/win_threads.cpp
    CACHE INTERNAL "Optional thread interposition sources"
  )

  set(ALLOC8_COMMON_SOURCES
    $<TARGET_OBJECTS:alloc8_common>
    CACHE INTERNAL "Common wrapper object files"
  )

  add_library(alloc8_interpose INTERFACE)
  add_library(alloc8::interpose ALIAS alloc8_interpose)
  target_link_libraries(alloc8_interpose INTERFACE
    alloc8_headers
    $<$<BOOL:${ALLOC8_WINDOWS_USE_DETOURS}>:Detours::Detours>
    psapi
  )
endif()

# ─── PREFIXED MODE LIBRARY ─────────────────────────────────────────────────────
if(ALLOC8_PREFIX)
  string(TOUPPER ${ALLOC8_PREFIX} ALLOC8_PREFIX_UPPER)

  configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/prefixed/prefixed_api.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/include/alloc8/${ALLOC8_PREFIX}_malloc.h
    @ONLY
  )
  configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/prefixed/prefixed_api.cpp.in
    ${CMAKE_CURRENT_BINARY_DIR}/${ALLOC8_PREFIX}_malloc.cpp
    @ONLY
  )

  add_library(alloc8_prefixed_${ALLOC8_PREFIX} STATIC
    ${CMAKE_CURRENT_BINARY_DIR}/${ALLOC8_PREFIX}_malloc.cpp
  )
  target_link_libraries(alloc8_prefixed_${ALLOC8_PREFIX} PUBLIC alloc8_headers)
  target_include_directories(alloc8_prefixed_${ALLOC8_PREFIX} PUBLIC
    ${CMAKE_CURRENT_BINARY_DIR}/include
  )
  add_library(alloc8::prefixed ALIAS alloc8_prefixed_${ALLOC8_PREFIX})
endif()

# ─── EXAMPLES ──────────────────────────────────────────────────────────────────
# Before tests/: the interposed tests are registered only `if(TARGET simple_heap)`,
# which is false if examples/ has not been processed yet.
if(ALLOC8_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()

# ─── TESTS ─────────────────────────────────────────────────────────────────────
if(ALLOC8_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()

# ─── INSTALL ───────────────────────────────────────────────────────────────────
include(GNUInstallDirs)

install(DIRECTORY include/alloc8
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

install(TARGETS alloc8_headers
  EXPORT alloc8Targets
)

install(EXPORT alloc8Targets
  FILE alloc8Targets.cmake
  NAMESPACE alloc8::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/alloc8
)

# Generate and install package config
include(CMakePackageConfigHelpers)
configure_package_config_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/cmake/alloc8Config.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/alloc8Config.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/alloc8
)
write_basic_package_version_file(
  ${CMAKE_CURRENT_BINARY_DIR}/alloc8ConfigVersion.cmake
  VERSION ${PROJECT_VERSION}
  COMPATIBILITY SameMajorVersion
)
install(FILES
  ${CMAKE_CURRENT_BINARY_DIR}/alloc8Config.cmake
  ${CMAKE_CURRENT_BINARY_DIR}/alloc8ConfigVersion.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/alloc8
)
