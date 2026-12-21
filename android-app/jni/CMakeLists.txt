cmake_minimum_required(VERSION 3.16)
project(dl165_android C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

add_compile_options(-Wall -Wextra -O2)

# Reuse the exact same portable DisplayLink core from ../../core!
set(CORE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../core")

add_library(dl165_android SHARED
    jni_bridge.c
    surface_renderer.c
    stream_common.c
    stream_gud.c
    stream_dl165.c
    ${CORE_DIR}/edid.c
    ${CORE_DIR}/framebuffer.c
    ${CORE_DIR}/dl165_vram.c
    ${CORE_DIR}/dl165_ep0.c
    ${CORE_DIR}/dl165_huffman.c
    ${CORE_DIR}/dl165_proto.c
    ${CORE_DIR}/lz4_block.c
    ${CORE_DIR}/gud_proto.c
)

target_include_directories(dl165_android PRIVATE ${CORE_DIR})

# Link Android's native Surface/ANativeWindow and logcat libraries.
target_link_libraries(dl165_android PRIVATE android log)
