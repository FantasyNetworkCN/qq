# Qt6 cross-platform target (prototype shell).
# Enabled with -DQQ_BUILD_QT=ON; the X11 client remains the default target.
find_package(Qt6 REQUIRED COMPONENTS Widgets)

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

add_executable(qq_qt src/qt/main.cpp)
# The embedded signer resolves host symbols with dlsym(RTLD_DEFAULT); the
# executable must export its shims (OPENSSL_memory_*, gcov, ...).
set_target_properties(qq_qt PROPERTIES OUTPUT_NAME "qq-qt" ENABLE_EXPORTS ON)
target_link_libraries(qq_qt PRIVATE qq_core Qt6::Widgets)
