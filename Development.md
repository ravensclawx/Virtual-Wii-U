# Build Virtual Wii U

Releases target **Windows 10 / 11 (x86-64-v2)** built with MSYS2 CLANG64 (Clang + libc++).

Linux and macOS build support remains in-tree for reference, though releases are Windows-only. The last full cross-platform snapshot (including macOS and Linux packaging) is tagged `cross-platform-final`.

## Windows (MSYS2 CLANG64 — primary target)

Install [MSYS2](https://www.msys2.org), open the **CLANG64** shell, then:

```sh
pacman -Syu
pacman -S --needed git make zip unzip mingw-w64-clang-x86_64-{toolchain,cmake,ninja,pkgconf,nasm,openssl,qt6-base,qt6-tools,sdl3,vulkan-devel,vulkan-memory-allocator,shaderc,ffmpeg,libusb,curl,libpng,zlib}
CC=clang tools/build_x264_drh.sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
cmake --build build --target check
```

The program is `build/virtual-wii-u.exe`. It needs the CLANG64 libraries beside it or on `PATH` (`/clang64/bin`), and Qt's platform plugin: run it from the CLANG64 shell, or put the Qt libraries and plugins beside it with `windeployqt6` (`mingw-w64-clang-x86_64-qt6-tools`; `tools/package.sh` does).

The Windows build also produces `GamePadAdapter.exe`. Keep it beside the application. Only this helper requests elevation, and only after confirmation. It uses the inbox WinUSB INF. Sign both executables before distribution. The default checks never change a driver. On a dedicated test machine with one supported adapter, `windows_adapter_check.exe --hardware` checks bulk endpoints. The opt-in `windows_setup_ui_check.exe` accepts `--cancel` before setup, `--setup` (actually changes the dedicated adapter to WinUSB), then `--ready` and `--cancel-restore`. Run `rtw8822bu_check.exe` separately to check firmware, radio clock and beacon transmission.

The window is Qt 6 Widgets (menus, toolbar, settings windows, the installer); its picture is drawn with Vulkan into a Qt window. `--headless` uses no Qt and needs no display.

The window needs a Vulkan 1.3 driver. Without a GPU (a virtual machine), Mesa's software driver works: `pacman -S mingw-w64-clang-x86_64-mesa`, then register `C:\msys64\clang64\share\vulkan\icd.d\lvp_icd.x86_64.json` under `HKLM\SOFTWARE\Khronos\Vulkan\Drivers` (a DWORD of 0). An elevated program ignores `VK_DRIVER_FILES`.

To make the standalone Windows zip (in `dist/`), run `tools/package.sh` after the build.

The patched x264 encoder carries the console's picture to the GamePad. Build it before configuring CMake. The automated checks run without console files.

## Archived platforms (unmaintained for releases)

### Linux (Ubuntu 26.04)

```sh
sudo apt install git make curl file clang lld cmake ninja-build pkg-config nasm \
  qt6-base-dev qt6-wayland libxcb-cursor0 libssl-dev libsdl3-dev libvulkan-dev libvulkan-memory-allocator-dev libshaderc-dev libxbyak-dev libavcodec-dev libavutil-dev libusb-1.0-0-dev libcurl4-openssl-dev libpng-dev zlib1g-dev
tools/build_x264_drh.sh
CC=clang CXX=clang++ cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --target check
```

### macOS on Apple silicon

Use the native Apple clang toolchain. The CPU translators emit AArch64 instructions. Graphics go
through the same Vulkan renderer as Windows and Linux, with MoltenVK as the driver.

```sh
brew install python cmake ninja pkg-config qtbase openssl@3 sdl3 ffmpeg libusb libpng shaderc vulkan-headers vulkan-loader molten-vk
tools/build_x264_drh.sh
mkdir -p build-mac/vma
curl -fL https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/v3.5.0/include/vk_mem_alloc.h -o build-mac/vma/vk_mem_alloc.h
cmake -S . -B build-mac -G Ninja -DCMAKE_BUILD_TYPE=Release -DVMA_INCLUDE_DIR="$PWD/build-mac/vma" -DCMAKE_PREFIX_PATH="$(brew --prefix qtbase)"
cmake --build build-mac --target check
export VIRTUAL_WII_U_APP="$PWD/build-mac/virtual-wii-u"
```

The default Mac data folder is `~/Library/Application Support/Virtual Wii U`. For tests use a
separate data folder. To package an Apple silicon build, run `bash tools/package.sh`
from the project root after building. The script uses macdeployqt, Python 3.9+,
Apple command line tools and the Homebrew MoltenVK driver. It ad hoc signs the app,
extracts the ZIP and checks the signature and both CPU translators. The minimum macOS
version comes from the executable. For a clean-machine test, use a Mac without Homebrew.
The package prefers its own Vulkan driver unless VK_DRIVER_FILES or VK_ICD_FILENAMES is set.

## System software

The program asks for it at the first start (the Set Up window: region, version, keys, optionally `otp.bin` and `seeprom.bin`), and Settings > Install System Software reinstalls it. Without a window:

```sh
build/virtual-wii-u --provision "$HOME/Virtual Wii U Test" --keys "$HOME/keys.txt" --region usa --version latest
```

Regions are `usa`, `eur` and `jpn`. Optionally pass both `--otp` and `--seeprom` with paths to your console files. A reinstall keeps the previous system in the same data folder. The vWii partition depends on the selected firmware manifest. The vWii common key in a
1024-byte Latte OTP is used for content. Wii mode also needs a vWii Espresso Ancast key.
The installer recognises a `vWii Ancast Key` line in keys.txt or a separate 64-byte retail
Espresso OTP bank under Import keys. For an existing installation the corresponding file is
`system/console/vwii_ancast.key` with 32 hexadecimal digits. Keep all keys outside source control.
Wii mode remains incomplete. Use `--debug vwii.trace` for a bounded trace of its register writes.
The `vwii_check` test exercises the bus and graphics paths without console files. For a live test,
use a separate copy of the data directory. Boot the Wii U Menu, open Wii Menu, and follow the
first-run prompts. Pair a Wii Remote with `remote sync` when the pairing screen appears.
Once paired, send `remote press a 200` to reconnect. At the display picker, try
`remote point 680 475` and `remote press a 200` for TV & GamePad. Send `remote press plus 200`
at the GamePad orientation prompt. After the handoff, capture the TV with `shot` and check for
the Health and Safety screen. A later A press can dismiss it. An unsupported FIFO opcode
stops GX decoding, so check the log before diagnosing a frozen picture as an input problem.

The GX cases in `vwii_check` submit FIFO commands and verify individual pixels
in guest memory. They cover eye-plane clipping, mixed index widths, vertex color
packing, both texture banks, TEV comparison modes, bitwise logic operations and
filtered XFB copies across worker boundaries. The copy test alternates white and
black scanlines, checks both clamped edges and repeats after a clear.
See the [GX copy filter register layout](https://wiibrew.org/wiki/Hardware/GX/Blitting_Processor)
and the [GX_SetCopyFilter coefficient description](https://bot.libretro.com/doxygen/a06635.html).

For Wii U mode, `geometry_check` sends four different masks through
`PA_SC_AA_MASK` at 4× MSAA. The test reads back each resolved pixel of
a 16 × 16 target, including all four positions in each 2 × 2 pixel block.
It checks that a mask change takes effect while reusing the same guest
pixel program. See the [R700 register reference, page 39](https://vgamuseum.info/index.php/news/item/download/1304_1a4a5119564b9b38490fbbce20265f1c#page=39).
The register mask and shader-exported sample masks are separate features.
The latter remain unsupported.

The US vWii image has four launchable system channel titles. Check the Mii
Channel, Wii Shop Channel, Wii Menu Manual and Return to Wii U Menu. EULA
and System Channel are hidden system titles. The Disc Channel is part of
the menu. Without media, select it at `185 180`, verify the insert-disc
prompt and select Wii Menu at `330 850`. Use the index and banner labels
to confirm positions before applying this sequence to another profile.

For comparable performance samples, run one instance at a time and allow
an IOS reload to finish before recording three five-second intervals.
Check the opening banner separately from the running channel. The Mii
welcome dialog makes a repeatable comparison frame with the pointer
parked at `665 850`. The editor animates even with no user input.

For an input check on the US Wii Menu with the default channel order, send
`remote point 374 170`, wait for the Mii Channel label, then send `remote press a 1500`.
Press durations are wall-clock milliseconds. Short pulses can fall between input reports
when the guest is slow. Once the banner opens, send `remote point 665 849`, allow the cursor
to settle, then send `remote press a 650` to select Start. Wait for IOS to reload and
the remote to reconnect. On a fresh US profile, try `remote point 500 975` and
`remote press a 300` to dismiss the welcome screen. Check the highlight with
`shot` before each click. Channels interpret the sensor bar differently, so
the on-screen cursor can differ from the input coordinates.

For a save test in an isolated profile, select Female at `705 540` and dismiss
the tutorial at `500 925`. In the editor try the hair tab at `435 0` and
a style at `555 245`. Click Quit at `230 998` and Save & quit at `500 160`.
On the US keyboard, `291 556` selects the letter a. Enter a test nickname,
select OK at `735 1000` and wait for the confirmation. Dismiss the tutorial
and wait for the plaza. Quit the emulator normally, restart using the same
test directory, and check that the plaza opens with the saved Mii. Point at
the Mii and hold A to check the nickname. To test editing, hold A+B with
`remote press a+b 4000`, move to the edit icon at `212 486` before the hold
expires and wait for the editor. Try Cancel on the quit dialog, then Quit
without saving. Use HOME and Reset to test a channel restart. Verify that
the remote reconnects and that holding A still shows the same nickname.

From the Mii editor, send `remote press home 250` and check for HOME Menu.
Select Wii Menu at `274 482`, then Yes at `354 765`. Allow the guest to
reload. Verify the channel grid returns and the remote still moves.

On the same image the Wii Shop Channel at `595 170` displayed its own
unavailable-service notice. Continue at `500 708` opened the Electronic Manual.
On the first index page, `717 404` opens the Transferring Data article.
Use `remote press plus 250` to return, then `remote press down 750` to reach
the lower index. Select `695 244` to check the Wii Message Board article.
Opening an article only tests manual navigation.

On the US manual, verify the **article title** after clicking. The first
index screen includes the section heading Playing Wii Software, which
does not open a page. From the top, the two columns near x = 265 and
x = 695 give articles 1–2 at y = 404, 3–4 near y = 710, and 5–6 near
y = 841. For article 7, scroll down in two short steps of about 210 ms
each until SD Card Menu is visible. From the bottom, try the same two
columns at y = 244, 451 and 555 for 8–13, then the left column at
y = 760 for Legal Notices. Scroll position and pointer gain affect these
targets. Press Plus to return to the index and 1 to open the language
picker. Check the index and first article in English, French, Spanish and
Portuguese, then restore the original language.

Returning to Wii U rebooted into the Wii U Menu. To check the Electronic
Manual, select the channel at `814 170`, start it, then use `remote point 271 400`
and `remote press a 240` to open About the Wii Menu. Use `remote press down 800`
to scroll and `remote press plus 200` to go back to the index. Confirm that the
remote reconnects without another button press. Disc playback remains unverified. The performance log counts
completed GX copies to external framebuffers in Wii mode. It does not count repeated
scanouts of an unchanged buffer as newly drawn frames.

Older images made by the installer may have root-owned Wii title data directories. In a
`vwii.trace` log, look for an IPC create request for `cdb.vff` returning `ffffff9a`.
The installer now assigns each title its UID and TMD group. Existing images retain their
metadata. Test fresh provisioning in a separate data directory. Keep the original NAND
and its overlay together to preserve saves.

## Scripted sessions (Linux and macOS)

```sh
export VIRTUAL_WII_U_DATA="$HOME/Virtual Wii U Test"
tools/headless.sh start
tools/headless.sh cmd press a 120
tools/headless.sh shot menu
tools/headless.sh stop
```

The default session folder is `build/headless`. Change it with `VIRTUAL_WII_U_RUN`. Each capture includes the TV, GamePad and video sent by the console. The [control pipe](../src/app/control.h) accepts taps in 854 × 480 coordinates, button presses in milliseconds, motion, media, pairing and power commands. On Windows, run the program with `--control <name>` and write the commands to `\\.\pipe\<name>`.

For an amiibo test in System Settings, open amiibo Settings → Register Owner and Nickname,
then run `tools/headless.sh cmd amiibo "$HOME/My tag.bin"`. Use an absolute path visible to
the emulator. Save, wait for confirmation and run `tools/headless.sh cmd amiibo off`.
The tag is updated in a separate `.written` file. The synthetic `amiibo test` command only
exercises the reader.

To attach a Classic Controller to a paired Wii Remote, use `classic in` or `classic pro`.
Commands include `classic press a 150`, `classic stick LX LY RX RY` (−1000 to 1000),
`classic triggers L R` (0 to 1000 on the original model) and `classic out`.
The extension shares the Wii Remote’s Bluetooth link.

The window takes commands of its own on the same pipe (`src/app/gui/ui_commands.cpp`), to see and drive it where no screenshot tool can (GNOME's are closed to programs over ssh): `uishot FILE` writes the main window, with the view's picture read back from Vulkan, and every other open window to PNG files; `uiopen NAME` runs a menu item (`input`, `audio`, `connection`, `install`, `viewTv`...), `uimenu TITLE FILE` draws a menu, `uiclick`, `uiset NAME VALUE`, `uikey NAME [MS]`, `uipress Ctrl+2`, `uimouse X Y`, `uikeys`, `uirestart [install]`, `uiclose`, `uistate`. To run the window over ssh on the desktop's session: `XDG_RUNTIME_DIR=/run/user/$(id -u) WAYLAND_DISPLAY=wayland-0`.

### Controllers, camera and microphone without the hardware (Linux)

`ui_layout_check` opens the Qt dialogs offscreen in a temporary profile, without a console image or a download. It exercises setup validation, controller assignments, accessory conflicts, volume and camera controls at 13 and 20 pixel font sizes. The `ui_scaled_check` test repeats this at 125% display scaling. Set `VWU_UI_SNAPSHOTS` to an existing output directory to capture the test windows as PNGs. These captures use synthetic settings. The Qt offscreen platform plugin must be installed on the test host.

For high-DPI offscreen tests, give Qt a screen large enough for the desktop. On macOS, Linux and Windows (CLANG64 shell), the following ran the same test at 150% and 200% on a 1600 × 1200 virtual display. Run from the build directory. Use a relative path because Qt separates plugin options at colons.

```sh
printf '%s\n' '{"screens":[{"name":"Test","width":1600,"height":1200,"logicalDpi":96}]}' > ui-screen.json
for scale in 1.5 2; do
    QT_SCALE_FACTOR=$scale ./ui_layout_check -platform offscreen:configfile=ui-screen.json || exit 1
done
```

At 200% on Qt's default 800 × 800 virtual display only 400 × 400 logical pixels are available. Forms may need horizontal scrolling at that size. These tests exercise Qt widgets and layout, leaving native desktop compositing, device permissions and physical controllers for on-device testing.

`sector_overlay_check` exercises both sector and NAND persistence. A failed mount of SLC, SLCCMPT or MLC stops boot. If an overlay fails validation, preserve it and the matching base image before investigating or restoring a known good backup.

`host_pad_check` runs the controller code against SDL's virtual gamepads; `host_camera_check` skips itself without a camera. To try the program end to end:

- **A controller:** `tools/uinput_pad.c` makes a uinput device (`/dev/uinput`, for users in the `input` group) with an Xbox 360 pad's identity (USB `045e:028e`), which SDL takes like the real one; it is worked through a FIFO and prints the force feedback (rumble) it is sent.
- **A camera:** `sudo modprobe v4l2loopback video_nr=42 exclusive_caps=1`, feed it with `ffmpeg -re -f lavfi -i testsrc2=s=1280x720:r=30 -vf format=yuyv422 -f v4l2 /dev/video42`, then `sudo udevadm trigger --action=change --sysname-match=video42` (SDL finds cameras by udev's capabilities, recorded before ffmpeg opened the device). `VWU_CAMERA_BARS=1 build/host_camera_check` checks the picture against three bars (`color=red:s=427x720[a];color=lime:s=426x720[b];color=blue:s=427x720[c];[a][b][c]hstack=3`). `VWU_CAMERA=<part of a name>` picks a camera.
- **A microphone:** `SDL_AUDIO_DRIVER=disk SDL_AUDIO_DISK_INPUT_FILE=<raw 48 kHz mono S16 file> SDL_AUDIO_DISK_OUTPUT_FILE=<file>` (System Settings, Wii U GamePad, Microphone Test).

Use `--debug-list` to list diagnostics. Pass `--debug NAME` or set `VIRTUAL_WII_U_DEBUG`. The `hitch` switch reports where execution time goes. Keep state dumps and captures private. On Linux use `perf` to profile; on Windows, ETW or VTune.
