pkg_check_modules(HYPRLAND REQUIRED IMPORTED_TARGET hyprland)
pkg_check_modules(LUA REQUIRED IMPORTED_TARGET lua)

add_library(hyprptr SHARED plugin_main.cpp state.cpp cursor_magnifier.cpp ipc_server.cpp)
set_target_properties(hyprptr PROPERTIES PREFIX "lib" OUTPUT_NAME "hyprptr"
    POSITION_INDEPENDENT_CODE ON)
target_link_libraries(hyprptr PRIVATE hyprptr_common PkgConfig::HYPRLAND PkgConfig::LUA ${CMAKE_DL_LIBS})
target_compile_options(hyprptr PRIVATE -Wall -Wextra)

if(HYPRPTR_BUILD_TESTS)
    enable_testing()
    add_executable(test_plugin_logic test_plugin_logic.cpp state.cpp)
    target_link_libraries(test_plugin_logic PRIVATE hyprptr_common)
    target_compile_options(test_plugin_logic PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME test_plugin_logic COMMAND test_plugin_logic)
endif()
