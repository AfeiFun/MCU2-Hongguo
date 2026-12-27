cmake_minimum_required(VERSION 3.18)
project(tesla_hongguo VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(BUILD_CAR_DAEMON "Build Tesla MCU2 car daemon (hongguod + hongguo-shell)" OFF)

find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(ZLIB REQUIRED)

# Ensure zero AVX/AVX2 instructions for Intel Atom MCU2 compatibility
if(UNIX AND NOT APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    add_compile_options(-march=x86-64 -mtune=generic)
endif()

# --- QuickJS-NG static library (~600 KB) ---
set(QJS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/quickjs)
add_library(qjs_static STATIC
    ${QJS_DIR}/cutils.c
    ${QJS_DIR}/libbf.c
    ${QJS_DIR}/libregexp.c
    ${QJS_DIR}/libunicode.c
    ${QJS_DIR}/quickjs.c
)
target_include_directories(qjs_static PUBLIC ${QJS_DIR})
target_compile_definitions(qjs_static PRIVATE _GNU_SOURCE CONFIG_VERSION="0.9.0")
target_compile_options(qjs_static PRIVATE -O2 -w)
if(UNIX AND NOT APPLE)
    target_link_libraries(qjs_static PUBLIC m dl Threads::Threads)
else()
    target_link_libraries(qjs_static PUBLIC m Threads::Threads)
endif()

# --- QR Code generator static library ---
add_library(qrcodegen_static STATIC
    third_party/qrcodegen/qrcodegen.c
)
target_include_directories(qrcodegen_static PUBLIC third_party/qrcodegen)
target_compile_options(qrcodegen_static PRIVATE -O2 -w)

# --- Core protocol + HTTP + Storage + MP4 library ---
add_library(hongguo_core STATIC
    src/common/log.cpp
    src/net/http_client.cpp
    src/protocol/qjs_host.cpp
    src/storage/user_store.cpp
    src/media/mp4_demuxer.cpp
)
target_include_directories(hongguo_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
)
target_link_libraries(hongguo_core PUBLIC
    qjs_static
    OpenSSL::SSL
    OpenSSL::Crypto
    ZLIB::ZLIB
    Threads::Threads
)
target_compile_options(hongguo_core PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)

# --- Protocol & MP4 live verification tests ---
add_executable(test_protocol tests/test_protocol.cpp)
target_link_libraries(test_protocol PRIVATE hongguo_core)
target_compile_options(test_protocol PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)

add_executable(test_mp4 tests/test_mp4.cpp)
target_link_libraries(test_mp4 PRIVATE hongguo_core)
target_compile_options(test_mp4 PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)

# --- Full Tesla MCU2 native daemon + shell ---
if(BUILD_CAR_DAEMON)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(ALSA REQUIRED alsa)
    pkg_check_modules(AVCODEC REQUIRED libavcodec)
    pkg_check_modules(AVUTIL REQUIRED libavutil)
    pkg_check_modules(SWRESAMPLE REQUIRED libswresample)
    pkg_check_modules(LIBVA REQUIRED libva libva-drm)
    pkg_check_modules(X11 REQUIRED x11 xext)
    pkg_check_modules(EGL REQUIRED egl)
    pkg_check_modules(GLESV2 REQUIRED glesv2)
    pkg_check_modules(FREETYPE REQUIRED freetype2)

    # Dear ImGui static library (GLES2 + FreeType CJK)
    set(IMGUI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui)
    add_library(imgui_static STATIC
        ${IMGUI_DIR}/imgui.cpp
        ${IMGUI_DIR}/imgui_draw.cpp
        ${IMGUI_DIR}/imgui_tables.cpp
        ${IMGUI_DIR}/imgui_widgets.cpp
        ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp
        ${IMGUI_DIR}/misc/freetype/imgui_freetype.cpp
    )
    target_include_directories(imgui_static PUBLIC
        ${IMGUI_DIR}
        ${IMGUI_DIR}/backends
        ${IMGUI_DIR}/misc/freetype
        ${FREETYPE_INCLUDE_DIRS}
        ${GLESV2_INCLUDE_DIRS}
    )
    target_compile_definitions(imgui_static PUBLIC
        IMGUI_IMPL_OPENGL_ES2
        IMGUI_ENABLE_FREETYPE
    )
    target_compile_options(imgui_static PRIVATE -O2 -w)
    target_link_libraries(imgui_static PUBLIC ${FREETYPE_LIBRARIES} ${GLESV2_LIBRARIES})

    add_executable(hongguod
        src/main.cpp
        src/media/vaapi_decoder.cpp
        src/media/audio_decoder.cpp
        src/media/player.cpp
        src/tesla/audio_out.cpp
        src/tesla/tesla_dbus.cpp
        src/tesla/touch_input.cpp
        src/net/qr_search_server.cpp
        src/ui/cover_cache.cpp
        src/ui/app_ui.cpp
        src/video/egl_app_host.cpp
    )
    target_compile_definitions(hongguod PRIVATE HG_ENABLE_VAAPI)
    target_include_directories(hongguod PRIVATE
        ${ALSA_INCLUDE_DIRS}
        ${AVCODEC_INCLUDE_DIRS}
        ${AVUTIL_INCLUDE_DIRS}
        ${SWRESAMPLE_INCLUDE_DIRS}
        ${LIBVA_INCLUDE_DIRS}
        ${X11_INCLUDE_DIRS}
        ${EGL_INCLUDE_DIRS}
        ${GLESV2_INCLUDE_DIRS}
        ${FREETYPE_INCLUDE_DIRS}
    )
    target_link_libraries(hongguod PRIVATE
        hongguo_core
        imgui_static
        qrcodegen_static
        ${ALSA_LIBRARIES}
        ${AVCODEC_LIBRARIES}
        ${AVUTIL_LIBRARIES}
        ${SWRESAMPLE_LIBRARIES}
        ${LIBVA_LIBRARIES}
        ${X11_LIBRARIES}
        ${EGL_LIBRARIES}
        ${GLESV2_LIBRARIES}
        ${FREETYPE_LIBRARIES}
        Threads::Threads
        m
    )
    target_compile_options(hongguod PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)

    # Lightweight 25KB native X11 sentinel for WebApp.tesla.hongguo
    add_executable(hongguo-shell src/shell/hongguo_shell.cpp)
    target_include_directories(hongguo-shell PRIVATE ${X11_INCLUDE_DIRS})
    target_link_libraries(hongguo-shell PRIVATE ${X11_LIBRARIES})
    target_compile_options(hongguo-shell PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)

    # Full FFmpeg decode test (verifies real H.264/HEVC + AAC decode in Linux container)
    add_executable(test_decode
        tests/test_decode.cpp
        src/media/vaapi_decoder.cpp
        src/media/audio_decoder.cpp
    )
    target_compile_definitions(test_decode PRIVATE HG_ENABLE_VAAPI)
    target_include_directories(test_decode PRIVATE
        ${AVCODEC_INCLUDE_DIRS}
        ${AVUTIL_INCLUDE_DIRS}
        ${SWRESAMPLE_INCLUDE_DIRS}
        ${LIBVA_INCLUDE_DIRS}
    )
    target_link_libraries(test_decode PRIVATE
        hongguo_core
        ${AVCODEC_LIBRARIES}
        ${AVUTIL_LIBRARIES}
        ${SWRESAMPLE_LIBRARIES}
        ${LIBVA_LIBRARIES}
    )
    target_compile_options(test_decode PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter)
endif()
