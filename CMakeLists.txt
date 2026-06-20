cmake_minimum_required(VERSION 3.15...4.0)

project(deskart)

set(CMAKE_CXX_STANDARD 23)
add_compile_options(-Wall -Wextra -Wpedantic)

add_executable(deskart src/main.cpp src/xcb.cpp)
target_link_libraries(deskart xcb xcb-xinput xcb-render cairo)
