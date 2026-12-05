cmake_minimum_required(VERSION 3.16)
project(vgpu_virgl_fresh LANGUAGES C)

find_package(PkgConfig REQUIRED)
pkg_check_modules(WL REQUIRED wayland-client wayland-egl egl glesv2)
pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols)
pkg_get_variable(WL_PROTO_DIR wayland-protocols pkgdatadir)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

set(XDG_SHELL_XML "${WL_PROTO_DIR}/stable/xdg-shell/xdg-shell.xml")
set(GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${GEN_DIR}")
add_custom_command(
    OUTPUT "${GEN_DIR}/xdg-shell-client-protocol.h" "${GEN_DIR}/xdg-shell-protocol.c"
    COMMAND ${WAYLAND_SCANNER} client-header "${XDG_SHELL_XML}" "${GEN_DIR}/xdg-shell-client-protocol.h"
    COMMAND ${WAYLAND_SCANNER} private-code "${XDG_SHELL_XML}" "${GEN_DIR}/xdg-shell-protocol.c"
    DEPENDS "${XDG_SHELL_XML}")

add_executable(virgl-fresh main.c "${GEN_DIR}/xdg-shell-protocol.c")
target_include_directories(virgl-fresh PRIVATE "${GEN_DIR}" ${WL_INCLUDE_DIRS})
target_compile_options(virgl-fresh PRIVATE -O2 -Wall)
target_link_libraries(virgl-fresh PRIVATE ${WL_LIBRARIES})
