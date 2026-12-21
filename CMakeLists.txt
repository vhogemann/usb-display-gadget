cmake_minimum_required(VERSION 3.16)
project(firehd10_dl165 C)

# Use plain, portable C11 with strict warnings so subtle bugs are caught early.
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

add_compile_options(-Wall -Wextra -Wpedantic)

# ---------------------------------------------------------------------------
# 1. Core library (portable across Linux x86_64 and Android ARM64)
# ---------------------------------------------------------------------------
add_library(dl165_core STATIC
    core/edid.c
    core/framebuffer.c
    core/dl165_vram.c
    core/dl165_ep0.c
    core/dl165_huffman.c
    core/dl165_proto.c
    core/lz4_block.c
    core/gud_proto.c
)
target_include_directories(dl165_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/core)

# ---------------------------------------------------------------------------
# 2. Unit tests for the EDID generator and DL-165 protocol decoder
# ---------------------------------------------------------------------------
enable_testing()
add_executable(test_dl165_proto tests/test_dl165_proto.c)
target_link_libraries(test_dl165_proto PRIVATE dl165_core)
add_test(NAME dl165_proto_tests COMMAND test_dl165_proto)

add_executable(test_gud_proto tests/test_gud_proto.c)
target_link_libraries(test_gud_proto PRIVATE dl165_core)
add_test(NAME gud_proto_tests COMMAND test_gud_proto)

# ---------------------------------------------------------------------------
# 3. FunctionFS USB Gadget Daemon (`dl165d`)
# ---------------------------------------------------------------------------
find_package(Threads REQUIRED)
add_executable(dl165d
    daemon/dl165d.c
    daemon/shm_fb.c
    daemon/tcp_bridge.c
    daemon/ffs_usb.c
    daemon/backend_dl165.c
    daemon/backend_gud.c
)
target_include_directories(dl165d PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/daemon)
target_link_libraries(dl165d PRIVATE dl165_core Threads::Threads rt)

# ---------------------------------------------------------------------------
# 4. Host SDL2 Preview Viewer (optional — built when SDL2 is available)
# ---------------------------------------------------------------------------
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(SDL2 QUIET sdl2)
endif()

if(SDL2_FOUND)
    add_executable(dl165-preview host-preview/main.c)
    target_include_directories(dl165-preview PRIVATE ${SDL2_INCLUDE_DIRS})
    target_link_libraries(dl165-preview PRIVATE dl165_core ${SDL2_LIBRARIES} rt)
else()
    message(STATUS "SDL2 not found; skipping host dl165-preview viewer.")
endif()

# ---------------------------------------------------------------------------
# 5. Host-side DisplayLink USB Simulator (`dl165-host-sim`, Option 1A)
#    Speaks the exact same USB protocol as Linux `udl.ko`, but auto-detects
#    the Bulk OUT endpoint so it works cleanly over `dummy_hcd` (EP 2 OUT)
#    without triggering GNOME/Mutter multi-GPU hotplug bugs.
# ---------------------------------------------------------------------------
if(PkgConfig_FOUND)
    pkg_check_modules(LIBUSB QUIET libusb-1.0)
endif()

if(LIBUSB_FOUND)
    add_executable(dl165-host-sim tools/dl165_host_sim.c)
    target_include_directories(dl165-host-sim PRIVATE ${LIBUSB_INCLUDE_DIRS})
    target_link_libraries(dl165-host-sim PRIVATE dl165_core ${LIBUSB_LIBRARIES})

    add_executable(gud-host-sim tools/gud_host_sim.c)
    target_include_directories(gud-host-sim PRIVATE ${LIBUSB_INCLUDE_DIRS})
    target_link_libraries(gud-host-sim PRIVATE dl165_core ${LIBUSB_LIBRARIES})
else()
    message(STATUS "libusb-1.0 not found; skipping dl165-host-sim and gud-host-sim.")
endif()
