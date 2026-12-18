cmake_minimum_required(VERSION 3.20)
project(qq LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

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

find_package(Qt6 REQUIRED COMPONENTS Widgets Multimedia MultimediaWidgets)
pkg_check_modules(DBUS REQUIRED IMPORTED_TARGET dbus-1)

# Runtime resources are packaged under resources/ next to the executable.
configure_file(resources/qq-faces/names.json resources/qq-faces/names.json COPYONLY)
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

# QQ's SILK SDK lives in the official AVSDK library. The plugin also links
# Tencent's crash reporter, whose distribution expects libraries that are not
# present in a normal desktop process. Preload a SONAME-compatible, no-op
# shim so only the in-process codec is used.
add_library(qq_bugly_stub SHARED src/ui/bugly_stub.c)
set_target_properties(qq_bugly_stub PROPERTIES
        OUTPUT_NAME bugly
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)

add_library(qq_core STATIC
        src/login/qqloginapi.cpp
        src/protocol/qqcrypto.cpp
        src/protocol/qqavatar.cpp
        src/protocol/qqpacket.cpp
        src/protocol/qqqrcode.cpp
        src/protocol/qqsign.cpp
        src/protocol/qqtcp.cpp
        src/protocol/qqwtlogin.cpp
)
target_include_directories(qq_core PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/protocol
        ${CMAKE_CURRENT_SOURCE_DIR}/src/login
        ${PNG_INCLUDE_DIRS}
        ${JSONC_INCLUDE_DIRS}
)
target_link_libraries(qq_core PUBLIC
        qq_vmsign
        OpenSSL::Crypto
        OpenSSL::SSL
        ${PNG_LIBRARIES}
        ${ICU_LIBRARIES}
        ${JSONC_LIBRARIES}
        ${QRENCODE_LIBRARY}
        PkgConfig::AVFORMAT
        JPEG::JPEG
        ZLIB::ZLIB
        Threads::Threads
        ${CMAKE_DL_LIBS}
)

add_library(qq_widgets STATIC
        src/qt/client.cpp
        src/qt/controls.cpp
        src/qt/stickers.cpp
        src/qt/media_viewer.cpp
        src/qt/transfers.cpp
        src/ui/desktop_notify.cpp
        src/ui/voice_audio.cpp
)
target_link_libraries(qq_widgets PUBLIC
        qq_core Qt6::Widgets Qt6::Multimedia Qt6::MultimediaWidgets
        qq_image_loader qq_file_downloader
        PRIVATE PkgConfig::DBUS
)
add_dependencies(qq_widgets qq_bugly_stub)

add_executable(qq src/qt/main.cpp)
# The embedded signer resolves host symbols via dlsym(RTLD_DEFAULT).
set_target_properties(qq PROPERTIES ENABLE_EXPORTS ON)
if(WIN32)
    set_target_properties(qq PROPERTIES OUTPUT_NAME qq-qt)
endif()
target_link_libraries(qq PRIVATE qq_widgets)

include(CTest)
if(BUILD_TESTING)
    find_package(Qt6 REQUIRED COMPONENTS Test)
    add_executable(qq_widgets_tests tests/test_qt_client.cpp)
    target_link_libraries(qq_widgets_tests PRIVATE qq_widgets Qt6::Test)
    add_test(NAME qq_widgets_tests COMMAND qq_widgets_tests -platform offscreen)

    add_executable(qq_image_loader_tests tests/test_image_loader.cpp)
    target_link_libraries(qq_image_loader_tests PRIVATE qq_image_loader)
    add_test(NAME qq_image_loader_tests COMMAND qq_image_loader_tests)

    add_executable(qq_chat_history_tests tests/test_chat_history.cpp)
    target_include_directories(qq_chat_history_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_test(NAME qq_chat_history_tests COMMAND qq_chat_history_tests)

    add_executable(qq_file_downloader_tests tests/test_file_downloader.cpp)
    target_link_libraries(qq_file_downloader_tests PRIVATE qq_file_downloader)
    add_test(NAME qq_file_downloader_tests COMMAND qq_file_downloader_tests)

    add_executable(qq_voice_audio_tests tests/test_voice_audio.cpp src/ui/voice_audio.cpp)
    target_include_directories(qq_voice_audio_tests PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/src/protocol)
    target_link_libraries(qq_voice_audio_tests PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
    add_test(NAME qq_voice_audio_tests COMMAND qq_voice_audio_tests)

    add_executable(qq_protocol_tests tests/test_protocol.cpp)
    set_target_properties(qq_protocol_tests PROPERTIES ENABLE_EXPORTS ON)
    target_link_libraries(qq_protocol_tests PRIVATE qq_core)
    add_test(NAME qq_protocol_tests COMMAND qq_protocol_tests)

    add_executable(qq_image_upload_tests tests/test_image_upload.cpp)
    target_link_libraries(qq_image_upload_tests PRIVATE qq_core)
    add_test(NAME qq_image_upload_tests COMMAND qq_image_upload_tests)
    if(qq_signing_source)
        add_test(NAME qq_native_signing_tests COMMAND qq_protocol_tests --native-signing)
    endif()
endif()
