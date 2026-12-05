cmake_minimum_required(VERSION 3.16)
project(virland_proxy LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(virland-proxy
    main.cpp
    transport.cpp
    drm_client.cpp
)

target_include_directories(virland-proxy PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../common
)

target_compile_options(virland-proxy PRIVATE
    -Wall -Wextra -Wno-unused-parameter -O2
)

find_package(Threads REQUIRED)
target_link_libraries(virland-proxy PRIVATE Threads::Threads)
