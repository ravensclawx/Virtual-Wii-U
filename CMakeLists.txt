cmake_minimum_required(VERSION 3.20)
# Virtual Wii U for Linux and Windows (x86-64) and macOS (Apple silicon, MoltenVK).
#   Linux:   clang + the system's libstdc++ (Ubuntu's Qt is built with it)
#   Windows: MSYS2 CLANG64 (clang + libc++ + UCRT)
project(Virtual-Wii-U VERSION 2.2.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(OpenSSL REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(CURL REQUIRED)
find_package(PNG REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(SDL3 REQUIRED IMPORTED_TARGET sdl3)
# The window and its menus, dialogs and settings (Linux: Ubuntu's qt6-base-dev; Windows: MSYS2's qt6-base).
find_package(Qt6 REQUIRED COMPONENTS Widgets)
find_package(Vulkan REQUIRED)
pkg_check_modules(SHADERC REQUIRED IMPORTED_TARGET shaderc)
# The Vulkan Memory Allocator (header only): Linux libvulkan-memory-allocator-dev, MSYS2 mingw-w64-clang-x86_64-vulkan-memory-allocator.
find_path(VMA_INCLUDE_DIR vk_mem_alloc.h PATH_SUFFIXES vma REQUIRED)
# Xbyak (header only), the x86-64 code emitter of the Espresso translator: the system's (Linux libxbyak-dev),
# else the copy of release 7.24.2 in third_party/xbyak (MSYS2 has no package).
find_path(XBYAK_INCLUDE_DIR xbyak/xbyak.h)
if(NOT XBYAK_INCLUDE_DIR)
    set(XBYAK_INCLUDE_DIR ${CMAKE_SOURCE_DIR}/third_party/xbyak)
endif()
pkg_check_modules(AVCODEC REQUIRED IMPORTED_TARGET libavcodec libavutil)
pkg_check_modules(LIBUSB REQUIRED IMPORTED_TARGET libusb-1.0)

# x86-64-v2 (SSE4.2, CPUs from 2009 on): the CRC-32C instruction the renderer's content hashes use.
if(NOT APPLE)
    add_compile_options(-march=x86-64-v2)
endif()
set(VWU_WARNINGS -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Wno-invalid-offsetof)
if(WIN32)
    # Windows 10 and later; no min/max macros; UTF-8 everywhere.
    # 64-bit off_t (files over 2 GiB: the 32 GiB MLC image).
    add_compile_definitions(_WIN32_WINNT=0x0A00 WINVER=0x0A00 NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE _FILE_OFFSET_BITS=64)
endif()

add_library(virtual_wii_u_core STATIC
    src/cpu/arm926/arm926.cpp
    src/cpu/arm926/arm926_thumb.cpp
    src/cpu/arm926/arm926_cp15.cpp
    src/console/latte/starbuck.cpp
    src/cpu/dsp/dsp.cpp
    src/console/latte/ehci.cpp
    src/console/latte/ohci.cpp
    src/console/bluetooth.cpp
    src/console/bluetooth_passthrough.cpp
    src/remote/wii_remote.cpp
    src/remote/speaker.cpp
    src/cpu/powerpc/cpu.cpp
    src/cpu/powerpc/mmu.cpp
    src/cpu/powerpc/interp.cpp
    src/cpu/powerpc/interp_float.cpp
    src/console/memory.cpp
    src/console/idle.cpp
    src/console/latte/latte.cpp
    src/console/latte/aes.cpp
    src/console/latte/sha.cpp
    src/console/latte/otp.cpp
    src/console/latte/gpio.cpp
    src/console/latte/exi.cpp
    src/console/latte/wii_gx.cpp
    src/console/latte/i2c.cpp
    src/console/latte/ipc.cpp
    src/console/latte/ipc_trace.cpp
    src/console/latte/ahci.cpp
    src/console/latte/dsp_interface.cpp
    src/console/seeprom.cpp
    src/console/rtc.cpp
    src/console/smc.cpp
    src/console/disc_drive.cpp
    src/console/latte/nand.cpp
    src/console/nand_flash.cpp
    src/console/emmc.cpp
    src/console/sd_card.cpp
    src/console/usb_drive.cpp
    src/console/usb_keyboard.cpp
    src/console/media_slots.cpp
    src/host/storage/disk_image.cpp
    src/host/storage/fat32_folder.cpp
    src/host/storage/image_file.cpp
    src/console/latte/sdhci.cpp
    src/host/storage/sector_overlay.cpp
    src/console/wifi.cpp
    src/host/network/network.cpp
    src/host/network/services.cpp
    src/host/network/nat.cpp
    src/console/latte/gpu/gpu.cpp
    src/console/latte/gpu/uvd.cpp
    src/host/video/h264_encoder.cpp
    src/soc/interrupt_controller.cpp
    src/soc/timer.cpp
    src/soc/dma.cpp
    src/soc/spi.cpp
    src/chips/serial_flash.cpp
    src/debug/switches.cpp
    src/soc/sd_host.cpp
    src/soc/sound_in.cpp
    src/host/gpu/shader.cpp
    src/host/gpu/tiling.cpp
    src/host/gpu/block_formats.cpp
    src/air/air.cpp
    src/air/world_clock.cpp
    src/host/radio/radio_device.cpp
    src/host/radio/rtw8822b_tables.cpp
    src/host/radio/rtw8822bu.cpp
    src/host/radio/softap.cpp
    src/host/radio/usb_air_bridge.cpp
)
if(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64")
    set(A64 src/cpu/aarch64)
    target_sources(virtual_wii_u_core PRIVATE ${A64}/arm926/jit.cpp ${A64}/dsp/jit.cpp
        ${A64}/powerpc/jit/cache.cpp ${A64}/powerpc/jit/compiler_branch.cpp
        ${A64}/powerpc/jit/compiler_float.cpp ${A64}/powerpc/jit/compiler_integer.cpp
        ${A64}/powerpc/jit/helpers.cpp ${A64}/powerpc/jit/run.cpp ${A64}/powerpc/jit/selftest.cpp
        ${A64}/powerpc/jit/translator.cpp src/cpu/powerpc/jit/bench.cpp)
else()
# The Espresso, DSP and ARM926 translators (x86-64).
target_sources(virtual_wii_u_core PRIVATE src/cpu/arm926/jit.cpp src/cpu/dsp/jit.cpp
    src/cpu/powerpc/jit/cache.cpp src/cpu/powerpc/jit/compiler.cpp src/cpu/powerpc/jit/helpers.cpp
    src/cpu/powerpc/jit/run.cpp src/cpu/powerpc/jit/selftest.cpp src/cpu/powerpc/jit/bench.cpp src/cpu/powerpc/jit/translator.cpp)
endif()
# The host's own facilities: Vulkan renderer, H.264 decoding, USB.
target_sources(virtual_wii_u_core PRIVATE
    src/host/gpu/vk_renderer.cpp
    src/host/gpu/vk_targets.cpp
    src/host/gpu/vk_textures.cpp
    src/host/gpu/vk_pipelines.cpp
    src/host/gpu/vk_draw.cpp
    src/host/gpu/vk_debug.cpp
    src/host/gpu/vk_context.cpp
    src/host/video/ffmpeg_h264.cpp
    src/host/video/h264_decoder.cpp
    src/host/radio/usb_transport.cpp)
# POSIX files and sockets on Linux and Windows.
target_sources(virtual_wii_u_core PRIVATE src/host/posix.cpp src/host/net.cpp)

# The GamePad host chip (DRH).
add_library(virtual_wii_u_drh OBJECT
    src/console/drh/soc.cpp
    src/console/drh/flash.cpp
    src/console/drh/wifi.cpp
    src/console/drh/video.cpp
)
# The DRH's video encoder compresses with x264 carrying the GamePad patch (tools/build_x264_drh.sh builds it into
# build/x264-drh), behind src/host/video/h264_encoder.cpp. Without it the chip model still builds; its encoder
# then puts out nothing and says so.
set(VIRTUAL_WII_U_X264_DRH_DIR "${CMAKE_SOURCE_DIR}/build/x264-drh" CACHE PATH "x264 built with third_party/x264-drh-mode.patch")
if(EXISTS "${VIRTUAL_WII_U_X264_DRH_DIR}/libx264.a")
    message(STATUS "DRH video encoder: x264 with the GamePad patch at ${VIRTUAL_WII_U_X264_DRH_DIR}")
    set_source_files_properties(src/host/video/h264_encoder.cpp PROPERTIES
        COMPILE_DEFINITIONS VIRTUAL_WII_U_X264_DRH
        INCLUDE_DIRECTORIES "${VIRTUAL_WII_U_X264_DRH_DIR}")
    target_link_libraries(virtual_wii_u_core PUBLIC "${VIRTUAL_WII_U_X264_DRH_DIR}/libx264.a")
else()
    message(STATUS "DRH video encoder: no patched x264 (tools/build_x264_drh.sh); the encoder block will be silent")
endif()
target_include_directories(virtual_wii_u_drh PRIVATE src)
target_compile_options(virtual_wii_u_drh PRIVATE -O3 ${VWU_WARNINGS})
target_sources(virtual_wii_u_core PRIVATE $<TARGET_OBJECTS:virtual_wii_u_drh>)

# The GamePad (src/gamepad): its chips, running the GamePad's own boot ROM and flash.
add_library(virtual_wii_u_gamepad OBJECT
    src/gamepad/flash.cpp src/gamepad/gamepad.cpp src/gamepad/i2c.cpp src/gamepad/lcd.cpp src/gamepad/nfc.cpp
    src/gamepad/soc.cpp src/gamepad/sound.cpp src/gamepad/station.cpp src/gamepad/uart.cpp src/gamepad/uic.cpp
    src/gamepad/video_decoder.cpp src/gamepad/wifi.cpp)
target_include_directories(virtual_wii_u_gamepad PRIVATE src)
target_compile_options(virtual_wii_u_gamepad PRIVATE -O2 ${VWU_WARNINGS})
target_sources(virtual_wii_u_core PRIVATE $<TARGET_OBJECTS:virtual_wii_u_gamepad>)

target_include_directories(virtual_wii_u_gamepad PRIVATE ${AVCODEC_INCLUDE_DIRS})

target_include_directories(virtual_wii_u_core PUBLIC src)
target_include_directories(virtual_wii_u_core SYSTEM PRIVATE ${VMA_INCLUDE_DIR} ${XBYAK_INCLUDE_DIR})
target_link_libraries(virtual_wii_u_core PUBLIC OpenSSL::Crypto PkgConfig::SDL3 Vulkan::Vulkan PkgConfig::SHADERC PkgConfig::AVCODEC PkgConfig::LIBUSB Threads::Threads)
if(WIN32)
    target_link_libraries(virtual_wii_u_core PUBLIC ws2_32 iphlpapi)
endif()
target_compile_options(virtual_wii_u_core PRIVATE -O3 ${VWU_WARNINGS})

# Vendored MIT-licensed wfslib (adapted to OpenSSL + C++23, zero external deps) for WFS MLC provisioning.
add_library(virtual_wii_u_wfs STATIC
    third_party/wfslib/src/area.cpp
    third_party/wfslib/src/block.cpp
    third_party/wfslib/src/blocks_device.cpp
    third_party/wfslib/src/device_encryption.cpp
    third_party/wfslib/src/directory_entry_cache.cpp
    third_party/wfslib/src/directory_iterator.cpp
    third_party/wfslib/src/directory_leaf_tree.cpp
    third_party/wfslib/src/directory_map_iterator.cpp
    third_party/wfslib/src/directory_map.cpp
    third_party/wfslib/src/directory_parent_tree.cpp
    third_party/wfslib/src/directory.cpp
    third_party/wfslib/src/entry.cpp
    third_party/wfslib/src/eptree_iterator.cpp
    third_party/wfslib/src/eptree.cpp
    third_party/wfslib/src/errors.cpp
    third_party/wfslib/src/file.cpp
    third_party/wfslib/src/file_device.cpp
    third_party/wfslib/src/file_layout.cpp
    third_party/wfslib/src/file_layout_accessor.cpp
    third_party/wfslib/src/file_resizer.cpp
    third_party/wfslib/src/file_resizer_data_units.cpp
    third_party/wfslib/src/file_resizer_transitions.cpp
    third_party/wfslib/src/free_blocks_allocator.cpp
    third_party/wfslib/src/free_blocks_tree_iterator.cpp
    third_party/wfslib/src/free_blocks_tree.cpp
    third_party/wfslib/src/free_blocks_tree_bucket_iterator.cpp
    third_party/wfslib/src/free_blocks_tree_bucket.cpp
    third_party/wfslib/src/ftree.cpp
    third_party/wfslib/src/ftrees_iterator.cpp
    third_party/wfslib/src/ftrees.cpp
    third_party/wfslib/src/key_file.cpp
    third_party/wfslib/src/ptree.cpp
    third_party/wfslib/src/quota_area.cpp
    third_party/wfslib/src/recovery.cpp
    third_party/wfslib/src/rtree.cpp
    third_party/wfslib/src/structs.cpp
    third_party/wfslib/src/sub_block_allocator.cpp
    third_party/wfslib/src/transactions_area.cpp
    third_party/wfslib/src/wfs_device.cpp
)
target_compile_features(virtual_wii_u_wfs PUBLIC cxx_std_23)
target_include_directories(virtual_wii_u_wfs PUBLIC third_party/wfslib/include PRIVATE third_party/wfslib/src third_party/wfslib/include/wfslib)
target_link_libraries(virtual_wii_u_wfs PUBLIC OpenSSL::Crypto)
target_compile_options(virtual_wii_u_wfs PRIVATE -O3 -Wno-sign-compare -Wno-unused-parameter)

# NUS system software downloader & NAND/GamePad provisioner
add_library(virtual_wii_u_provision STATIC
    src/provision/keys.cpp
    src/provision/otp_seeprom.cpp
    src/provision/http.cpp
    src/provision/nus.cpp
    src/provision/isfs_builder.cpp
    src/provision/wfs_builder.cpp
    src/provision/gamepad_builder.cpp
    src/provision/manifests.cpp
    src/provision/provisioner.cpp
)
target_compile_features(virtual_wii_u_provision PRIVATE cxx_std_23)
target_include_directories(virtual_wii_u_provision PUBLIC src)
set_source_files_properties(src/provision/wfs_builder.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/third_party/wfslib/src;${CMAKE_SOURCE_DIR}/third_party/wfslib/include/wfslib")
target_link_libraries(virtual_wii_u_provision PRIVATE virtual_wii_u_wfs CURL::libcurl PUBLIC OpenSSL::Crypto)
target_compile_options(virtual_wii_u_provision PRIVATE -O3 ${VWU_WARNINGS})

# The program: the window (Qt Widgets + Vulkan), or --headless (no Qt window: no display needed).
add_library(virtual_wii_u_frontend OBJECT
    src/app/machine.cpp
    src/app/control.cpp
    src/app/screens.cpp
    src/app/status.cpp
    src/app/settings.cpp
    src/app/input.cpp
    src/app/prefs.cpp
    src/app/png.cpp
    src/app/audio.cpp
    src/app/camera.cpp
    src/app/controls.cpp
    src/app/window.cpp
    src/app/gui/about.cpp
    src/app/gui/design.cpp
    src/app/gui/downloader_window.cpp
    src/app/gui/input_window.cpp
    src/app/gui/keys.cpp
    src/app/gui/main_window.cpp
    src/app/gui/real_gamepad.cpp
    src/app/gui/settings_window.cpp
    src/app/gui/ui_commands.cpp
    src/console/console.cpp
    src/console/scheduler.cpp
    src/console/guest_trace.cpp
    src/console/boot.cpp
    src/host/profiler.cpp
    src/host/statedump.cpp)
target_compile_options(virtual_wii_u_frontend PRIVATE -O3 ${VWU_WARNINGS})
add_executable(Virtual-Wii-U src/app/main.cpp)
target_link_libraries(Virtual-Wii-U PRIVATE virtual_wii_u_frontend)
set_target_properties(Virtual-Wii-U PROPERTIES OUTPUT_NAME "virtual-wii-u")
target_link_libraries(virtual_wii_u_frontend PUBLIC virtual_wii_u_core virtual_wii_u_provision PNG::PNG Qt6::Widgets)
target_compile_options(Virtual-Wii-U PRIVATE -O3 ${VWU_WARNINGS})
target_compile_definitions(virtual_wii_u_frontend PUBLIC VWU_WINDOWED VWU_VERSION="${PROJECT_VERSION}" QT_NO_KEYWORDS)
# The USB Wi-Fi adapter's firmware beside the program, where usb_air_bridge.cpp looks for it.
add_custom_command(TARGET Virtual-Wii-U POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_SOURCE_DIR}/resources/firmware/rtw8822b_fw.bin
            $<TARGET_FILE_DIR:Virtual-Wii-U>/firmware/rtw8822b_fw.bin)

add_executable(drh_boot EXCLUDE_FROM_ALL tests/drh_boot.cpp)
target_link_libraries(drh_boot PRIVATE virtual_wii_u_core)
add_executable(pad_boot EXCLUDE_FROM_ALL tests/pad_boot.cpp)
target_link_libraries(pad_boot PRIVATE virtual_wii_u_core z)
add_executable(drh_video_check EXCLUDE_FROM_ALL tests/drh_video_check.cpp)
target_link_libraries(drh_video_check PRIVATE virtual_wii_u_core)
target_include_directories(drh_video_check PRIVATE src)

enable_testing()
if(WIN32)
    # A separate executable for UAC, linked only to Windows system libraries.
    add_executable(GamePadAdapter src/host/radio/windows_setup.cpp)
    target_link_options(GamePadAdapter PRIVATE -municode -mwindows -nostdlib++ -Wl,--dependent-load-flag=0x800)
    target_sources(virtual_wii_u_frontend PRIVATE src/app/gui/windows_gamepad.cpp)
    target_link_libraries(GamePadAdapter PRIVATE setupapi newdev iphlpapi ole32 uuid)
    add_dependencies(Virtual-Wii-U GamePadAdapter)
    target_link_libraries(virtual_wii_u_frontend PUBLIC setupapi shell32 dwmapi)
    add_executable(windows_adapter_check tests/windows_adapter_check.cpp)
    target_link_libraries(windows_adapter_check PRIVATE virtual_wii_u_core setupapi)
    set(platform_checks windows_adapter_check windows_setup_ui_check)
    add_test(NAME windows_adapter_check COMMAND windows_adapter_check)
    add_executable(windows_setup_ui_check tests/windows_setup_ui_check.cpp)
    target_link_libraries(windows_setup_ui_check PRIVATE virtual_wii_u_frontend)
    add_dependencies(windows_setup_ui_check GamePadAdapter)
endif()
add_executable(ui_layout_check EXCLUDE_FROM_ALL tests/ui_layout_check.cpp)
target_link_libraries(ui_layout_check PRIVATE virtual_wii_u_frontend)
add_test(NAME ui_layout_check COMMAND ui_layout_check)
add_test(NAME ui_scaled_check COMMAND ui_layout_check)
set_tests_properties(ui_scaled_check PROPERTIES ENVIRONMENT "QT_SCALE_FACTOR=1.25")
set_tests_properties(ui_layout_check ui_scaled_check PROPERTIES TIMEOUT 45)
add_executable(setup_check EXCLUDE_FROM_ALL tests/setup_check.cpp)
target_link_libraries(setup_check PRIVATE virtual_wii_u_provision virtual_wii_u_core)
add_test(NAME setup_check COMMAND setup_check)
# controller_check (AppKit) was macOS-only; host controllers are checked by host_pad_check.
set(virtual_wii_u_checks nfc_check install_check bt_module_check gpu_readback_check display_overlay_check remote_speaker_check wii_remote_check texture_format_check hdmi_check restart_check vwii_check sector_overlay_check removable_media_check usb_keyboard_check shader_binding_check dsp_mail_check softap_check geometry_check shader_run_check host_pad_check)
add_executable(rtw8822bu_check EXCLUDE_FROM_ALL tests/rtw8822bu_check.cpp)
target_link_libraries(rtw8822bu_check PRIVATE virtual_wii_u_core)
foreach(check IN LISTS virtual_wii_u_checks)
    add_executable(${check} EXCLUDE_FROM_ALL tests/${check}.cpp)
    target_link_libraries(${check} PRIVATE virtual_wii_u_core)
    add_test(NAME ${check} COMMAND ${check})
endforeach()
# The renderer's checks skip themselves (77) where there is no Vulkan 1.3 device.
set_tests_properties(geometry_check shader_run_check PROPERTIES SKIP_RETURN_CODE 77)
set_tests_properties(dsp_mail_check PROPERTIES TIMEOUT 30)
# The host game controllers: the program's own input code, run against SDL3's virtual gamepads.
target_sources(host_pad_check PRIVATE src/app/controls.cpp src/app/input.cpp src/app/prefs.cpp)
# The host's camera: skipped (77) on a computer without one.
add_executable(host_camera_check EXCLUDE_FROM_ALL tests/host_camera_check.cpp src/app/camera.cpp src/app/png.cpp)
target_link_libraries(host_camera_check PRIVATE virtual_wii_u_core PNG::PNG)
add_test(NAME host_camera_check COMMAND host_camera_check)
set_tests_properties(host_camera_check PROPERTIES SKIP_RETURN_CODE 77)
# Includes linked, cross-core and aliased instruction invalidation tests.
# Every debug switch the code asks for is in the table (a name that is not would stop the program where it is asked).
# The Espresso translator against the interpreter: random programs must leave the same state (and the
# invalidation cases). 200000 programs take about a second.
add_test(NAME espresso_jit_check COMMAND Virtual-Wii-U --test-jit 200000)
# The ARM926 translator against the interpreter: random ARM and Thumb programs, big- and little-endian.
add_test(NAME starbuck_jit_check COMMAND Virtual-Wii-U --test-arm-jit 200000)
add_test(NAME debug_switches_check COMMAND sh ${CMAKE_SOURCE_DIR}/tests/debug_switches_check.sh $<TARGET_FILE:Virtual-Wii-U> ${CMAKE_SOURCE_DIR})
add_custom_target(check
    COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure
    DEPENDS Virtual-Wii-U ${platform_checks} ui_layout_check setup_check ${virtual_wii_u_checks} host_camera_check
    USES_TERMINAL)
