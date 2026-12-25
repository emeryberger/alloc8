# alloc8/tests/CMakeLists.txt

# Test programs that use system malloc (for baseline)
add_executable(test_basic_alloc test_basic_alloc.cpp)
target_compile_features(test_basic_alloc PRIVATE cxx_std_17)

# Comprehensive malloc API test (C for maximum portability)
add_executable(test_malloc_api test_malloc_api.c)
if(NOT WIN32)
  target_link_libraries(test_malloc_api PRIVATE pthread)
endif()

# threadtest - multi-threaded allocator benchmark from Hoard
add_executable(threadtest threadtest.cpp)
target_compile_features(threadtest PRIVATE cxx_std_17)
if(NOT WIN32)
  target_link_libraries(threadtest PRIVATE pthread)
endif()

# Add basic tests (without interposition - just tests the tests themselves)
add_test(NAME test_basic_alloc_native COMMAND test_basic_alloc)
add_test(NAME test_malloc_api_native COMMAND test_malloc_api)

# Caller return-address hint: links new_delete.inc with stub xx* and checks
# that distinct allocation sites observe distinct alloc8_caller_ra values.
# Uses GCC/Clang attributes, so skipped on MSVC.
if(NOT MSVC)
  add_executable(test_caller_ra test_caller_ra.cpp)
  target_compile_features(test_caller_ra PRIVATE cxx_std_20)
  target_link_libraries(test_caller_ra PRIVATE alloc8_headers)
  add_test(NAME test_caller_ra COMMAND test_caller_ra)

  # Same, with ALLOC8_CALLER_RA_HOOK: the hint goes to the hook, not the TLS.
  add_executable(test_caller_ra_hook test_caller_ra_hook.cpp)
  target_compile_features(test_caller_ra_hook PRIVATE cxx_std_20)
  target_link_libraries(test_caller_ra_hook PRIVATE alloc8_headers)
  add_test(NAME test_caller_ra_hook COMMAND test_caller_ra_hook)
endif()

# If examples are built, add tests with interposition
if(TARGET simple_heap)
  if(APPLE)
    set(PRELOAD_ENV "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:simple_heap>")
  elseif(UNIX)
    set(PRELOAD_ENV "LD_PRELOAD=$<TARGET_FILE:simple_heap>")
  endif()

  if(DEFINED PRELOAD_ENV)
    add_test(NAME test_basic_alloc_interposed
             COMMAND ${CMAKE_COMMAND} -E env ${PRELOAD_ENV}
                     $<TARGET_FILE:test_basic_alloc>)
    set_tests_properties(test_basic_alloc_interposed PROPERTIES
      DEPENDS simple_heap
    )

    add_test(NAME test_malloc_api_interposed
             COMMAND ${CMAKE_COMMAND} -E env ${PRELOAD_ENV}
                     $<TARGET_FILE:test_malloc_api>)
    set_tests_properties(test_malloc_api_interposed PROPERTIES
      DEPENDS simple_heap
    )

    # macOS default-zone takeover: zone-API allocations (SQLite, CoreFoundation)
    # must reach the user allocator, mixed zone/plain frees must stay
    # consistent, and fork must work with our zone registered. Run with the
    # takeover on (and asserted) and off.
    if(APPLE)
      add_executable(test_zone_api test_zone_api.c)
      target_link_libraries(test_zone_api PRIVATE "-framework CoreFoundation")
      add_test(NAME test_zone_api_interposed
               COMMAND ${CMAKE_COMMAND} -E env ${PRELOAD_ENV} ALLOC8_EXPECT_ZONE=1
                       $<TARGET_FILE:test_zone_api>)
      add_test(NAME test_zone_api_interposed_no_takeover
               COMMAND ${CMAKE_COMMAND} -E env ${PRELOAD_ENV} ALLOC8_ZONE=0
                       $<TARGET_FILE:test_zone_api>)
      add_test(NAME test_zone_api_native COMMAND test_zone_api)

      # fork() must also lock libSystem's own zones: alloc8's
      # _malloc_fork_* replacements chain to libmalloc's originals.
      add_executable(test_fork_system_zone test_fork_system_zone.c)
      add_test(NAME test_fork_system_zone_interposed
               COMMAND ${CMAKE_COMMAND} -E env ${PRELOAD_ENV}
                       $<TARGET_FILE:test_fork_system_zone>)
      add_test(NAME test_fork_system_zone_native COMMAND test_fork_system_zone)

      # Exec'd children inherit DYLD_INSERT_LIBRARIES (like LD_PRELOAD) and
      # run cleanly with the allocator loaded, including sandboxed children;
      # ALLOC8_STRIP=1 restores parent-only injection.
      set(CHILD_ENV ${PRELOAD_ENV} "ALLOC8_TEST_PRELOAD=$<TARGET_FILE:simple_heap>")
      add_executable(test_child_inherit test_child_inherit.c)
      add_test(NAME test_child_inherit_interposed
               COMMAND ${CMAKE_COMMAND} -E env ${CHILD_ENV}
                       $<TARGET_FILE:test_child_inherit> inherit)
      add_test(NAME test_child_inherit_interposed_sandbox
               COMMAND ${CMAKE_COMMAND} -E env ${CHILD_ENV}
                       $<TARGET_FILE:test_child_inherit> inherit --sandbox)
      add_test(NAME test_child_inherit_interposed_no_takeover
               COMMAND ${CMAKE_COMMAND} -E env ${CHILD_ENV} ALLOC8_ZONE=0
                       $<TARGET_FILE:test_child_inherit> inherit)
      add_test(NAME test_child_inherit_interposed_strip
               COMMAND ${CMAKE_COMMAND} -E env ${CHILD_ENV} ALLOC8_STRIP=1
                       $<TARGET_FILE:test_child_inherit> strip)

      # App-sandboxed variant: libsecinit sandboxes each process during
      # libSystem init. Stripping DYLD_INSERT_LIBRARIES in such a process
      # made its children die with SIGTRAP; they must run injected. Skips
      # (77) if the host does not apply the app sandbox.
      add_executable(test_child_inherit_appsb test_child_inherit.c)
      target_link_options(test_child_inherit_appsb PRIVATE
        "LINKER:-sectcreate,__TEXT,__info_plist,${CMAKE_CURRENT_SOURCE_DIR}/child_inherit_appsb.plist")
      add_custom_command(TARGET test_child_inherit_appsb POST_BUILD
        COMMAND codesign --force --sign - --identifier org.alloc8.test-child-inherit-appsb
                --entitlements ${CMAKE_CURRENT_SOURCE_DIR}/child_inherit_appsb.entitlements
                $<TARGET_FILE:test_child_inherit_appsb>
        VERBATIM)
      add_test(NAME test_child_inherit_interposed_appsb
               COMMAND ${CMAKE_COMMAND} -E env ${CHILD_ENV}
                       $<TARGET_FILE:test_child_inherit_appsb> inherit)
      set_tests_properties(test_child_inherit_interposed_appsb PROPERTIES SKIP_RETURN_CODE 77)
    endif()
  endif()
endif()

# Linux: interposed symbols must be exported at every version glibc-linked
# binaries reference, not just the base version. glibc >= 2.34 binaries call
# pthread_create@GLIBC_2.34; exported only at the base version, alloc8's
# thread trampoline was bypassed and xxthread_init/xxthread_cleanup never ran.
# thread_hook_heap reports its thread hooks back to the test executable.
if(ALLOC8_PLATFORM_LINUX)
  add_library(thread_hook_heap SHARED thread_hook_heap.cpp
              ${ALLOC8_INTERPOSE_SOURCES} ${ALLOC8_THREAD_SOURCES}
              ${ALLOC8_COMMON_SOURCES}) # must link alongside the others, as in the README
  target_link_libraries(thread_hook_heap PRIVATE alloc8::interpose)
  target_compile_features(thread_hook_heap PRIVATE cxx_std_20)

  add_executable(test_glibc_versions test_glibc_versions.c)
  target_link_libraries(test_glibc_versions PRIVATE pthread dl)
  set_target_properties(test_glibc_versions PROPERTIES ENABLE_EXPORTS ON)
  string(REPLACE "GLIBC_" "" _alloc8_test_base "${ALLOC8_GLIBC_BASE_VERSION}")
  if(_alloc8_test_base VERSION_GREATER_EQUAL "2.16")
    set(_alloc8_test_aa "${ALLOC8_GLIBC_BASE_VERSION}")
  else()
    set(_alloc8_test_aa "GLIBC_2.16")
  endif()
  target_compile_definitions(test_glibc_versions PRIVATE
    ALLOC8_TEST_GLIBC_BASE="${ALLOC8_GLIBC_BASE_VERSION}"
    ALLOC8_TEST_ALIGNED_ALLOC_VERSION="${_alloc8_test_aa}")
  add_test(NAME test_glibc_versions_interposed
           COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:thread_hook_heap>"
                   $<TARGET_FILE:test_glibc_versions>)

  # Every operator new/delete reference must bind to the preloaded library,
  # whatever version the C++ runtime requests (see the version script).
  # Must be a PIE: see the comment at the top of the test.
  add_executable(test_cxx_operators test_cxx_operators.cpp)
  target_link_libraries(test_cxx_operators PRIVATE dl)
  target_compile_features(test_cxx_operators PRIVATE cxx_std_17)
  set_target_properties(test_cxx_operators PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_link_options(test_cxx_operators PRIVATE -pie)
  set_target_properties(test_cxx_operators PROPERTIES ENABLE_EXPORTS ON)
  add_test(NAME test_cxx_operators_interposed
           COMMAND ${CMAKE_COMMAND} -E env "LD_PRELOAD=$<TARGET_FILE:thread_hook_heap>"
                   $<TARGET_FILE:test_cxx_operators> --provenance)
endif()

# Passthrough mode must hand out libSystem memory from EVERY interposed entry
# point (strdup, aligned_alloc, valloc, ... not just malloc/calloc/realloc).
# mmap_heap is deliberately not layered on the system malloc, so a pointer
# that leaks out of it in passthrough is detected (simple_heap would hide it).
if(APPLE)
  add_library(mmap_heap SHARED mmap_heap.cpp ${ALLOC8_INTERPOSE_SOURCES})
  target_link_libraries(mmap_heap PRIVATE alloc8::interpose)
  target_compile_features(mmap_heap PRIVATE cxx_std_20)
  add_executable(test_passthrough_apis test_passthrough_apis.c)
  add_test(NAME test_passthrough_apis
           COMMAND ${CMAKE_COMMAND} -E env
                   "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:mmap_heap>" ALLOC8_PASSTHROUGH=1
                   $<TARGET_FILE:test_passthrough_apis>)
endif()
