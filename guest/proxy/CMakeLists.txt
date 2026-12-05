cmake_minimum_required(VERSION 3.16)
project(vgpu_wayland_proxy LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(vgpu-wayland-proxy
    main.cpp
    transport.cpp
    drm_client.cpp
)

target_include_directories(vgpu-wayland-proxy PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../common
)

target_compile_options(vgpu-wayland-proxy PRIVATE
    -Wall -Wextra -Wno-unused-parameter -O2
)

find_package(Threads REQUIRED)
target_link_libraries(vgpu-wayland-proxy PRIVATE Threads::Threads)
