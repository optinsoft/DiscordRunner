cmake_minimum_required(VERSION 3.15)
project(DiscordRunner C CXX)

if(NOT WIN32)
    message(FATAL_ERROR "DiscordRunner builds on Windows only")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# -DWINTUN_DIR=C:/Projects/wintun  (extracted wintun-0.14.1.zip from https://www.wintun.net)
set(WINTUN_DIR "" CACHE PATH "Folder with the extracted wintun (bin/<arch>/wintun.dll)")

# The Wintun redirector (redirector_wintun.c + redirector.h) lives in src/ - the project
# is self-contained. redirector_wintun.c is compiled directly into the exe: it needs
# redirector.h and wintun.dll next to the resulting binary (the DLL is loaded dynamically).
add_executable(DiscordRunner
    src/main.cpp
    src/proxy.cpp
    src/i18n.cpp
    src/redirector_wintun.c
    src/app.manifest
    src/app.rc
)
target_include_directories(DiscordRunner PRIVATE src)
target_link_libraries(DiscordRunner PRIVATE iphlpapi ws2_32 shell32 dbghelp version comctl32 taskschd ole32 oleaut32)
target_compile_definitions(DiscordRunner PRIVATE _WIN32_WINNT=0x0601 NOMINMAX)

if(MSVC)
    target_compile_options(DiscordRunner PRIVATE /W3 /utf-8 /Zi)
    # src/app.manifest (asInvoker) replaces the linker-generated UAC block; without
    # /MANIFESTUAC:NO mt.exe fails when merging manifests (error c1010001).
    target_link_options(DiscordRunner PRIVATE /MANIFESTUAC:NO /DEBUG)
else()
    target_compile_options(DiscordRunner PRIVATE -Wall -Wextra -O2)
endif()

# wintun.dll next to the exe
if(WINTUN_DIR)
    file(GLOB_RECURSE _wt_dlls "${WINTUN_DIR}/wintun.dll")
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        list(FILTER _wt_dlls INCLUDE REGEX "/amd64/")
    else()
        list(FILTER _wt_dlls INCLUDE REGEX "/x86/")
    endif()
    if(_wt_dlls)
        list(GET _wt_dlls 0 WINTUN_DLL)
        message(STATUS "Wintun: ${WINTUN_DLL}")
        add_custom_command(TARGET DiscordRunner POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${WINTUN_DLL}" "$<TARGET_FILE_DIR:DiscordRunner>"
            COMMENT "Copying wintun.dll next to DiscordRunner.exe")
    else()
        message(WARNING "wintun.dll not found in ${WINTUN_DIR}")
    endif()
else()
    message(WARNING "WINTUN_DIR is not set: put wintun.dll next to DiscordRunner.exe manually")
endif()
