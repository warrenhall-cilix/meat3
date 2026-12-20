# uffd_probe: dirty-page tracking probe (userfaultfd WP sync/async, soft-dirty).
# Linux only; links libstdc++/libgcc statically and needs glibc alone, so it runs inside
# the Steam Linux Runtime (pressure-vessel) as well as on the host.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(uffd_probe uffd_probe.cpp)
  target_link_libraries(uffd_probe PRIVATE Threads::Threads)
  target_link_options(uffd_probe PRIVATE ${WDB_STATIC_RUNTIME} -Wl,-z,relro -Wl,-z,now)
  install(TARGETS uffd_probe RUNTIME DESTINATION bin)
endif()

# Pure-logic unit tests build on any host.
if(WDB_BUILD_TESTS)
  add_executable(uffd_probe_logic_tests test_probe_logic.cpp)
  target_include_directories(uffd_probe_logic_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_include_directories(uffd_probe_logic_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party)
  add_test(NAME uffd_probe_logic COMMAND uffd_probe_logic_tests)
endif()
