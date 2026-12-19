cmake_minimum_required(VERSION 3.22.1)
project(vcrexx_mediaserver C CXX ASM)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

add_compile_options(-ffunction-sections -fdata-sections)
add_link_options(-Wl,--gc-sections -Wl,-z,max-page-size=16384)

set(THIRD "${CMAKE_CURRENT_SOURCE_DIR}/third_party")
set(SH "${THIRD}/shadowhook-v2.0.1/shadowhook/src/main/cpp")
if(NOT EXISTS "${SH}/shadowhook.c")
    message(FATAL_ERROR "Missing shadowhook-v2.0.1 in third_party/")
endif()

if(ANDROID_ABI STREQUAL "arm64-v8a")
    set(SH_ARCH "arm64")
else()
    set(SH_ARCH "arm")
endif()

file(GLOB SH_SOURCES
    "${SH}/*.c"
    "${SH}/arch/${SH_ARCH}/*.c"
    "${SH}/arch/${SH_ARCH}/*.S"
    "${SH}/common/*.c"
    "${SH}/third_party/*/*.c"
)
list(FILTER SH_SOURCES EXCLUDE REGEX "sh_jni.c$")

add_library(shadowhook_embedded STATIC ${SH_SOURCES})
target_include_directories(shadowhook_embedded
    PUBLIC "${SH}/include"
    PRIVATE "${SH}" "${SH}/arch/${SH_ARCH}" "${SH}/common"
            "${SH}/third_party/xdl" "${SH}/third_party/bsd" "${SH}/third_party/lss"
)
target_compile_options(shadowhook_embedded PRIVATE -O2 -fvisibility=hidden -w)
target_link_libraries(shadowhook_embedded PUBLIC log dl)

# Reuse exact VCRexx DSP headers from app/src/main/cpp
set(VCX_CPP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../app/src/main/cpp")

add_library(vcrexx_media SHARED vcrexx_media.cpp)
target_include_directories(vcrexx_media PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${VCX_CPP_DIR}"
)
target_compile_options(vcrexx_media PRIVATE -O2 -ffast-math -fvisibility=hidden -fvisibility-inlines-hidden)
if(ANDROID_ABI STREQUAL "armeabi-v7a")
    target_compile_options(vcrexx_media PRIVATE -mfpu=neon)
endif()
target_link_options(vcrexx_media PRIVATE -Wl,--exclude-libs,ALL)
target_link_libraries(vcrexx_media PRIVATE shadowhook_embedded log dl)

# Root injector + /proc/<pid>/mem live config sync daemon
add_executable(vcrexx-inject vcrexx_inject.cpp)
target_compile_options(vcrexx-inject PRIVATE -O2 -Wall -Wextra)
target_link_libraries(vcrexx-inject PRIVATE dl)
