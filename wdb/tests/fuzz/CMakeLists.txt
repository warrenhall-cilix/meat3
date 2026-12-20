# libFuzzer harnesses for the parsers the layer runs inside the game process (scripts/fuzz-lavapipe.sh builds and runs them
# in a Linux container with clang). Only with -DWDB_BUILD_FUZZERS=ON (clang); the top-level CMakeLists.txt then compiles
# everything with AddressSanitizer + UndefinedBehaviorSanitizer and libFuzzer coverage. Build: cmake --build <dir> --target fuzz_all
set(WDB_FUZZERS fuzz_spirv fuzz_config fuzz_hud_parse fuzz_pci fuzz_process_filter fuzz_afr_logic fuzz_template_blob)

set(WDB_FUZZ_SOURCES_fuzz_spirv)
set(WDB_FUZZ_SOURCES_fuzz_config)
set(WDB_FUZZ_SOURCES_fuzz_hud_parse ${CMAKE_SOURCE_DIR}/src/layer/hud/parse.cpp)
set(WDB_FUZZ_SOURCES_fuzz_pci)
set(WDB_FUZZ_SOURCES_fuzz_process_filter)
set(WDB_FUZZ_SOURCES_fuzz_afr_logic)
# The template rewriter calls into the mirror runtime: link the unit tests' stand-ins, as tests/unit does.
set(WDB_FUZZ_SOURCES_fuzz_template_blob ${CMAKE_SOURCE_DIR}/tests/unit/mirror_stubs.cpp ${CMAKE_SOURCE_DIR}/src/layer/mirror/policy.cpp
  ${CMAKE_SOURCE_DIR}/src/layer/hide.cpp ${CMAKE_SOURCE_DIR}/src/layer/state.cpp ${CMAKE_SOURCE_DIR}/src/generated/ext_table.cpp
  ${CMAKE_SOURCE_DIR}/src/generated/core_features.cpp ${CMAKE_SOURCE_DIR}/src/generated/feature_names.cpp
  # the generated unwrap calls chaos exec's hetero_* hooks (as wdb_unit_tests and wdb_bench_rt link them)
  ${CMAKE_SOURCE_DIR}/src/layer/mirror/hetero_hooks.cpp ${CMAKE_SOURCE_DIR}/src/layer/mirror/hetero_logic.cpp)

add_custom_target(fuzz_all)
foreach(f ${WDB_FUZZERS})
  add_executable(${f} ${f}.cpp ${WDB_FUZZ_SOURCES_${f}})
  target_include_directories(${f} PRIVATE ${CMAKE_SOURCE_DIR}/src)
  target_include_directories(${f} SYSTEM PRIVATE ${WDB_VULKAN_HEADERS_DIR} ${WDB_VULKAN_UTILITY_DIR})
  target_link_libraries(${f} PRIVATE wdb_common)
  target_link_options(${f} PRIVATE -fsanitize=fuzzer)
  add_dependencies(fuzz_all ${f})
endforeach()
target_compile_definitions(fuzz_template_blob PRIVATE VK_NO_PROTOTYPES)
target_link_libraries(fuzz_template_blob PRIVATE wdb_mirror_gen)
