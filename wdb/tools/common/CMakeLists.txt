# Shared helpers for the probe tools (tools/p2p_bench, tools/probes/{bda_probe,hostshare}).
# Added once, from whichever tool's CMakeLists.txt is processed first.

# Pure-logic unit tests build everywhere (no Vulkan, no Linux-only code).
if(WDB_BUILD_TESTS)
  add_executable(wdb_tools_tests tests/main.cpp tests/test_logic.cpp)
  target_include_directories(wdb_tools_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_include_directories(wdb_tools_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party)
  add_test(NAME tools COMMAND wdb_tools_tests)
endif()

option(WDB_BUILD_TOOLS "Build the probe tools (Linux only; needs the SPIR-V headers, see tools/common/shaders)" ON)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND WDB_BUILD_TOOLS)
  # Compiled shaders: checked-in headers, else generated here if glslangValidator exists, else stop clearly.
  set(WDBT_SPV_NAMES bda_read bw_read)
  set(WDBT_SHADER_DIR ${CMAKE_CURRENT_SOURCE_DIR}/shaders)
  set(_missing FALSE)
  foreach(n ${WDBT_SPV_NAMES})
    if(NOT EXISTS ${WDBT_SHADER_DIR}/${n}.spv.h)
      set(_missing TRUE)
    endif()
  endforeach()
  if(_missing)
    find_program(WDBT_GLSLANG glslangValidator)
    if(WDBT_GLSLANG)
      set(WDBT_GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/gen)
      execute_process(COMMAND ${WDBT_SHADER_DIR}/build.sh ${WDBT_GEN_DIR}/shaders
        RESULT_VARIABLE _rc OUTPUT_QUIET)
      if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "tools/common/shaders/build.sh failed")
      endif()
    else()
      message(FATAL_ERROR
        "tools/common: compiled SPIR-V headers (tools/common/shaders/*.spv.h) are missing and glslangValidator "
        "was not found. Run tools/common/shaders/build.sh where glslang is available (sniper SDK container / "
        "Debian glslang-tools) and commit the headers, or configure with -DWDB_BUILD_TOOLS=OFF.")
    endif()
  endif()

  add_library(wdb_tools_common STATIC report.cpp vkh.cpp shaders.cpp)
  target_include_directories(wdb_tools_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
  if(_missing)
    target_include_directories(wdb_tools_common PUBLIC ${WDBT_GEN_DIR})
  endif()
  target_include_directories(wdb_tools_common SYSTEM PUBLIC ${WDB_VULKAN_HEADERS_DIR})
  target_compile_definitions(wdb_tools_common PUBLIC VK_NO_PROTOTYPES)
  target_link_libraries(wdb_tools_common PUBLIC wdb_common Threads::Threads ${CMAKE_DL_LIBS})

  # Helper for the tools: static libstdc++/libgcc, glibc only.
  function(wdbt_add_tool target source)
    add_executable(${target} ${source})
    target_link_libraries(${target} PRIVATE wdb_tools_common)
    target_link_options(${target} PRIVATE ${WDB_STATIC_RUNTIME} -Wl,--as-needed -Wl,-z,relro -Wl,-z,now)
  endfunction()
endif()
