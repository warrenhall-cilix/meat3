# xfer_probe: the AFR Stage 2b transport protocol outside the layer (docs/stage2b/P2-transport.md 10.2). Linux only, like
# the other probes; shipped in the kit (scripts/package.sh) and run by scripts/test-afr-lavapipe.sh step 7.0.
get_property(_wdbt_added GLOBAL PROPERTY WDBT_COMMON_ADDED)
if(NOT _wdbt_added)
  set_property(GLOBAL PROPERTY WDBT_COMMON_ADDED TRUE)
  add_subdirectory(${PROJECT_SOURCE_DIR}/tools/common ${PROJECT_BINARY_DIR}/tools/common)
endif()
if(NOT TARGET wdb_tools_common)
  return()
endif()
wdbt_add_tool(xfer_probe xfer_probe.cpp)
