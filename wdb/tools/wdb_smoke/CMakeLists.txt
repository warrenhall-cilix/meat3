# wdb_smoke: headless (plus optional windowed) Vulkan smoke test for mirror mode. Linux only; static libstdc++/libgcc,
# glibc only; dlopens libvulkan.so.1 (implicit layers stay enabled, so the WDB layer applies). The pure helpers in
# smoke_logic.h are unit-tested natively (wdb_smoke_tests).
get_property(_wdbt_added GLOBAL PROPERTY WDBT_COMMON_ADDED)
if(NOT _wdbt_added)
  set_property(GLOBAL PROPERTY WDBT_COMMON_ADDED TRUE)
  add_subdirectory(${PROJECT_SOURCE_DIR}/tools/common ${PROJECT_BINARY_DIR}/tools/common)
endif()

if(WDB_BUILD_TESTS)
  add_executable(wdb_smoke_tests ${PROJECT_SOURCE_DIR}/tools/common/tests/main.cpp tests/test_smoke_logic.cpp tests/test_afr_dep_logic.cpp tests/test_gamelike_logic.cpp)
  target_include_directories(wdb_smoke_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_include_directories(wdb_smoke_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party)
  add_test(NAME wdb_smoke COMMAND wdb_smoke_tests)
endif()

if(TARGET wdb_tools_common)
  set(_smoke_shaders smoke_xform.comp smoke_desc.comp smoke_bda.comp smoke_rect.vert smoke_rect.frag smoke_tex.frag smoke_texarr.frag smoke_load.frag smoke_content.frag smoke_gl.vert smoke_gl.frag smoke_gl_pass.frag smoke_bufstate.comp smoke_bufstate.frag smoke_upro.comp
    smoke_split_w.comp smoke_split_w.frag smoke_split_rq.comp smoke_split.rgen smoke_split.rmiss smoke_split.rchit)
  foreach(s ${_smoke_shaders})
    if(NOT EXISTS ${PROJECT_SOURCE_DIR}/tools/common/shaders/${s}.spv.h)
      message(FATAL_ERROR "wdb_smoke: tools/common/shaders/${s}.spv.h is missing; run tools/common/shaders/build_smoke.sh and commit the headers")
    endif()
  endforeach()
  wdbt_add_tool(wdb_smoke main.cpp)
  target_sources(wdb_smoke PRIVATE vk.cpp window.cpp common.cpp scenarios.cpp sc_basic.cpp sc_mt_submit.cpp sc_sync.cpp sc_query_desc.cpp
    sc_mem.cpp sc_bda_present.cpp sc_degrade.cpp sc_afr.cpp sc_afr_dep.cpp sc_afr_gamelike.cpp sc_thread_exit.cpp sc_bda_capture.cpp)
  target_include_directories(wdb_smoke PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
endif()
