cmake_minimum_required(VERSION 4.3)
project(qq LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(OpenSSL REQUIRED)
pkg_check_modules(X11 REQUIRED x11 xft libpng json-c)

add_executable(qq
        main.cpp
        qqcrypto.cpp
        qqcrypto.h
        qqpacket.cpp
        qqpacket.h
        qqtcp.cpp
        qqtcp.h
        qqloginapi.cpp
        qqloginapi.h
)
target_include_directories(qq PRIVATE
        ${X11_INCLUDE_DIRS}
)
target_link_directories(qq PRIVATE ${X11_LIBRARY_DIRS})
target_link_libraries(qq PRIVATE
        ${X11_LIBRARIES}
        OpenSSL::Crypto
        Threads::Threads
        dl
)
