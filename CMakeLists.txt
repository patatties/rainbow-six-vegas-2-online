cmake_minimum_required(VERSION 3.21)
project(rainbow-six-vegas-2-online CXX C)

file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/VERSION MOD_VERSION LIMIT_COUNT 1)
string(STRIP "${MOD_VERSION}" MOD_VERSION)
set(PROJECT_VERSION_MAJOR 0)
set(PROJECT_VERSION_MINOR 1)
set(PROJECT_VERSION_PATCH 0)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)

# 32-bit build: the game is x86.
if(MSVC)
    add_compile_options(/W3 /MP /utf-8 /EHsc)
    add_compile_definitions(UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS
                            MOD_VERSION="${MOD_VERSION}")
    # static CRT so the packages need no redistributables
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
add_compile_definitions(MOD_VERSION="${MOD_VERSION}")

configure_file(${CMAKE_CURRENT_SOURCE_DIR}/src/version.rc.in ${CMAKE_CURRENT_BINARY_DIR}/version.rc @ONLY)

set(COMMON_SRC src/common/common.cpp)

# The launcher (entry point for TwoFly and the repack).
add_executable(R6V2Launcher
    src/launcher/launcher.cpp
    src/launcher/update.cpp
    ${COMMON_SRC}
    ${CMAKE_CURRENT_BINARY_DIR}/version.rc)
target_include_directories(R6V2Launcher PRIVATE src)
target_link_libraries(R6V2Launcher PRIVATE winhttp shell32 ole32)
target_compile_definitions(R6V2Launcher PRIVATE MOD_FILE_KIND=0)
# console subsystem is not needed; keep stdout when launched from a terminal via AttachConsole? use windows exe
# (Out still appends to logs\launcher.log)

# Injected mod DLL.
add_library(r6v2mod SHARED
    src/proxy/inject.cpp
    src/proxy/core.cpp
    src/proxy/hooks.cpp
    src/proxy/iat.cpp
    src/proxy/d3d.cpp
    src/proxy/fov.cpp
    src/proxy/fovui.cpp
    src/proxy/net.cpp
    src/proxy/netui.cpp
    src/proxy/wndhook.cpp
    src/proxy/registry.cpp
    src/proxy/audio.cpp
    src/proxy/devtools.cpp
    src/proxy/steamnet.cpp
    src/proxy/vfs.cpp
    src/proxy/log.cpp
    ${COMMON_SRC}
    ${CMAKE_CURRENT_BINARY_DIR}/version.rc)
target_include_directories(r6v2mod PRIVATE src)
target_link_libraries(r6v2mod PRIVATE winhttp ws2_32 psapi version iphlpapi)
target_compile_definitions(r6v2mod PRIVATE MOD_FILE_KIND=3)

# dinput8 proxy (optional manual install next to the game exe).
add_library(dinput8 SHARED
    src/proxy/dllmain.cpp
    src/proxy/core.cpp
    src/proxy/hooks.cpp
    src/proxy/iat.cpp
    src/proxy/d3d.cpp
    src/proxy/fov.cpp
    src/proxy/fovui.cpp
    src/proxy/net.cpp
    src/proxy/netui.cpp
    src/proxy/wndhook.cpp
    src/proxy/registry.cpp
    src/proxy/audio.cpp
    src/proxy/devtools.cpp
    src/proxy/steamnet.cpp
    src/proxy/vfs.cpp
    src/proxy/log.cpp
    ${COMMON_SRC}
    ${CMAKE_CURRENT_BINARY_DIR}/version.rc)
target_include_directories(dinput8 PRIVATE src)
target_link_libraries(dinput8 PRIVATE winhttp ws2_32 psapi version iphlpapi)
target_sources(dinput8 PRIVATE src/proxy/dinput8.def)
target_compile_definitions(dinput8 PRIVATE MOD_FILE_KIND=1)
set_target_properties(dinput8 PROPERTIES OUTPUT_NAME "dinput8" PREFIX "" SUFFIX ".dll")

# Steam virtual LAN helper (Spacewar app 480).
add_executable(r6v2net
    src/helper/r6v2net.cpp
    ${COMMON_SRC}
    ${CMAKE_CURRENT_BINARY_DIR}/version.rc)
target_include_directories(r6v2net PRIVATE src)
target_link_libraries(r6v2net PRIVATE ws2_32 winmm)
target_compile_definitions(r6v2net PRIVATE MOD_FILE_KIND=4)

set_target_properties(R6V2Launcher PROPERTIES OUTPUT_NAME "R6V2Launcher" PREFIX "" SUFFIX ".exe" WIN32_EXECUTABLE TRUE)
if(MSVC)
    target_link_options(R6V2Launcher PRIVATE "/ENTRY:wmainCRTStartup")
endif()
set_target_properties(r6v2mod PROPERTIES OUTPUT_NAME "r6v2mod" PREFIX "" SUFFIX ".dll")
set_target_properties(r6v2net PROPERTIES OUTPUT_NAME "r6v2net" PREFIX "" SUFFIX ".exe")
