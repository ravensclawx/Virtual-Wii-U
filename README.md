# Virtual Wii U

**Version 2.2.0** · [Website](https://ravensclawx.github.io/Virtual-Wii-U/) · [Setup](#set-up-your-wii-u) · [Wi-Fi Adapters](docs/ADAPTERS.md) · [Build & Test](Development.md) · [Releases](https://github.com/ravensclawx/Virtual-Wii-U/releases)

Virtual Wii U emulates the Wii U console and GamePad on Windows 10 and 11 (x86-64). The two devices run their own firmware and communicate over an emulated Wi-Fi link. Use both screens together, switch between them, or connect a supported physical GamePad.

Version 2 uses a Qt 6 interface and Vulkan 1.3 renderer. Releases target Windows only; macOS and Linux platform code remains in the repository for reference (the last full cross-platform snapshot is tagged `cross-platform-final`).

<p align="center">
  <img src="docs/media/tv-menu.png" alt="Wii U Menu on the TV screen" width="58%" />
  <img src="docs/media/gamepad-menu.png" alt="Wii U Menu on the GamePad screen" width="39%" />
</p>

## Installation

Check the release notes for the available download. Back up your data folder before trying a new build. For a separate test console, launch the executable with `--data <empty folder>`. Settings may still be shared.

| Platform | Requirements | Installation |
| --- | --- | --- |
| Windows | Windows 10 or 11, x86-64-v2, Vulkan 1.3 | Extract the entire Windows ZIP and open `Virtual Wii U.exe`. The app is unsigned, so Windows may warn the first time. |

Verify your download against its SHA-256 file using `Get-FileHash` in PowerShell.

## What works

- **The window.** Qt 6 and Vulkan with a clean Windows 11 dark interface, menu bar, and unified settings dialogs (**Input**, **Audio**, **Network**, and **Camera & Mic**). Shows TV and GamePad screens together, either one alone, or full screen.
- **The console.** It boots its own software from your Wii U's system files to the Wii U Menu and runs retail disc images (`.wud`, `.wux`). Every processor (the Espresso's three cores, IOSU's ARM, the sound DSP and the GamePad's ARM) is translated to the host CPU’s instruction set. Performance varies by title, CPU, graphics driver and shader cache.
- **Controls.** Keyboard and mouse: the mouse touches the GamePad's screen and points the Wii Remote. Game controllers through SDL3 (Xbox, PlayStation, Switch and others) can drive the GamePad, Pro Controller and Wii Remote, with rumble and motion sensors. Two people can play at once.
- **Classic Controller and Classic Controller Pro.** Under Input → Pro Controller, choose the controller in the right column. Pair the Wii Remote. A Classic controller takes the Nunchuk’s place. MotionPlus is still missing.
- **amiibo.** In System Settings → amiibo Settings, choose Register Owner and Nickname. Use GamePad → Scan amiibo to present your own raw NTAG215 dump. After saving, wait for the on-screen confirmation before choosing Remove amiibo. Changes go into a sibling file ending in `.written`. Keep it with the original.
- **Wii mode is experimental.** The Mac headless build reaches the Wii Menu, edits Miis, opens the Electronic Manual, displays the Wii Shop Channel’s unavailable-service notice and returns to the Wii U Menu. Rendering remains incomplete. The drive takes Wii disc images (`.iso`) and the Wii Menu reads them, but no Wii game has been run yet. Wii mode needs a separate vWii Espresso Ancast key in addition to the vWii common key.
- **Camera and microphone.** The GamePad's camera and microphone use your computer's own.
- **Real GamePad.** A supported 5 GHz USB Wi-Fi adapter (RTL8822BU) can connect a real physical GamePad.
- **Real Wii Remotes & Pro Controllers (USB Bluetooth Passthrough).** Pass a dedicated USB Bluetooth adapter directly to the Wii U in **Settings → Network → Bluetooth**. Real Wii Remotes (including speaker, rumble, Nunchuk, MotionPlus, and persistent pairing) and Wii U Pro Controllers work natively through the console's own untouched Bluetooth stack.

## Not yet tried or not done

- **Games.** Only a handful have been tried. Some will have graphics problems or won't start.
- **First runs.** The first time a game draws something new, the graphics driver compiles a shader, and this can slow a game for a few seconds. Later runs use a cache.
- **Hardware.** A physical GamePad paired on Windows with a NETGEAR A6150 using WinUSB. Audio and video quality are still being tested. Physical controllers, cameras and microphones still need broader testing.

## Set up your Wii U

You need keys from your Wii U. Wii U system software, keys, console identities and games are never included.

At the first start the program asks for them (import `keys.txt`, and optionally `otp.bin` and `seeprom.bin` for your console's identity), downloads the system software, and prepares the console and GamePad. **Settings → Install System Software…** installs another version later. Without a window:

```sh
virtual-wii-u --provision <data folder> --keys keys.txt --region usa --version latest
```

For Wii mode, the installer also needs the vWii common key and vWii Espresso Ancast key. See the [system software guide](Development.md#system-software) for supported imports.

Regions are `usa`, `eur` and `jpn`. To use your console's identity, add `--otp otp.bin --seeprom seeprom.bin`.

## Real GamePad on Windows

Extract the whole ZIP and keep `GamePadAdapter.exe` beside `Virtual Wii U.exe`. Plug in a dedicated supported 5 GHz USB Wi-Fi adapter (such as the verified **NETGEAR A6150**, `0846:9055`) while keeping your internet on your main network adapter.

1. Open **Settings → Network** and select your USB Wi-Fi adapter under **GamePad → Connection**.
2. If prompted, click **Set Up Adapter** and approve the Windows administrator prompt to bind Windows' built-in `WinUSB` driver (no third-party driver download required).
3. Restart the console when prompted, then choose **Console → Press Sync**, press the red SYNC button on your physical GamePad, and enter the four symbols shown on the TV.
4. To restore the adapter's original Windows Wi-Fi driver later, switch back to **Built-in (Emulated)** and click **Restore Driver** in **Settings → Network**.

### Help Expand USB Wi-Fi Adapter Support

Right now, the **NETGEAR A6150 (RTL8822BU)** is verified on Windows 11, and 15 additional RTL8822BU adapter IDs are built in and ready for community testing. Have another 5 GHz USB Wi-Fi adapter? You can help in 60 seconds:

1. Plug in your 5 GHz USB Wi-Fi adapter and run our read-only PowerShell probe (collects only USB `VID:PID`, device name, driver service, INF, and Windows build — no personal info):
   ```powershell
   irm https://raw.githubusercontent.com/ravensclawx/Virtual-Wii-U/main/tools/probe-wifi-adapter.ps1 | iex
   ```
2. Try pairing in **Settings → Network** if your adapter is listed as supported.
3. **[Submit a Wi-Fi Adapter Test Report →](https://github.com/ravensclawx/Virtual-Wii-U/issues/new?template=wifi-adapter-report.yml)**

See the full **[USB Wi-Fi Adapter Compatibility & Testing Guide](docs/ADAPTERS.md)** for the complete list of supported IDs and developer notes on adding new RTL8822BU VID:PIDs or chipset drivers (`host::radio::RadioDevice`).

## Run

```sh
virtual-wii-u                                   # the window
virtual-wii-u --headless --data <data folder> --control <pipe>
```

During first-time pairing, select **Console → Press Sync**, then **GamePad → Press Sync**. Tap the four symbols on the GamePad in the order shown on the TV. To switch to a physical GamePad, save first and pick your USB Wi-Fi adapter in **Settings → Network**. Changing modes restarts the console.

For disc images, keep the corresponding 16-byte key or its 32-digit hexadecimal representation beside the image as `game.key` or with the same base name and a `.key` extension. Use copies of SD and USB images when testing writes.

The console and built-in GamePad auto-boot on launch; press **Ctrl+P** to power off gracefully into standby (or wake back up). Closing the window exits immediately. Every action is in the menus; their shortcuts:

| Keys | |
| --- | --- |
| Ctrl+1, Ctrl+2, Ctrl+3 | both screens, TV only, GamePad only |
| F11, Alt+Enter | full screen (Escape leaves it) |
| Ctrl+P, Ctrl+Y, Ctrl+E | the console's POWER, SYNC and EJECT buttons (F12 is SYNC too) |
| Ctrl+Shift+P, Ctrl+Shift+Y, Ctrl+T | the GamePad's POWER, SYNC and TV buttons |
| Ctrl+O | insert a disc (`.wud`/`.wux`); dropping one on the window works too |
| Ctrl+D, Ctrl+U (with Shift: remove) | SD card image, USB drive image |
| Ctrl+B (with Shift: remove) | scan an amiibo |
| Ctrl+S | screenshot, to Pictures/Virtual Wii U |
| Ctrl+Shift+S | open the screenshots folder |
| Ctrl+I, Ctrl+Shift+A, Ctrl+Shift+N | the Input, Audio and Network windows |
| Alt+F4, Ctrl+Q | exit (the console is turned off first) |

The mouse touches the GamePad's screen. Every control's key, and the game controller button beside it, can be changed in the Input window (**Settings > Input**).

### Game controllers

Plug in a game controller at any time; it drives the emulated controller in use (the GamePad unless chosen otherwise). Buttons go by their place, as on a Nintendo controller, whatever is printed on them:

| Host controller | GamePad and Pro Controller | Wii Remote (held sideways, with a Nunchuk's controls) |
| --- | --- | --- |
| right / bottom / top / left face button | A / B / X / Y | 2 / 1 / A / B |
| D-pad | D-pad | D-pad, turned a quarter (Up is the remote's Right) |
| left / right stick | left / right stick (and clicks) | left stick: Nunchuk stick |
| L / R shoulder | L / R | L: Nunchuk C; R: shake |
| left / right trigger | ZL / ZR | left: Nunchuk Z |
| Start / Back / Guide | + / − / HOME | + / − / HOME |

The sticks are analog. Rumble comes back to the controller, and a controller with motion sensors moves the GamePad and the Wii Remote. Each emulated controller can be given its own host controller (`Input.<controller>.device` in `settings.ini`, the controller's SDL GUID), so two people can play the GamePad and a Pro Controller at once; bindings are `Input.<controller>.pad`.

The control pipe takes the commands in [control.h](src/app/control.h): GamePad touches and buttons, controllers, discs, SD cards, USB drives, power, screenshots and `quit`. On Windows it is the named pipe `\\.\pipe\<name>`.

The default data folder is `%LOCALAPPDATA%\Virtual Wii U`, and settings are stored in `%APPDATA%\Virtual Wii U\settings.ini`.

## Development & Contributing

- [Build & test guide (Windows)](Development.md)
- [USB Wi-Fi adapter compatibility & testing guide](docs/ADAPTERS.md)

Virtual Wii U is licensed under [GPL v3 or later](LICENSE). This independent project is unaffiliated with Nintendo.
