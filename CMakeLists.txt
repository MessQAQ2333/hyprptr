cmake_minimum_required(VERSION 3.24)
project(hyprptr VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(HYPRPTR_BUILD_PLUGIN "Build Hyprland plugin libhyprptr.so" ON)
option(HYPRPTR_BUILD_HELPER "Build Wayland overlay & OpenCV helper" ON)
option(HYPRPTR_BUILD_CTL "Build hyprptr-ctl CLI" ON)
option(HYPRPTR_BUILD_TESTS "Build unit tests" ON)

find_package(PkgConfig REQUIRED)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_package(nlohmann_json REQUIRED)
pkg_check_modules(TOMLPP REQUIRED IMPORTED_TARGET tomlplusplus)
pkg_check_modules(XKBCOMMON REQUIRED IMPORTED_TARGET xkbcommon)
pkg_get_variable(XKBCOMMON_INCLUDEDIR xkbcommon includedir)
if(NOT XKBCOMMON_INCLUDEDIR)
    set(XKBCOMMON_INCLUDEDIR "/usr/include")
endif()
set(XKB_KEYSYMS_HEADER "${XKBCOMMON_INCLUDEDIR}/xkbcommon/xkbcommon-keysyms.h")
set(GENERATED_KEYSYMS_INC "${CMAKE_CURRENT_BINARY_DIR}/generated/keysyms_table.inc")
add_custom_command(
    OUTPUT "${GENERATED_KEYSYMS_INC}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/gen_keysyms.py"
            "${XKB_KEYSYMS_HEADER}" "${GENERATED_KEYSYMS_INC}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/cmake/gen_keysyms.py" "${XKB_KEYSYMS_HEADER}"
    VERBATIM
)

# Common static library (built with -fPIC so it can link into libhyprptr.so)
set(HYPRPTR_COMMON_SOURCES
    src/common/log.cpp
    src/common/config.cpp
    src/common/protocol.cpp
    src/common/hints.cpp
    src/common/bisect.cpp
    src/common/movement.cpp
)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/common/config.cpp")
    add_library(hyprptr_common STATIC ${HYPRPTR_COMMON_SOURCES} "${GENERATED_KEYSYMS_INC}")
    set_target_properties(hyprptr_common PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_include_directories(hyprptr_common
        PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
        PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated"
    )
    target_link_libraries(hyprptr_common PUBLIC
        nlohmann_json::nlohmann_json
        PkgConfig::TOMLPP
        PkgConfig::XKBCOMMON
    )
    target_compile_options(hyprptr_common PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(HYPRPTR_BUILD_CTL AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/ctl/main.cpp")
    add_executable(hyprptr-ctl src/ctl/main.cpp)
    target_link_libraries(hyprptr-ctl PRIVATE hyprptr_common)
    target_compile_options(hyprptr-ctl PRIVATE -Wall -Wextra -Wpedantic)
    install(TARGETS hyprptr-ctl RUNTIME DESTINATION bin)
endif()

if(HYPRPTR_BUILD_PLUGIN AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/plugin/CMakeLists.txt")
    add_subdirectory(src/plugin)
endif()

if(HYPRPTR_BUILD_HELPER AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/helper/CMakeLists.txt")
    add_subdirectory(src/helper)
endif()

if(HYPRPTR_BUILD_TESTS)
    enable_testing()
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
        add_subdirectory(tests)
    endif()
endif()
