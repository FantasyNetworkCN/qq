cmake_minimum_required(VERSION 3.20)
project(qq LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(OpenSSL REQUIRED)
pkg_check_modules(X11 REQUIRED x11 xft libpng)
pkg_check_modules(PNG REQUIRED libpng)
find_library(QRENCODE_LIBRARY NAMES qrencode)
if(NOT QRENCODE_LIBRARY)
    find_file(QRENCODE_LIBRARY NAMES libqrencode.so.4 REQUIRED
            PATHS /usr/lib/x86_64-linux-gnu /usr/lib)
endif()

add_executable(qq
        src/main.cpp
        src/login/qqloginapi.cpp
        src/login/qqloginapi.h
        src/protocol/qqcrypto.cpp
        src/protocol/qqcrypto.h
        src/protocol/qqpacket.cpp
        src/protocol/qqpacket.h
        src/protocol/qqqrcode.cpp
        src/protocol/qqqrcode.h
        src/protocol/qqtcp.cpp
        src/protocol/qqtcp.h
        src/protocol/qqwtlogin.cpp
        src/protocol/qqwtlogin.h
)
target_include_directories(qq PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/login
        ${CMAKE_CURRENT_SOURCE_DIR}/src/protocol
        ${X11_INCLUDE_DIRS}
)
target_link_directories(qq PRIVATE ${X11_LIBRARY_DIRS})
target_link_libraries(qq PRIVATE
        ${X11_LIBRARIES}
        OpenSSL::Crypto
        ${QRENCODE_LIBRARY}
        Threads::Threads
        dl
)

include(CTest)
if(BUILD_TESTING)
    add_executable(qq_protocol_tests
            tests/test_protocol.cpp
            src/protocol/qqcrypto.cpp
            src/protocol/qqpacket.cpp
            src/protocol/qqqrcode.cpp
            src/protocol/qqwtlogin.cpp
            src/protocol/qqtcp.cpp
    )
    target_include_directories(qq_protocol_tests PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/protocol
    )
    target_link_libraries(qq_protocol_tests PRIVATE
            OpenSSL::Crypto
            ${QRENCODE_LIBRARY}
            ${PNG_LIBRARIES}
    )
    add_test(NAME qq_protocol_tests COMMAND qq_protocol_tests)
endif()
