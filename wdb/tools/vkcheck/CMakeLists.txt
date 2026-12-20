# vkcheck: loads libvulkan.so.1 with the normal loader (implicit layers enabled), creates an instance and a
# device on every physical device, does one fenced queue submit and exits. Standalone (does not use
# tools/common); Linux only; static libstdc++/libgcc, glibc only. Runs inside pressure-vessel.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND WDB_BUILD_TOOLS)
  add_executable(vkcheck vkcheck.cpp)
  target_include_directories(vkcheck SYSTEM PRIVATE ${WDB_VULKAN_HEADERS_DIR})
  target_compile_definitions(vkcheck PRIVATE VK_NO_PROTOTYPES)
  target_link_libraries(vkcheck PRIVATE ${CMAKE_DL_LIBS})
  target_link_options(vkcheck PRIVATE ${WDB_STATIC_RUNTIME} -Wl,--as-needed -Wl,-z,relro -Wl,-z,now)
endif()
