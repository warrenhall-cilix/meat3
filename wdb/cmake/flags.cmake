# Common flags. The layer must load inside the Steam Linux Runtime, so it depends
# on glibc only: libstdc++/libgcc are linked statically and nothing but the
# loader entry points is exported.

add_compile_options(-Wall -Wextra -Wpedantic -Wshadow -Wconversion -fvisibility=hidden -fvisibility-inlines-hidden)

find_package(Threads REQUIRED)

# Sanitizer build (scripts/test-sanitize-lavapipe.sh; never shipped). WDB_SANITIZE is the -fsanitize= list, e.g.
# "address,undefined" or "thread"; empty (the default) is the normal build. A sanitizer build differs in its link settings:
#   - libstdc++ / libgcc are linked dynamically. The sanitizer runtime is a shared library that replaces operator new /
#     delete, malloc and the pthread / libc calls it intercepts; a static libstdc++ binds the layer's (and the tools')
#     operator new / delete inside the module, out of the runtime's sight (no alloc-dealloc-mismatch, no TSan view of
#     libstdc++'s own synchronisation), and two copies of libstdc++ in one process then disagree about exceptions.
#   - The layer keeps its version script (only the three loader entry points are exported: what the loader sees must not
#     change; scripts/test-sanitize-lavapipe.sh N.1 checks it). It drops --exclude-libs,ALL, whose job is hiding the symbols
#     of the static libstdc++ / libgcc archives, which this build does not link (the version script already makes every
#     other symbol local).
#   - Every target is compiled with -fno-omit-frame-pointer -g so the reports have usable stacks.
# The sanitizer runtime must be the first library in a process: the instrumented tools load it themselves (it is their
# DT_NEEDED); an uninstrumented program (vkcube, vulkaninfo) loading the instrumented layer needs LD_PRELOAD of libasan /
# libtsan (the script does it).
set(WDB_SANITIZE "" CACHE STRING "Sanitizer build: the -fsanitize= list (address,undefined | thread); empty for the normal build")
if(WDB_SANITIZE)
  if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "WDB_SANITIZE: sanitizer builds are Linux only (scripts/test-sanitize-lavapipe.sh)")
  endif()
  add_compile_options(-fsanitize=${WDB_SANITIZE} -fno-omit-frame-pointer -g)
  if(WDB_SANITIZE MATCHES "undefined")
    # A UB report is a finding: stop at the first one (the default only prints and carries on).
    add_compile_options(-fno-sanitize-recover=undefined)
    # Not the null check: GCC's -fsanitize=null instruments the reference a handler binds, and a forced unwind
    # (pthread_exit / pthread_cancel) carries no exception object, so every `catch (abi::__forced_unwind&) { throw; }`
    # (guard.h WDB_RETHROW_FORCED_UNWIND) reports "reference binding to null pointer of type 'struct __forced_unwind'"
    # and stops the process: the forced-unwind unit tests (test_forced_unwind.cpp) exited 86 in every ASan + UBSan run.
    # A real null dereference is still a SEGV that ASan reports.
    add_compile_options(-fno-sanitize=null)
  endif()
  add_link_options(-fsanitize=${WDB_SANITIZE})
  set(WDB_STATIC_RUNTIME "")
  message(STATUS "wdb: sanitizer build (-fsanitize=${WDB_SANITIZE}); libstdc++/libgcc linked dynamically")
else()
  set(WDB_STATIC_RUNTIME -static-libstdc++ -static-libgcc)
endif()

function(wdb_apply_layer_flags target version_script)
  target_link_libraries(${target} PRIVATE Threads::Threads)
  if(WDB_SANITIZE)
    set(_exclude "")
  else()
    set(_exclude -Wl,--exclude-libs,ALL)
  endif()
  target_link_options(${target} PRIVATE
    ${WDB_STATIC_RUNTIME}
    -Wl,--version-script=${version_script}
    ${_exclude}
    # Bind the layer's own references to its exported entry points locally: with interposition the
    # exported vkGetInstanceProcAddr could resolve to libvulkan's trampoline (defence in depth; see
    # the readelf self-relocation check in scripts/check-abi.sh).
    -Wl,-Bsymbolic-functions
    -Wl,--no-undefined
    -Wl,--as-needed
    -Wl,-z,relro
    -Wl,-z,now)
endfunction()
