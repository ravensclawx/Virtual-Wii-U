cmake_minimum_required(VERSION 3.20)
set(CMAKE_OSX_DEPLOYMENT_TARGET "27.0" CACHE STRING "Minimum macOS version")
project(Virtual-Wii-U VERSION 1.0.1 LANGUAGES C CXX OBJCXX)

if(NOT APPLE)
    message(FATAL_ERROR "Virtual-Wii-U is a macOS-only project.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_STANDARD 20)
set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(OpenSSL REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED sdl2)

add_library(virtual_wii_u_core STATIC
    src/cpu/arm926/arm926.cpp
    src/cpu/arm926/arm926_thumb.cpp
    src/cpu/arm926/arm926_cp15.cpp
    src/console/latte/starbuck.cpp
    src/cpu/arm926/jit.cpp
    src/cpu/dsp/dsp.cpp
    src/cpu/dsp/jit.cpp
    src/console/latte/ehci.cpp
    src/console/latte/ohci.cpp
    src/console/bluetooth.cpp
    src/remote/wii_remote.cpp
    src/remote/speaker.cpp
    src/cpu/powerpc/cpu.cpp
    src/cpu/powerpc/mmu.cpp
    src/cpu/powerpc/interp.cpp
    src/cpu/powerpc/interp_float.cpp
    src/cpu/powerpc/jit/helpers.cpp
    src/cpu/powerpc/jit/compiler_integer.cpp
    src/cpu/powerpc/jit/compiler_branch.cpp
    src/cpu/powerpc/jit/compiler_float.cpp
    src/cpu/powerpc/jit/cache.cpp
    src/cpu/powerpc/jit/translator.cpp
    src/cpu/powerpc/jit/run.cpp
    src/console/memory.cpp
    src/console/latte/latte.cpp
    src/console/latte/aes.cpp
    src/console/latte/sha.cpp
    src/console/latte/otp.cpp
    src/console/latte/gpio.cpp
    src/console/latte/exi.cpp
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
    src/host/storage/image_file.cpp
    src/console/latte/sdhci.cpp
    src/host/storage/sector_overlay.cpp
    src/console/wifi.cpp
    src/host/network/network.cpp
    src/host/network/services.cpp
    src/host/network/nat.cpp
    src/console/latte/gpu/gpu.cpp
    src/console/latte/gpu/uvd.cpp
    src/host/video/h264_decoder.mm
    src/host/video/h264_encoder.cpp
    src/soc/interrupt_controller.cpp
    src/soc/timer.cpp
    src/soc/dma.cpp
    src/soc/spi.cpp
    src/chips/serial_flash.cpp
    src/debug/debug.cpp
    src/soc/sd_host.cpp
    src/soc/sound_in.cpp
    src/host/metal/shader.cpp
    src/host/metal/renderer.mm
    src/host/metal/render_targets.mm
    src/host/metal/textures.mm
    src/host/metal/pipelines.mm
    src/host/metal/draw.mm
    src/host/metal/debug_dump.mm
    src/host/metal/tiling.cpp
    src/host/metal/block_formats.cpp
    src/air/air.cpp
    src/air/world_clock.cpp
    src/host/radio/usb_transport.mm
    src/host/radio/radio_device.cpp
    src/host/radio/rtw8822b_tables.cpp
    src/host/radio/rtw8822bu.cpp
    src/host/radio/softap.cpp
    src/host/radio/usb_air_bridge.cpp
)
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
target_compile_options(virtual_wii_u_drh PRIVATE -O3 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
target_sources(virtual_wii_u_core PRIVATE $<TARGET_OBJECTS:virtual_wii_u_drh>)

# The GamePad (src/gamepad): its chips, running the GamePad's own boot ROM and flash.
add_library(virtual_wii_u_gamepad OBJECT
    src/gamepad/flash.cpp src/gamepad/gamepad.cpp src/gamepad/i2c.cpp src/gamepad/lcd.cpp src/gamepad/nfc.cpp
    src/gamepad/soc.cpp src/gamepad/sound.cpp src/gamepad/station.cpp src/gamepad/uart.cpp src/gamepad/uic.cpp
    src/gamepad/video_decoder.cpp src/gamepad/wifi.cpp)
target_include_directories(virtual_wii_u_gamepad PRIVATE src)
target_compile_options(virtual_wii_u_gamepad PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
target_sources(virtual_wii_u_core PRIVATE $<TARGET_OBJECTS:virtual_wii_u_gamepad>)

target_include_directories(virtual_wii_u_core PUBLIC src ${SDL2_INCLUDE_DIRS})
target_link_directories(virtual_wii_u_core PUBLIC ${SDL2_LIBRARY_DIRS})
target_link_libraries(virtual_wii_u_core PUBLIC OpenSSL::Crypto ${SDL2_LIBRARIES}
    "-framework Metal" "-framework QuartzCore" "-framework Foundation" "-framework CoreGraphics"
    "-framework VideoToolbox" "-framework CoreMedia" "-framework CoreVideo" "-framework CoreFoundation"
    "-framework IOKit")
set_source_files_properties(src/host/metal/renderer.mm src/host/metal/render_targets.mm src/host/metal/textures.mm src/host/metal/pipelines.mm
    src/host/metal/draw.mm src/host/metal/debug_dump.mm src/host/video/h264_decoder.mm
    src/app/window.mm src/app/input.mm src/app/settings.mm src/app/png.mm src/app/camera.mm
    src/app/gui/design.mm
    src/app/gui/menu.mm src/app/gui/settings_window.mm src/app/gui/input_window.mm src/app/gui/downloader_window.mm
    src/app/gui/gamepad_access.mm
    src/app/gui/real_gamepad.mm
    src/provision/nus.mm
    PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
target_compile_options(virtual_wii_u_core PRIVATE -O3 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Wno-invalid-offsetof)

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
    src/provision/nus.mm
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
target_link_libraries(virtual_wii_u_provision PRIVATE virtual_wii_u_wfs PUBLIC OpenSSL::Crypto "-framework Foundation")
target_compile_options(virtual_wii_u_provision PRIVATE -O3 -Wall -Wextra -Wno-unused-parameter)

# The application: build/Virtual Wii U.app. The machine's thread, the window, the menu bar and the settings.
set_source_files_properties(resources/AppIcon.icns PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
set_source_files_properties(resources/firmware/rtw8822b_fw.bin PROPERTIES MACOSX_PACKAGE_LOCATION Resources/firmware)
add_executable(Virtual-Wii-U MACOSX_BUNDLE
    resources/AppIcon.icns
    resources/firmware/rtw8822b_fw.bin
    src/app/main.cpp
    src/app/machine.cpp
    src/app/control.cpp
    src/app/screens.cpp
    src/app/status.cpp
    src/app/png.mm
    src/console/console.cpp
    src/console/scheduler.cpp
    src/console/idle.cpp
    src/console/guest_trace.cpp
    src/console/boot.cpp
    src/host/profiler.cpp
    src/host/statedump.cpp
    src/app/audio.cpp
    src/app/window.mm
    src/app/input.mm
    src/app/settings.mm
    src/app/gui/design.mm
    src/app/gui/menu.mm
    src/app/gui/settings_window.mm
    src/app/gui/input_window.mm
    src/app/gui/downloader_window.mm
    src/app/gui/gamepad_access.mm
    src/app/gui/real_gamepad.mm
    src/app/camera.mm
)
set_target_properties(Virtual-Wii-U PROPERTIES
    OUTPUT_NAME "Virtual Wii U"
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_SOURCE_DIR}/resources/Info.plist.in")
target_link_libraries(Virtual-Wii-U PRIVATE virtual_wii_u_core virtual_wii_u_provision "-framework Cocoa" "-framework ImageIO" "-framework UniformTypeIdentifiers" "-framework AVFoundation" "-framework CoreAudio")
target_compile_options(Virtual-Wii-U PRIVATE -O3 -Wall -Wextra -Wno-unused-parameter)
