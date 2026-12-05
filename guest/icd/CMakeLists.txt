cmake_minimum_required(VERSION 3.16)
project(vulkan_virland LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND_CLIENT REQUIRED wayland-client)
pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols)
find_package(Threads REQUIRED)

pkg_get_variable(WL_PROTO_DIR wayland-protocols pkgdatadir)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

set(DMABUF_XML "${WL_PROTO_DIR}/unstable/linux-dmabuf/linux-dmabuf-unstable-v1.xml")
set(GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${GEN_DIR}")

add_custom_command(
    OUTPUT  "${GEN_DIR}/linux-dmabuf-unstable-v1-client-protocol.h"
    COMMAND ${WAYLAND_SCANNER} client-header "${DMABUF_XML}" "${GEN_DIR}/linux-dmabuf-unstable-v1-client-protocol.h"
    DEPENDS "${DMABUF_XML}"
)
add_custom_command(
    OUTPUT  "${GEN_DIR}/linux-dmabuf-unstable-v1-protocol.c"
    COMMAND ${WAYLAND_SCANNER} private-code "${DMABUF_XML}" "${GEN_DIR}/linux-dmabuf-unstable-v1-protocol.c"
    DEPENDS "${DMABUF_XML}"
)

add_library(vulkan_virland SHARED
    icd.cpp
    "${GEN_DIR}/linux-dmabuf-unstable-v1-protocol.c"
    "${GEN_DIR}/linux-dmabuf-unstable-v1-client-protocol.h"
)

target_include_directories(vulkan_virland PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../common"
    "${GEN_DIR}"
    ${WAYLAND_CLIENT_INCLUDE_DIRS}
)

target_link_libraries(vulkan_virland PRIVATE
    ${WAYLAND_CLIENT_LIBRARIES}
    Threads::Threads
)

target_compile_options(vulkan_virland PRIVATE
    -Wall -Wextra -Wno-unused-parameter -O2 -fvisibility=hidden
)

set(VGPU_ICD_LIB_PATH "${CMAKE_CURRENT_BINARY_DIR}/libvulkan_virland.so")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/virland_icd.json.in"
    "${CMAKE_CURRENT_BINARY_DIR}/virland_icd.json"
    @ONLY
)
