cmake_minimum_required(VERSION 4.3)
project(qq LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(X11 REQUIRED x11 xft libpng json-c)
find_path(NODE_INCLUDE_DIR node.h PATHS /usr/include/node REQUIRED)
find_library(NODE_LIBRARY node REQUIRED)
find_library(UV_LIBRARY uv REQUIRED)

add_executable(qq
        main.cpp
        qqloginapi.cpp
        qqloginapi.h
)
target_include_directories(qq PRIVATE
        ${NODE_INCLUDE_DIR}
        ${X11_INCLUDE_DIRS}
)
target_link_directories(qq PRIVATE ${X11_LIBRARY_DIRS})
target_link_libraries(qq PRIVATE
        ${X11_LIBRARIES}
        ${NODE_LIBRARY}
        ${UV_LIBRARY}
        Threads::Threads
        dl
)
set_target_properties(qq PROPERTIES ENABLE_EXPORTS TRUE)
target_link_options(qq PRIVATE
        -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports.map
)
