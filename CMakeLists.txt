cmake_minimum_required(VERSION 3.20)
project(qq LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

option(QQ_BUILD_X11 "Build the X11 (Linux) client" ON)
option(QQ_BUILD_QT "Build the Qt6 cross-platform shell" OFF)
if(WIN32)
    set(QQ_BUILD_X11 OFF CACHE BOOL "Build the X11 (Linux) client" FORCE)
endif()

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(ZLIB REQUIRED)
find_package(JPEG REQUIRED)
pkg_check_modules(PNG REQUIRED libpng)
pkg_check_modules(ICU REQUIRED icu-i18n icu-uc)
pkg_check_modules(JSONC REQUIRED IMPORTED_TARGET json-c)
pkg_check_modules(AVFORMAT REQUIRED IMPORTED_TARGET
        libavformat libavcodec libavutil libswscale)
find_library(QRENCODE_LIBRARY NAMES qrencode qrencode_static)
if(NOT QRENCODE_LIBRARY)
    find_file(QRENCODE_LIBRARY NAMES libqrencode.so.4
            PATHS /usr/lib/x86_64-linux-gnu /usr/lib)
endif()
if(NOT QRENCODE_LIBRARY)
    message(FATAL_ERROR "libqrencode not found (Linux: libqrencode-dev, Windows: vcpkg libqrencode)")
endif()

if(QQ_BUILD_X11)
    pkg_check_modules(X11 REQUIRED x11 xft libpng)
    pkg_check_modules(PANGO REQUIRED IMPORTED_TARGET pangoxft)
    pkg_check_modules(DBUS REQUIRED IMPORTED_TARGET dbus-1)
    pkg_check_modules(MPV REQUIRED IMPORTED_TARGET mpv)
    find_library(GIF_LIBRARY NAMES gif libgif.so.7 REQUIRED)
endif()

# Runtime resources are packaged under resources/ next to the executable.
file(GLOB face_icons CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/resources/qq-faces/*.png")
foreach(face_icon IN LISTS face_icons)
    get_filename_component(face_name "${face_icon}" NAME)
    configure_file("${face_icon}" "${CMAKE_CURRENT_BINARY_DIR}/resources/qq-faces/${face_name}" COPYONLY)
endforeach()

add_library(qq_vmsign STATIC src/security/vmsign.cpp)
target_include_directories(qq_vmsign PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(qq_vmsign PUBLIC ZLIB::ZLIB ${CMAKE_DL_LIBS})

add_library(qq_image_loader STATIC src/ui/image_loader.cpp)
target_include_directories(qq_image_loader PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(qq_image_loader PUBLIC Threads::Threads)

add_library(qq_file_downloader STATIC src/ui/file_downloader.cpp)
target_include_directories(qq_file_downloader PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(qq_file_downloader PUBLIC
        OpenSSL::SSL
        OpenSSL::Crypto
        Threads::Threads
)

if(QQ_BUILD_X11)
add_library(qq_composer STATIC src/ui/composer.cpp)
target_include_directories(qq_composer PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(qq_composer PUBLIC PkgConfig::PANGO)

add_library(qq_gif STATIC src/ui/gif_image.cpp)
target_include_directories(qq_gif PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(qq_gif PUBLIC ${GIF_LIBRARY})

# QQ's SILK SDK lives in the official AVSDK library. The plugin also links
# Tencent's crash reporter, whose distribution expects libraries that are not
# present in a normal desktop process. Preload a SONAME-compatible, no-op
# shim so only the in-process codec is used.
add_library(qq_bugly_stub SHARED src/ui/bugly_stub.c)
set_target_properties(qq_bugly_stub PROPERTIES
        OUTPUT_NAME bugly
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)

add_executable(qq
        src/main.cpp
        src/ui/x11composer.cpp
        src/ui/desktop_notify.cpp
        src/ui/desktop_notify.h
        src/ui/video_player.cpp
        src/ui/video_player.h
        src/ui/voice_audio.cpp
        src/ui/voice_audio.h
        src/ui/image_picker.cpp
        src/ui/image_picker.h
        src/login/qqloginapi.cpp
        src/login/qqloginapi.h
        src/protocol/qqcrypto.cpp
        src/protocol/qqcrypto.h
        src/protocol/qqavatar.cpp
        src/protocol/qqavatar.h
        src/protocol/qqpacket.cpp
        src/protocol/qqpacket.h
        src/protocol/qqqrcode.cpp
        src/protocol/qqqrcode.h
        src/protocol/qqsign.cpp
        src/protocol/qqsign.h
        src/protocol/qqtcp.cpp
        src/protocol/qqtcp.h
        src/protocol/qqwtlogin.cpp
        src/protocol/qqwtlogin.h
)
set_target_properties(qq PROPERTIES ENABLE_EXPORTS ON)
target_include_directories(qq PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/login
        ${CMAKE_CURRENT_SOURCE_DIR}/src/protocol
        ${X11_INCLUDE_DIRS}
        ${ICU_INCLUDE_DIRS}
)
target_link_directories(qq PRIVATE ${X11_LIBRARY_DIRS})
target_link_libraries(qq PRIVATE
        qq_vmsign
        qq_composer
        qq_image_loader
        qq_gif
        qq_file_downloader
        qq_bugly_stub
        PkgConfig::DBUS
        PkgConfig::JSONC
        PkgConfig::MPV
        PkgConfig::AVFORMAT
        ${X11_LIBRARIES}
        OpenSSL::Crypto
        OpenSSL::SSL
        ZLIB::ZLIB
        JPEG::JPEG
        ${QRENCODE_LIBRARY}
        ${ICU_LIBRARIES}
        Threads::Threads
        dl
)
endif() # QQ_BUILD_X11

option(QQ_BUILD_QT "Build the Qt6 cross-platform shell" OFF)
if(QQ_BUILD_QT)
    include(cmake/QQQt.cmake)
endif()

include(CTest)
if(BUILD_TESTING)
    if(QQ_BUILD_X11)
        add_executable(qq_composer_tests tests/test_composer.cpp)
        target_link_libraries(qq_composer_tests PRIVATE qq_composer)
        add_test(NAME qq_composer_tests COMMAND qq_composer_tests)
    endif()

    add_executable(qq_image_loader_tests tests/test_image_loader.cpp)
    target_link_libraries(qq_image_loader_tests PRIVATE qq_image_loader)
    add_test(NAME qq_image_loader_tests COMMAND qq_image_loader_tests)

    if(QQ_BUILD_X11)
        add_executable(qq_gif_image_tests tests/test_gif_image.cpp)
        target_link_libraries(qq_gif_image_tests PRIVATE qq_gif)
        add_test(NAME qq_gif_image_tests COMMAND qq_gif_image_tests)
    endif()

    add_executable(qq_chat_history_tests tests/test_chat_history.cpp)
    target_include_directories(qq_chat_history_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_test(NAME qq_chat_history_tests COMMAND qq_chat_history_tests)

    add_executable(qq_file_downloader_tests tests/test_file_downloader.cpp)
    target_link_libraries(qq_file_downloader_tests PRIVATE qq_file_downloader)
    add_test(NAME qq_file_downloader_tests COMMAND qq_file_downloader_tests)

    add_executable(qq_photo_viewer_tests tests/test_photo_viewer.cpp)
    target_include_directories(qq_photo_viewer_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_test(NAME qq_photo_viewer_tests COMMAND qq_photo_viewer_tests)

    if(QQ_BUILD_X11)
        add_executable(qq_voice_audio_tests tests/test_voice_audio.cpp src/ui/voice_audio.cpp)
        target_include_directories(qq_voice_audio_tests PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/src
                ${CMAKE_CURRENT_SOURCE_DIR}/src/protocol
        )
        target_link_libraries(qq_voice_audio_tests PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
        add_test(NAME qq_voice_audio_tests COMMAND qq_voice_audio_tests)
    endif()

    add_executable(qq_protocol_tests
            tests/test_protocol.cpp
            src/protocol/qqcrypto.cpp
            src/protocol/qqavatar.cpp
            src/protocol/qqpacket.cpp
            src/protocol/qqqrcode.cpp
            src/protocol/qqsign.cpp
            src/protocol/qqwtlogin.cpp
            src/protocol/qqtcp.cpp
    )
    set_target_properties(qq_protocol_tests PROPERTIES ENABLE_EXPORTS ON)
    target_include_directories(qq_protocol_tests PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/protocol
    )
    target_link_libraries(qq_protocol_tests PRIVATE
            qq_vmsign
        OpenSSL::Crypto
            OpenSSL::SSL
            ZLIB::ZLIB
            JPEG::JPEG
            ${QRENCODE_LIBRARY}
            ${ICU_LIBRARIES}
            ${PNG_LIBRARIES}
            PkgConfig::AVFORMAT
            PkgConfig::JSONC
            ${CMAKE_DL_LIBS}
            Threads::Threads
    )
    add_test(NAME qq_protocol_tests COMMAND qq_protocol_tests)
    add_executable(qq_image_upload_tests
            tests/test_image_upload.cpp
            src/protocol/qqcrypto.cpp
            src/protocol/qqavatar.cpp
            src/protocol/qqpacket.cpp
            src/protocol/qqqrcode.cpp
            src/protocol/qqsign.cpp
            src/protocol/qqtcp.cpp
    )
    target_include_directories(qq_image_upload_tests PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/protocol
    )
    target_link_libraries(qq_image_upload_tests PRIVATE
            qq_vmsign
        OpenSSL::Crypto OpenSSL::SSL ZLIB::ZLIB JPEG::JPEG
            ${QRENCODE_LIBRARY} ${ICU_LIBRARIES} ${PNG_LIBRARIES}
            PkgConfig::AVFORMAT PkgConfig::JSONC ${CMAKE_DL_LIBS} Threads::Threads
    )
    add_test(NAME qq_image_upload_tests COMMAND qq_image_upload_tests)
    if(qq_signing_source)
        add_test(NAME qq_native_signing_tests COMMAND qq_protocol_tests --native-signing)
    endif()
endif()
