cmake_minimum_required(VERSION 3.16)
project(wdb VERSION 0.0.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

include(cmake/flags.cmake)

# libFuzzer harnesses (tests/fuzz, scripts/fuzz-lavapipe.sh). Opt-in and clang only: every target in such a build directory is
# compiled with AddressSanitizer + UndefinedBehaviorSanitizer, so build only the harnesses (--target fuzz_all) and the unit
# tests (--target wdb_unit_tests) there, never the layer.
option(WDB_BUILD_FUZZERS "Build the libFuzzer harnesses in tests/fuzz (clang; ASan + UBSan)" OFF)
if(WDB_BUILD_FUZZERS)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "WDB_BUILD_FUZZERS needs clang (libFuzzer); configure with -DCMAKE_CXX_COMPILER=clang++")
  endif()
  add_compile_options(-fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=address,undefined)
endif()

set(WDB_VULKAN_HEADERS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/Vulkan-Headers/include)
set(WDB_VULKAN_UTILITY_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/Vulkan-Utility-Libraries/include)

# Common utilities (log, config, process filter, PCI), linked statically into the layer.
add_library(wdb_common STATIC
  src/common/log.cpp
  src/common/config.cpp
  src/common/process_filter.cpp
  src/common/pci.cpp
  src/common/sigdefer.cpp)
target_include_directories(wdb_common PUBLIC src)
target_link_libraries(wdb_common PUBLIC Threads::Threads ${CMAKE_DL_LIBS})

# The layer: libVkLayer_wdb_afr.so
file(GLOB WDB_GENERATED_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/generated/*.cpp)
# The generated mirror sources (mirror_*.cpp) are built once, in the wdb_mirror_gen library below, and linked from there.
list(FILTER WDB_GENERATED_SOURCES EXCLUDE REGEX "/mirror_[a-z_]+\\.cpp$")
# Ruling 58's packed-transfer compute shaders: generated SPIR-V headers, committed (src/layer/mirror/shaders/build_xfer.sh).
foreach(s xfer_pack.comp xfer_unpack.comp)
  if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/src/layer/mirror/shaders/${s}.spv.h)
    message(FATAL_ERROR "layer: src/layer/mirror/shaders/${s}.spv.h is missing; run src/layer/mirror/shaders/build_xfer.sh and commit the headers")
  endif()
endforeach()
# HUD-2 overlay shaders: generated SPIR-V headers, committed (src/layer/hud/shaders/build_hud.sh).
foreach(s hud.vert hud.frag)
  if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/src/layer/hud/shaders/${s}.spv.h)
    message(FATAL_ERROR "layer: src/layer/hud/shaders/${s}.spv.h is missing; run src/layer/hud/shaders/build_hud.sh and commit the headers")
  endif()
endforeach()
add_library(layer SHARED src/layer/entry.cpp src/layer/hide.cpp src/layer/recon.cpp src/layer/state.cpp
  src/layer/hud/parse.cpp src/layer/hud/sampler.cpp src/layer/hud/nvml.cpp src/layer/hud/color.cpp src/layer/hud/layout.cpp src/layer/hud/render.cpp
  ${WDB_GENERATED_SOURCES})
set_target_properties(layer PROPERTIES
  OUTPUT_NAME VkLayer_wdb_afr
  PREFIX lib
  LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/layer/libVkLayer_wdb_afr.map)
target_include_directories(layer SYSTEM PRIVATE ${WDB_VULKAN_HEADERS_DIR} ${WDB_VULKAN_UTILITY_DIR})
target_compile_definitions(layer PRIVATE VK_NO_PROTOTYPES)
target_link_libraries(layer PRIVATE wdb_common)
wdb_apply_layer_flags(layer ${CMAKE_CURRENT_SOURCE_DIR}/layer/libVkLayer_wdb_afr.map)

# Unit tests (doctest). scripts/build-sniper.sh turns this off.
option(WDB_BUILD_TESTS "Build the unit tests" ON)
if(WDB_BUILD_TESTS)
  enable_testing()
  add_executable(wdb_unit_tests
    tests/unit/main.cpp
    tests/unit/test_config.cpp
    tests/unit/test_core_features.cpp
    tests/unit/test_hide.cpp
    tests/unit/test_hud_draw.cpp
    tests/unit/test_hud_parse.cpp
    tests/unit/test_log.cpp
    tests/unit/test_ring.cpp
    tests/unit/test_pci.cpp
    tests/unit/test_process_filter.cpp
    tests/unit/test_state.cpp
    tests/unit/test_sigdefer.cpp
    src/layer/hide.cpp
    src/layer/hud/color.cpp
    src/layer/hud/layout.cpp
    src/layer/hud/nvml.cpp
    src/layer/hud/parse.cpp
    src/layer/state.cpp
    src/generated/ext_table.cpp
    src/generated/core_features.cpp
    src/generated/feature_names.cpp)
  target_include_directories(wdb_unit_tests PRIVATE tests/unit)
  target_include_directories(wdb_unit_tests SYSTEM PRIVATE third_party ${WDB_VULKAN_HEADERS_DIR})
  target_compile_definitions(wdb_unit_tests PRIVATE WDB_HUD_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/fixtures/hud")
  target_link_libraries(wdb_unit_tests PRIVATE wdb_common ${CMAKE_DL_LIBS})
  add_test(NAME unit COMMAND wdb_unit_tests)
endif()

# --- mirror icd/topology (WP3) ---
# Device B bring-up (ICD loaded in-process, below the loader) and the A/B topology probe. Linked into the layer (WP4).
add_library(wdb_mirror_core STATIC src/layer/mirror/icd.cpp src/layer/mirror/topology.cpp src/layer/mirror/isolate.cpp src/layer/mirror/dirty.cpp src/layer/mirror/chaos.cpp
  src/layer/mirror/dep_track.cpp src/layer/mirror/dep_report.cpp
  src/layer/mirror/hetero_logic.cpp src/layer/mirror/icd_manifest.cpp)
target_include_directories(wdb_mirror_core PUBLIC src)
target_include_directories(wdb_mirror_core SYSTEM PUBLIC ${WDB_VULKAN_HEADERS_DIR} ${WDB_VULKAN_UTILITY_DIR})
target_compile_definitions(wdb_mirror_core PUBLIC VK_NO_PROTOTYPES)
target_link_libraries(wdb_mirror_core PUBLIC wdb_common ${CMAKE_DL_LIBS})
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # Also shipped in the kit (bin/icd_bringup, run by run_stage1.sh; scripts/check-abi.sh checks it).
  add_executable(icd_bringup tests/integration/icd_bringup.cpp src/generated/feature_names.cpp src/generated/enum_strings.cpp)
  target_link_libraries(icd_bringup PRIVATE wdb_mirror_core)
  target_link_options(icd_bringup PRIVATE ${WDB_STATIC_RUNTIME} -Wl,--as-needed -Wl,-z,relro -Wl,-z,now)
  # Shadow-rung check against the loaded layer (run it with the layer enabled: see docs/MIRROR_LOG_FORMAT.md, MIRROR_MEM).
  # Also shipped in the kit (bin/mem_shadow, run_stage1.sh step shadow_uffd; scripts/check-abi.sh checks it).
  add_executable(mem_shadow tests/integration/mem_shadow.cpp)
  target_include_directories(mem_shadow SYSTEM PRIVATE ${WDB_VULKAN_HEADERS_DIR})
  target_link_libraries(mem_shadow PRIVATE ${CMAKE_DL_LIBS})
  target_link_options(mem_shadow PRIVATE ${WDB_STATIC_RUNTIME} -Wl,--as-needed -Wl,-z,relro -Wl,-z,now)
  # GPU-write detector (WP11b): a descriptor classified before the pipeline that writes it (scripts/test-mirror-lavapipe.sh 5.8, 5.11).
  add_executable(storage_late tests/integration/storage_late.cpp)
  target_include_directories(storage_late SYSTEM PRIVATE ${WDB_VULKAN_HEADERS_DIR})
  target_include_directories(storage_late PRIVATE tools/common/shaders)
  target_link_libraries(storage_late PRIVATE ${CMAKE_DL_LIBS})
  # HUD-1 integration helper (scripts/test-hud-lavapipe.sh): GDPA results and thread names under the loaded layer.
  add_executable(hud_probe tests/integration/hud_probe.cpp)
  target_include_directories(hud_probe SYSTEM PRIVATE ${WDB_VULKAN_HEADERS_DIR})
  target_link_libraries(hud_probe PRIVATE ${CMAKE_DL_LIBS})
endif()
if(WDB_BUILD_TESTS)
  add_executable(wdb_mirror_tests tests/unit/main.cpp tests/unit/test_icd_match.cpp tests/unit/test_topology.cpp tests/unit/test_drop_logic.cpp tests/unit/test_dirty.cpp tests/unit/test_memrung.cpp
    tests/unit/test_writeback.cpp tests/unit/test_spirv_reflect.cpp tests/unit/test_got.cpp tests/unit/test_chaos.cpp tests/unit/test_afr_logic.cpp
    tests/unit/test_afr_present_logic.cpp tests/unit/test_forced_unwind.cpp
    tests/unit/test_xfer_logic.cpp tests/unit/test_xfer_record.cpp tests/unit/test_xfer_pack_logic.cpp tests/unit/test_afr_pace.cpp
    tests/unit/test_dep_logic.cpp tests/unit/test_dep_tracker.cpp
    tests/unit/test_afr_results.cpp
    tests/unit/test_afr_depsync_logic.cpp
    tests/unit/test_vsync_logic.cpp
    tests/unit/test_afr_depsync_proof.cpp
    tests/unit/test_afr_depsync_overlap.cpp
    tests/unit/test_afr_depsync_touch.cpp tests/unit/test_afr_depsync_touch_review.cpp tests/unit/test_afr_depsync_review4.cpp tests/unit/test_afr_depsync_review5.cpp tests/unit/test_afr_anchor_logic.cpp
    tests/unit/test_afr_learn_logic.cpp
    tests/unit/test_afr_own_history.cpp
    tests/unit/test_review_w12.cpp
    tests/unit/test_afr_audit_logic.cpp
    tests/unit/test_cached_src.cpp
    tests/unit/test_gpu_written.cpp
    tests/unit/test_pace_model.cpp
    tests/unit/test_afr_latency.cpp
    tests/unit/test_afr_screen.cpp tests/unit/test_afr_handover_split.cpp
    tests/unit/test_afr_gate.cpp
    tests/unit/test_afr_phase.cpp
    tests/unit/test_afr_truedone.cpp
    tests/unit/test_afr_own_queue.cpp
    tests/unit/test_nvidia_rtx5080.cpp
    tests/unit/test_hetero.cpp
    src/layer/hide.cpp src/layer/state.cpp src/generated/ext_table.cpp src/generated/core_features.cpp src/generated/feature_names.cpp src/generated/hetero_props.cpp)
  target_include_directories(wdb_mirror_tests PRIVATE tests/unit tools/common/shaders)
  target_compile_definitions(wdb_mirror_tests PRIVATE WDB_HETERO_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/fixtures/hetero")
  target_include_directories(wdb_mirror_tests SYSTEM PRIVATE third_party)
  target_link_libraries(wdb_mirror_tests PRIVATE wdb_mirror_core)
  add_test(NAME mirror_unit COMMAND wdb_mirror_tests)
  # The pacing study's simulator (docs/stage2b/background/pacing-study.md): not built by default, never in ctest.
  add_executable(pace_sim EXCLUDE_FROM_ALL tests/bench/pace_sim.cpp)
  target_include_directories(pace_sim PRIVATE src)
  # Section 12 of the study: the serialised-queue model (one queue on A), on-screen cadence per hold policy.
  add_executable(pace_serial EXCLUDE_FROM_ALL tests/bench/pace_serial.cpp)

  # WP12 test DSOs: an importer that calls a symbol from a provider through its GOT (like RADV calling
  # amdgpu_device_initialize from libdrm), in three relocation shapes - lazy binding, `-z now -z relro`, and `-fno-plt`
  # (GLOB_DAT), plus `-z lazy -z relro` (a lazy JUMP_SLOT outside RELRO in an object that has RELRO) and a copy of the lazy
  # one that only the lazy-stub test loads (so it is still unbound when scanned). test_got.cpp finds and patches the slot in
  # each through scan_got / got_store. Linux only.
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    enable_language(C)  # the test DSOs are C (plain imports; one built -fno-plt for GLOB_DAT)
    set(WDB_GOT_DSO_DIR ${CMAKE_BINARY_DIR}/got_dso)
    add_library(got_provider SHARED tests/unit/got_dso/provider.c)
    set_target_properties(got_provider PROPERTIES OUTPUT_NAME got_provider LIBRARY_OUTPUT_DIRECTORY ${WDB_GOT_DSO_DIR})
    foreach(variant lazy now fnoplt lazyrelro lazyfresh archlike)
      add_library(got_${variant} SHARED tests/unit/got_dso/importer.c)
      # --no-as-needed so the provider is always recorded as DT_NEEDED (Debian defaults to --as-needed); $ORIGIN rpath so
      # dlopen of the importer resolves libgot_provider.so next to it (both in got_dso/).
      target_link_options(got_${variant} PRIVATE -Wl,--no-as-needed)
      target_link_libraries(got_${variant} PRIVATE got_provider)
      set_target_properties(got_${variant} PROPERTIES OUTPUT_NAME got_${variant} LIBRARY_OUTPUT_DIRECTORY ${WDB_GOT_DSO_DIR}
        BUILD_RPATH "$ORIGIN" INSTALL_RPATH "$ORIGIN")
    endforeach()
    target_compile_options(got_fnoplt PRIVATE -fno-plt)  # GLOB_DAT for the import, exercising the -fno-plt path
    # archlike: Arch Linux's makepkg flags (-fno-plt; -z relro -z now -z pack-relative-relocs), which the first RADV
    # machine's Mesa is built with: a GLOB_DAT in a full-RELRO .got, next to DT_RELR.
    target_compile_options(got_archlike PRIVATE -fno-plt)
    target_link_options(got_archlike PRIVATE -Wl,-z,now -Wl,-z,relro -Wl,-z,pack-relative-relocs)
    # Each variant states its RELRO explicitly (not the toolchain default), so test_got can expect relro per variant:
    # lazy -> no; now -> yes; fnoplt -> yes (its GLOB_DAT slot is in .got, inside PT_GNU_RELRO).
    target_link_options(got_lazy PRIVATE -Wl,-z,lazy -Wl,-z,norelro)
    target_link_options(got_lazyfresh PRIVATE -Wl,-z,lazy -Wl,-z,norelro)
    target_link_options(got_lazyrelro PRIVATE -Wl,-z,lazy -Wl,-z,relro)
    target_link_options(got_now PRIVATE -Wl,-z,now -Wl,-z,relro)
    target_link_options(got_fnoplt PRIVATE -Wl,-z,relro)
    # A fake libdrm_amdgpu and a fake driver importing amdgpu_device_initialize from it, so IsoWindow::open/close run
    # against the same symbol names as on RADV.
    add_library(got_fakedrm SHARED tests/unit/got_dso/fake_drm.c)
    set_target_properties(got_fakedrm PROPERTIES OUTPUT_NAME got_fakedrm LIBRARY_OUTPUT_DIRECTORY ${WDB_GOT_DSO_DIR})
    add_library(got_fakedrv SHARED tests/unit/got_dso/fake_driver.c)
    target_link_options(got_fakedrv PRIVATE -Wl,--no-as-needed -Wl,-z,now -Wl,-z,relro)
    target_link_libraries(got_fakedrv PRIVATE got_fakedrm)
    set_target_properties(got_fakedrv PROPERTIES OUTPUT_NAME got_fakedrv LIBRARY_OUTPUT_DIRECTORY ${WDB_GOT_DSO_DIR}
      BUILD_RPATH "$ORIGIN" INSTALL_RPATH "$ORIGIN")
    # A second fake driver with two slots of different kinds: amdgpu_device_initialize through the PLT (a lazy-linked
    # JUMP_SLOT in writable .got.plt) and amdgpu_device_initialize2 built -fno-plt (a GLOB_DAT in read-only .got), so a
    # window patches one slot that needs mprotect and one that does not (rollback and partial-restore tests).
    add_library(got_fakedrv2 SHARED tests/unit/got_dso/fake_driver2.c tests/unit/got_dso/fake_driver2_noplt.c)
    set_source_files_properties(tests/unit/got_dso/fake_driver2_noplt.c PROPERTIES COMPILE_OPTIONS -fno-plt)
    target_link_options(got_fakedrv2 PRIVATE -Wl,--no-as-needed -Wl,-z,lazy -Wl,-z,relro)
    target_link_libraries(got_fakedrv2 PRIVATE got_fakedrm)
    set_target_properties(got_fakedrv2 PROPERTIES OUTPUT_NAME got_fakedrv2 LIBRARY_OUTPUT_DIRECTORY ${WDB_GOT_DSO_DIR}
      BUILD_RPATH "$ORIGIN" INSTALL_RPATH "$ORIGIN")
    add_dependencies(wdb_mirror_tests got_provider got_lazy got_now got_fnoplt got_lazyrelro got_lazyfresh got_fakedrm
      got_fakedrv got_fakedrv2 got_archlike)
    target_compile_definitions(wdb_mirror_tests PRIVATE WDB_GOT_DSO_DIR="${WDB_GOT_DSO_DIR}")

    # Stage 2b D9: a two-device software ICD over lavapipe, so the two-card paths run in Docker (the benches' --twin
    # mode: VK_ICD_FILENAMES=<build>/twin_icd/wdb_twin_icd.json). Tests only: not shipped, not in check-abi.sh.
    set(WDB_TWIN_ICD_DIR ${CMAKE_BINARY_DIR}/twin_icd)
    add_library(wdb_twin_icd SHARED tests/twin_icd/twin_icd.c)
    set_target_properties(wdb_twin_icd PROPERTIES OUTPUT_NAME wdb_twin_icd C_VISIBILITY_PRESET hidden LIBRARY_OUTPUT_DIRECTORY ${WDB_TWIN_ICD_DIR})
    target_include_directories(wdb_twin_icd SYSTEM PRIVATE ${WDB_VULKAN_HEADERS_DIR})
    target_link_libraries(wdb_twin_icd PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
    set(WDB_TWIN_ICD_PATH ${WDB_TWIN_ICD_DIR}/libwdb_twin_icd.so)
    configure_file(tests/twin_icd/twin_icd.json.in ${WDB_TWIN_ICD_DIR}/wdb_twin_icd.json @ONLY)

    # HUD: a fake libnvidia-ml.so.1 (<build>/nvml_stub/; LD_LIBRARY_PATH) so the NVML source runs without NVIDIA hardware
    # (scripts/test-hud-lavapipe.sh step 4). Tests only: not shipped.
    add_library(wdb_nvml_stub SHARED tests/nvml_stub/nvml_stub.c)
    set_target_properties(wdb_nvml_stub PROPERTIES OUTPUT_NAME nvidia-ml SUFFIX ".so.1" C_VISIBILITY_PRESET hidden
      LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/nvml_stub)
  endif()
endif()
# --- end mirror icd/topology (WP3) ---

# Regenerate src/generated/ from vk.xml (checked in; not part of the default build): cmake --build . --target regen
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
  add_custom_target(regen
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/codegen/gen.py
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    COMMENT "Regenerating src/generated from vk.xml"
    VERBATIM)
endif()

# Hooks for later work packages; each is added only once its directory exists.
foreach(sub
    tools/p2p_bench
    tools/probes/bda_probe
    tools/probes/uffd_probe
    tools/probes/hostshare
    tools/probes/xfer_probe
    tools/probes/isync_probe
    tools/probes/present_probe
    tools/probes/xreplay_probe
    tools/vkcheck)
  if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/${sub}/CMakeLists.txt)
    add_subdirectory(${sub})
  endif()
endforeach()

# --- mirror codegen (WP2) ---
# Generated mirror code (codegen/mirror.py) plus its hand-written descriptor helpers, as a static library. Linked into
# the layer (WP4, below); the unit test links it against stub hand-written commands.
add_library(wdb_mirror_gen STATIC
  src/generated/mirror_unwrap.cpp
  src/generated/mirror_cmds.cpp
  src/generated/mirror_table.cpp
  src/generated/mirror_policy.cpp
  src/layer/mirror/descriptors_unwrap.cpp)
target_include_directories(wdb_mirror_gen SYSTEM PUBLIC ${WDB_VULKAN_HEADERS_DIR} ${WDB_VULKAN_UTILITY_DIR})
target_compile_definitions(wdb_mirror_gen PRIVATE VK_NO_PROTOTYPES)
target_link_libraries(wdb_mirror_gen PUBLIC wdb_common)
if(WDB_BUILD_TESTS AND TARGET wdb_unit_tests)
  target_sources(wdb_unit_tests PRIVATE tests/unit/test_mirror_unwrap.cpp tests/unit/mirror_stubs.cpp
    tests/unit/test_syncstate.cpp tests/unit/test_sync_policy.cpp tests/unit/test_cbmap.cpp tests/unit/test_split_counters.cpp tests/unit/test_template_blob.cpp tests/unit/test_mirror_route.cpp
    tests/unit/test_deferred.cpp tests/unit/test_sparse.cpp
    src/layer/mirror/policy.cpp
    src/layer/mirror/hetero_hooks.cpp src/layer/mirror/hetero_logic.cpp)
  set_source_files_properties(tests/unit/test_mirror_unwrap.cpp tests/unit/mirror_stubs.cpp
    tests/unit/test_syncstate.cpp tests/unit/test_sync_policy.cpp tests/unit/test_cbmap.cpp tests/unit/test_split_counters.cpp tests/unit/test_template_blob.cpp tests/unit/test_mirror_route.cpp
    tests/unit/test_deferred.cpp tests/unit/test_sparse.cpp
    src/layer/mirror/policy.cpp
    src/layer/mirror/hetero_hooks.cpp src/layer/mirror/hetero_logic.cpp
    PROPERTIES COMPILE_DEFINITIONS VK_NO_PROTOTYPES)
  target_link_libraries(wdb_unit_tests PRIVATE wdb_mirror_gen)
endif()
# --- end mirror codegen (WP2) ---

# --- mirror core in the layer (WP4) ---
# The hand-written mirror module, the generated code and the device B bring-up / topology library are part of the layer.
target_sources(layer PRIVATE
  src/layer/mirror/policy.cpp
  src/layer/mirror/state.cpp
  src/layer/mirror/instance.cpp
  src/layer/mirror/device.cpp
  src/layer/mirror/objects.cpp
  src/layer/mirror/cmdbuf.cpp
  src/layer/mirror/memory.cpp
  src/layer/mirror/sync.cpp
  src/layer/mirror/sparse.cpp
  src/layer/mirror/stats.cpp
  src/layer/mirror/afr_screen_rt.cpp
  src/layer/mirror/vsync.cpp
  src/layer/mirror/storage_rw.cpp
  src/layer/mirror/afr.cpp
  src/layer/mirror/afr_present.cpp
  src/layer/mirror/afr_present_thread.cpp
  src/layer/mirror/afr_truedone.cpp
  src/layer/mirror/btrace.cpp
  src/layer/mirror/afr_results.cpp
  src/layer/mirror/afr_depsync.cpp
  src/layer/mirror/afr_audit.cpp
  src/layer/mirror/afr_bufreg.cpp
  src/layer/mirror/xfer.cpp
  src/layer/mirror/xfer_select.cpp
  src/layer/mirror/xfer_pack.cpp
  src/layer/mirror/dep.cpp
  src/layer/mirror/dep_record.cpp
  src/layer/mirror/hetero.cpp
  src/layer/mirror/hetero_hooks.cpp)
target_link_libraries(layer PRIVATE wdb_mirror_gen wdb_mirror_core)
# --- end mirror core in the layer (WP4) ---
# --- the WDB_LIVE switch (docs/MEAT3.md "The switch") ---
target_sources(layer PRIVATE src/layer/live.cpp)
if(WDB_BUILD_TESTS)
  target_sources(wdb_unit_tests PRIVATE tests/unit/test_live.cpp)
endif()
# --- end the WDB_LIVE switch ---

# --- pair mode (WDB_AFR_BACKEND=pair|auto; dist/reports-2616904/twocard/pairmode/PAIR-MODE-DESIGN.md, M1-NOTES.md) ---
# The layer above one VkDevice of the patched pair driver (VK_WDB_pair). Its pure logic (pair_logic.h) is unit-tested in
# wdb_mirror_tests; the mock below the layer (tests/pair_icd, Linux, tests only) runs it on lavapipe (bench step 40).
target_sources(layer PRIVATE
  src/layer/pair/pair_device.cpp
  src/layer/pair/pair_obj.cpp
  src/layer/pair/pair_cmd.cpp
  src/layer/pair/pair_submit.cpp
  src/layer/pair/pair_present.cpp
  src/layer/pair/pair_sync.cpp
  src/layer/pair/pair_diag.cpp
  src/layer/pair/pair_pace.cpp
  src/layer/pair/pair_tw_export.cpp
  src/layer/pair/pair_tw_mv.cpp
  src/layer/pair/pair_pipeown.cpp)
if(WDB_BUILD_TESTS)
  target_sources(wdb_mirror_tests PRIVATE tests/unit/test_pair_logic.cpp tests/unit/test_pair_sync.cpp tests/unit/test_pair_cfother.cpp tests/unit/test_pair_pace.cpp tests/unit/test_pair_pscope.cpp tests/unit/test_pair_pipeown.cpp tests/unit/test_pair_cscope.cpp tests/unit/test_pair_imgboth.cpp tests/unit/test_pair_wset.cpp tests/unit/test_tw.cpp tests/unit/test_tw_mv.cpp)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # An ICD that loads lavapipe, advertises VK_WDB_pair and vkGetPairInfoWDB (two cards) and checks every tag the layer sends
    # (WDBPAIR_FAIL lines, a WDBPAIR_SUMMARY at vkDestroyDevice). VK_ICD_FILENAMES=<build>/pair_icd/wdb_pair_icd.json.
    set(WDB_PAIR_ICD_DIR ${CMAKE_BINARY_DIR}/pair_icd)
    add_library(wdb_pair_icd SHARED tests/pair_icd/pair_icd.cpp)
    set_target_properties(wdb_pair_icd PROPERTIES OUTPUT_NAME wdb_pair_icd CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON
      LIBRARY_OUTPUT_DIRECTORY ${WDB_PAIR_ICD_DIR})
    target_include_directories(wdb_pair_icd PRIVATE src tools/common/shaders)  # round 11 (R11-F9): the scenes' own SPIR-V, the mock's write list
    target_include_directories(wdb_pair_icd SYSTEM PRIVATE ${WDB_VULKAN_HEADERS_DIR})
    target_compile_definitions(wdb_pair_icd PRIVATE VK_NO_PROTOTYPES)
    target_link_libraries(wdb_pair_icd PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
    set(WDB_PAIR_ICD_PATH ${WDB_PAIR_ICD_DIR}/libwdb_pair_icd.so)
    configure_file(tests/pair_icd/pair_icd.json.in ${WDB_PAIR_ICD_DIR}/wdb_pair_icd.json @ONLY)
  endif()
endif()
# --- end pair mode ---

# --- wdb_smoke (WP8) ---
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/tools/wdb_smoke/CMakeLists.txt)
  add_subdirectory(tools/wdb_smoke)
endif()
# --- end wdb_smoke (WP8) ---

# --- record-cost benchmark (not built by default: cmake -DWDB_BUILD_BENCH=ON) ---
# Times the generated mirror_vkCmd* entry points against the unit tests' fake devices; see tests/bench/record_cost.cpp and
# docs/stage2b/background/record-cost.md. The measured code is a shared library so it is built and linked like the layer.
option(WDB_BUILD_BENCH "Build the record-cost benchmark (tests/bench)" OFF)
if(WDB_BUILD_BENCH)
  add_library(wdb_bench_rt SHARED tests/bench/record_cost.cpp tests/unit/mirror_stubs.cpp src/layer/mirror/policy.cpp src/layer/hide.cpp src/layer/state.cpp
    src/layer/mirror/hetero_hooks.cpp src/layer/mirror/hetero_logic.cpp
    src/generated/ext_table.cpp src/generated/core_features.cpp src/generated/feature_names.cpp
    src/layer/mirror/dep_record.cpp src/layer/mirror/dep_track.cpp)
  # Per target, not per source file: source-file properties are directory-wide and would replace the unit tests' own.
  # WDB_STUBS_REAL_DEP: the recon mode runs the real record hooks (dep_record.cpp) instead of the stubs' empty ones.
  target_compile_definitions(wdb_bench_rt PRIVATE VK_NO_PROTOTYPES WDB_STUBS_REAL_DEP)
  target_include_directories(wdb_bench_rt PRIVATE src tests/bench)
  target_include_directories(wdb_bench_rt SYSTEM PRIVATE ${WDB_VULKAN_HEADERS_DIR} ${WDB_VULKAN_UTILITY_DIR})
  target_link_libraries(wdb_bench_rt PRIVATE wdb_common Threads::Threads)
  # The generated library as a whole, so a command added to it later is found without editing this list.
  add_dependencies(wdb_bench_rt wdb_mirror_gen)
  if(APPLE)
    target_link_libraries(wdb_bench_rt PRIVATE -Wl,-force_load,$<TARGET_FILE:wdb_mirror_gen>)
  else()
    # wdb_common again after it: the generated entry trampolines need common/sigdefer.cpp (ruling 47).
    target_link_libraries(wdb_bench_rt PRIVATE -Wl,--whole-archive $<TARGET_FILE:wdb_mirror_gen> -Wl,--no-whole-archive $<TARGET_FILE:wdb_common>)
  endif()
  add_executable(wdb_record_bench tests/bench/main.cpp)
  target_link_libraries(wdb_record_bench PRIVATE wdb_bench_rt)
endif()
# --- end record-cost benchmark ---

# --- AFR Stage 2b P6: dependency synchronisation and audit, pure logic ---
# Headers only (src/layer/mirror/afr_dep_*.h); nothing of it is in the layer until the integration wires it.
# wdb_profile_check prints the C++ parser's canonical dump of a profile, so that tests/tools/test_afr_profile.py can
# prove tools/afr_profile.py parses every fixture the same way.
if(WDB_BUILD_TESTS)
  target_sources(wdb_mirror_tests PRIVATE tests/unit/test_afr_dep_profile.cpp tests/unit/test_afr_dep_logic.cpp tests/unit/test_afr_dep_audit.cpp)
  target_compile_definitions(wdb_mirror_tests PRIVATE WDB_DEP_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/unit/fixtures/profiles")
  add_executable(wdb_profile_check tools/wdb_profile_check/wdb_profile_check.cpp)
  target_link_libraries(wdb_profile_check PRIVATE wdb_mirror_core)
  if(Python3_Interpreter_FOUND)
    add_test(NAME afr_profile_tool
      COMMAND ${Python3_EXECUTABLE} -B -m unittest discover -s ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools -p test_afr_profile.py)
    set_tests_properties(afr_profile_tool PROPERTIES ENVIRONMENT "WDB_PROFILE_CHECK=$<TARGET_FILE:wdb_profile_check>")
  endif()
endif()
# --- end AFR Stage 2b P6 ---

# --- fuzz harnesses (opt-in: WDB_BUILD_FUZZERS) ---
if(WDB_BUILD_FUZZERS)
  add_subdirectory(tests/fuzz)
endif()
