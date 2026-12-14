# spotcord - one tree, three platforms.
#
#   Windows : MSVC + Direct3D 11 (win32 window, WinHTTP, DPAPI token import)
#   Linux   : GLFW + OpenGL 3, libcurl, BSD sockets, XDG autostart
#   macOS   : the same as Linux, with a LaunchAgent for autostart
#
# Windows is built by build.bat (or `cmake -S . -B build` here); Linux and macOS
# use build.sh. A Windows machine cannot emit Linux ELF or macOS Mach-O output,
# so the POSIX targets have to be built on a POSIX host.

cmake_minimum_required(VERSION 3.20)
project(spotcord LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

set(SPOTSCORD_ROOT ${CMAKE_CURRENT_SOURCE_DIR})
set(SPOTSCORD_SRC ${SPOTSCORD_ROOT}/src)
set(IMGUI_DIR ${SPOTSCORD_ROOT}/third_party/imgui)

find_package(Threads REQUIRED)

add_library(imgui STATIC
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp)

target_include_directories(imgui PUBLIC ${IMGUI_DIR} ${IMGUI_DIR}/backends)

# Everything above the platform layer: UI, engine, Spotify, Discord, lyrics.
set(SPOTSCORD_CORE
    ${SPOTSCORD_SRC}/ui.cpp
    ${SPOTSCORD_SRC}/engine.cpp
    ${SPOTSCORD_SRC}/config.cpp
    ${SPOTSCORD_SRC}/spotify.cpp
    ${SPOTSCORD_SRC}/discord.cpp
    ${SPOTSCORD_SRC}/lyrics.cpp
    ${SPOTSCORD_SRC}/login.cpp
    ${SPOTSCORD_SRC}/presence.cpp)

if(WIN32)
    enable_language(RC)

    add_executable(spotcord
        ${SPOTSCORD_CORE}
        ${SPOTSCORD_SRC}/main.cpp
        ${SPOTSCORD_SRC}/net.cpp
        ${SPOTSCORD_SRC}/browsertoken.cpp
        ${SPOTSCORD_SRC}/spotcord.rc)

    target_sources(imgui PRIVATE
        ${IMGUI_DIR}/backends/imgui_impl_win32.cpp
        ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp)

    # wWinMain, not main: the same subsystem and definitions build.bat uses
    set_target_properties(spotcord PROPERTIES WIN32_EXECUTABLE TRUE)
    target_compile_definitions(spotcord PRIVATE UNICODE _UNICODE)
    target_include_directories(spotcord PRIVATE ${SPOTSCORD_SRC} ${SPOTSCORD_ROOT}/third_party)
    target_link_libraries(spotcord PRIVATE imgui
        d3d11 dxgi d3dcompiler dwmapi winhttp windowscodecs
        ole32 oleaut32 user32 gdi32 shell32 advapi32 bcrypt crypt32 ws2_32)

    if(MSVC)
        # Release tuning: whole-program optimisation and fold identical strings
        # and functions, which takes a good slice off the binary with no change
        # in behaviour.
        target_compile_options(spotcord PRIVATE /utf-8 /W3 /EHsc /O2 /Gy /Gw /GL)
        target_link_options(spotcord PRIVATE /LTCG /OPT:REF /OPT:ICF)
    endif()
else()
    find_package(OpenGL REQUIRED)
    find_package(CURL REQUIRED)

    # the Discord gateway runs over a WebSocket, which needs libcurl >= 7.86
    include(CheckSymbolExists)
    set(CMAKE_REQUIRED_LIBRARIES CURL::libcurl)
    check_symbol_exists(curl_ws_recv "curl/curl.h" SPOTSCORD_HAVE_CURL_WS)
    unset(CMAKE_REQUIRED_LIBRARIES)
    if(NOT SPOTSCORD_HAVE_CURL_WS)
        message(FATAL_ERROR
            "libcurl was found but has no WebSocket support (needs >= 7.86).\n"
            "Debian/Ubuntu: install libcurl4-openssl-dev 8.x, or use a newer release than 22.04.\n"
            "macOS: brew install curl")
    endif()

    find_package(glfw3 3.3 QUIET)
    if(NOT glfw3_FOUND)
        include(FetchContent)
        message(STATUS "glfw3 not found, fetching GLFW 3.4")
        FetchContent_Declare(glfw
            GIT_REPOSITORY https://github.com/glfw/glfw.git
            GIT_TAG 3.4)
        FetchContent_MakeAvailable(glfw)
    endif()

    add_executable(spotcord
        ${SPOTSCORD_CORE}
        ${SPOTSCORD_SRC}/main_posix.cpp
        ${SPOTSCORD_SRC}/net_posix.cpp
        ${SPOTSCORD_SRC}/browsertoken_posix.cpp)

    target_sources(imgui PRIVATE
        ${IMGUI_DIR}/backends/imgui_impl_glfw.cpp
        ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp)

    target_include_directories(spotcord PRIVATE ${SPOTSCORD_SRC} ${SPOTSCORD_ROOT}/third_party)
    target_link_libraries(spotcord PRIVATE imgui glfw OpenGL::GL CURL::libcurl Threads::Threads)

    if(APPLE)
        target_link_libraries(spotcord PRIVATE "-framework Cocoa" "-framework IOKit" "-framework CoreVideo")
    endif()
endif()

# fonts and the icon live beside the executable, exactly as the Windows build
# has always copied them
add_custom_command(TARGET spotcord POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${SPOTSCORD_ROOT}/assets
        $<TARGET_FILE_DIR:spotcord>/assets)
