find_package(OpenCV 5 REQUIRED COMPONENTS core imgproc imgcodecs)
pkg_check_modules(WAYLAND REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(CAIRO REQUIRED IMPORTED_TARGET cairo)
pkg_check_modules(PANGOCAIRO REQUIRED IMPORTED_TARGET pangocairo)
pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
if(NOT WAYLAND_PROTOCOLS_DIR)
    set(WAYLAND_PROTOCOLS_DIR "/usr/share/wayland-protocols")
endif()
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

function(helper_protocol xml)
    get_filename_component(name "${xml}" NAME_WE)
    set(header "${CMAKE_CURRENT_BINARY_DIR}/${name}-client-protocol.h")
    set(code "${CMAKE_CURRENT_BINARY_DIR}/${name}-protocol.c")
    add_custom_command(
        OUTPUT "${header}" "${code}"
        COMMAND "${WAYLAND_SCANNER}" client-header "${xml}" "${header}"
        COMMAND "${WAYLAND_SCANNER}" private-code "${xml}" "${code}"
        DEPENDS "${xml}"
        VERBATIM
    )
    target_sources(hyprptr-helper PRIVATE "${header}" "${code}")
endfunction()

add_library(hyprptr_detector STATIC detector.cpp)
# Use the requested shared libraries directly. The installed OpenCV targets
# otherwise place imgproc's internal dependencies on the executable link line.
target_link_libraries(hyprptr_detector PUBLIC hyprptr_common opencv_core
    PRIVATE "$<TARGET_LINKER_FILE:opencv_imgproc>" "$<TARGET_LINKER_FILE:opencv_imgcodecs>")
target_compile_options(hyprptr_detector PRIVATE -Wall -Wextra -Wpedantic)

add_executable(hyprptr-helper main.cpp wayland_app.cpp screencopy.cpp renderer.cpp)
target_include_directories(hyprptr-helper PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(hyprptr-helper PRIVATE hyprptr_detector PkgConfig::WAYLAND
    PkgConfig::CAIRO PkgConfig::PANGOCAIRO "$<TARGET_LINKER_FILE:opencv_imgproc>")
target_compile_options(hyprptr-helper PRIVATE -Wall -Wextra -Wpedantic)
install(TARGETS hyprptr-helper RUNTIME DESTINATION bin)

helper_protocol("${PROJECT_SOURCE_DIR}/protocols/wlr-layer-shell-unstable-v1.xml")

# The scanner expects v1 events to precede the v2 request in the XML.
# They have separate opcode sequences, so moving this request past events is wire-compatible.
set(screencopy_xml "${PROJECT_SOURCE_DIR}/protocols/wlr-screencopy-unstable-v1.xml")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${screencopy_xml}")
file(READ "${screencopy_xml}" screencopy_protocol)
string(REGEX REPLACE
    "(    <request name=\"copy_with_damage\"[^>]*>[^<]*<arg[^>]*>[^<]*</request>\n\n)(.*)(    <event name=\"damage\")"
    "\\2\\1\\3" screencopy_protocol "${screencopy_protocol}")
set(scanner_xml "${CMAKE_CURRENT_BINARY_DIR}/wlr-screencopy-unstable-v1.xml")
file(CONFIGURE OUTPUT "${scanner_xml}" CONTENT "${screencopy_protocol}" @ONLY)
helper_protocol("${scanner_xml}")
helper_protocol("${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml")
helper_protocol("${WAYLAND_PROTOCOLS_DIR}/stable/viewporter/viewporter.xml")
helper_protocol("${WAYLAND_PROTOCOLS_DIR}/staging/fractional-scale/fractional-scale-v1.xml")

if(HYPRPTR_BUILD_TESTS)
    enable_testing()
    add_executable(test_detector test_detector.cpp)
    target_link_libraries(test_detector PRIVATE hyprptr_detector
        "$<TARGET_LINKER_FILE:opencv_imgproc>" "$<TARGET_LINKER_FILE:opencv_imgcodecs>")
    target_compile_options(test_detector PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME test_detector COMMAND test_detector)
endif()
