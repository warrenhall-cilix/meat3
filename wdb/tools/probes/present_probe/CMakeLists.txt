# present_probe: can a queue family other than the graphics one present to a window surface, and does work on it run while
# the graphics queue is busy (ruling 22, docs/stage2b/background/present-probe.md). Runs without the WDB layer. Linux only;
# static libstdc++/libgcc, glibc only; dlopens libvulkan.so.1 and libxcb.so.1. The pure logic (present_logic.h) is
# unit-tested on any host.
get_property(_wdbt_added GLOBAL PROPERTY WDBT_COMMON_ADDED)
if(NOT _wdbt_added)
  set_property(GLOBAL PROPERTY WDBT_COMMON_ADDED TRUE)
  add_subdirectory(${PROJECT_SOURCE_DIR}/tools/common ${PROJECT_BINARY_DIR}/tools/common)
endif()

if(WDB_BUILD_TESTS)
  add_executable(present_probe_logic_tests ${PROJECT_SOURCE_DIR}/tools/common/tests/main.cpp test_present_logic.cpp)
  target_include_directories(present_probe_logic_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/tools/common)
  target_include_directories(present_probe_logic_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party)
  add_test(NAME present_probe_logic COMMAND present_probe_logic_tests)
endif()

if(TARGET wdb_tools_common)
  foreach(s backlog.vert backlog.frag)
    if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/${s}.spv.h)
      message(FATAL_ERROR "present_probe: shaders/${s}.spv.h is missing; run tools/probes/present_probe/shaders/build.sh and commit the headers")
    endif()
  endforeach()
  wdbt_add_tool(present_probe present_probe.cpp)
  target_sources(present_probe PRIVATE xwindow.cpp)
  target_include_directories(present_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
endif()
