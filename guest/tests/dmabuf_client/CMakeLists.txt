cmake_minimum_required(VERSION 3.16)
project(vgpu_dmabuf_client LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND_CLIENT REQUIRED wayland-client)
pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols)

pkg_get_variable(WL_PROTO_DIR wayland-protocols pkgdatadir)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

set(XDG_SHELL_XML "${WL_PROTO_DIR}/stable/xdg-shell/xdg-shell.xml")
set(DMABUF_XML    "${WL_PROTO_DIR}/unstable/linux-dmabuf/linux-dmabuf-unstable-v1.xml")

set(GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${GEN_DIR}")

function(gen_wl_proto XML NAME)
    add_custom_command(
        OUTPUT  "${GEN_DIR}/${NAME}-client-protocol.h"
        COMMAND ${WAYLAND_SCANNER} client-header "${XML}" "${GEN_DIR}/${NAME}-client-protocol.h"
        DEPENDS "${XML}"
    )
    add_custom_command(
        OUTPUT  "${GEN_DIR}/${NAME}-protocol.c"
        COMMAND ${WAYLAND_SCANNER} private-code "${XML}" "${GEN_DIR}/${NAME}-protocol.c"
        DEPENDS "${XML}"
    )
endfunction()

gen_wl_proto("${XDG_SHELL_XML}" "xdg-shell")
gen_wl_proto("${DMABUF_XML}"    "linux-dmabuf-unstable-v1")

add_executable(dmabuf_client
    main.cpp
    "${GEN_DIR}/xdg-shell-protocol.c"
    "${GEN_DIR}/xdg-shell-client-protocol.h"
    "${GEN_DIR}/linux-dmabuf-unstable-v1-protocol.c"
    "${GEN_DIR}/linux-dmabuf-unstable-v1-client-protocol.h"
)

target_include_directories(dmabuf_client PRIVATE
    "${GEN_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../../common"
    ${WAYLAND_CLIENT_INCLUDE_DIRS}
)

target_link_libraries(dmabuf_client PRIVATE
    ${WAYLAND_CLIENT_LIBRARIES}
)

target_compile_options(dmabuf_client PRIVATE
    -Wall -Wextra -Wno-unused-parameter -O2
)
