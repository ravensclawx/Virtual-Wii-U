# Virtual Wii U

**Version 2.0.0** · [Setup](#set-up-your-wii-u) · [Build and test](Development.md) · [Published releases](https://github.com/ravensclawx/Virtual-Wii-U/releases)

Virtual Wii U emulates the Wii U console and GamePad on Windows 10 and 11 (x86-64). The two devices run their own firmware and communicate over an emulated Wi-Fi link. Use both screens together, switch between them, or connect a supported physical GamePad.

Version 2 uses a Qt 6 interface and Vulkan 1.3 renderer. Releases target Windows only; macOS and Linux platform code remains in the repository for reference (the last full cross-platform snapshot is tagged `cross-platform-final`).

## Installation

Check the release notes for the available download. Back up your data folder before trying a new build. For a separate test console, launch the executable with `--data <empty folder>`. Settings may still be shared.

| Platform | Requirements | Installation |
| --- | --- | --- |
| Windows | Windows 10 or 11, x86-64-v2, Vulkan 1.3 | Extract the entire Windows ZIP and open `Virtual Wii U.exe`. The app is unsigned, so Windows may warn the first time. |

Verify your download against its SHA-256 file using `Get-FileHash` in PowerShell.

## What works

- **The window.** Qt 6 and Vulkan, with the menus, toolbar and settings windows of the Mac version (Input, Audio, GamePad Connection, Camera & Microphone) and the system software installer. It shows the television and GamePad screens side by side, or either one alone, and goes full screen.
- **The console.** It boots its own software from your Wii U's system files to the Wii U Menu and runs retail disc images (`.wud`, `.wux`). Every processor (the Espresso's three cores, IOSU's ARM, the sound DSP and the GamePad's ARM) is translated to the host CPU’s instruction set. Performance varies by title, CPU, graphics driver and shader cache.
- **Controls.** Keyboard and mouse: the mouse touches the GamePad's screen and points the Wii Remote. Game controllers through SDL3 (Xbox, PlayStation, Switch and others) can drive the GamePad, Pro Controller and Wii Remote, with rumble and motion sensors. Two people can play at once.
- **Classic Controller and Classic Controller Pro.** Under Input → Pro Controller, choose the controller in the right column. Pair the Wii Remote. A Classic controller takes the Nunchuk’s place. MotionPlus is still missing.
- **amiibo.** In System Settings → amiibo Settings, choose Register Owner and Nickname. Use GamePad → Scan amiibo to present your own raw NTAG215 dump. After saving, wait for the on-screen confirmation before choosing Remove amiibo. Changes go into a sibling file ending in `.written`. Keep it with the original.
- **Wii mode is experimental.** The Mac headless build reaches the Wii Menu, edits Miis, opens the Electronic Manual, displays the Wii Shop Channel’s unavailable-service notice and returns to the Wii U Menu. Rendering remains incomplete. The drive takes Wii disc images (`.iso`) and the Wii Menu reads them, but no Wii game has been run yet. Wii mode needs a separate vWii Espresso Ancast key in addition to the vWii common key.
- **Camera and microphone.** The GamePad's camera and microphone use your computer's own.
- **Real GamePad.** A supported 5 GHz USB Wi-Fi adapter (RTL8822BU) can connect a real GamePad.

## Not yet tried or not done

- **Games.** Only a handful have been tried. Some will have graphics problems or won't start.
- **First runs.** The first time a game draws something new, the graphics driver compiles a shader, and this can slow a game for a few seconds. Later runs use a cache.
- **Hardware.** A physical GamePad paired on Windows with a NETGEAR A6150 using WinUSB. Audio and video quality are still being tested. Physical controllers, cameras and microphones still need broader testing.

## Set up your Wii U

You need keys from your Wii U. Wii U system software, keys, console identities and games are never included.

At the first start the program asks for them (import `keys.txt`, and optionally `otp.bin` and `seeprom.bin` for your console's identity), downloads the system software from Nintendo and prepares the console and GamePad. **Settings > Install System Software** installs another version later. Without a window:

```sh
virtual-wii-u --provision <data folder> --keys keys.txt --region usa --version latest
```

For Wii mode, the installer also needs the vWii common key and vWii Espresso Ancast key. See the [system software guide](Development.md#system-software) for supported imports.

Regions are `usa`, `eur` and `jpn`. To use your console's identity, add `--otp otp.bin --seeprom seeprom.bin`.

## Real GamePad on Windows

Extract the whole ZIP. Leave `GamePadAdapter.exe` beside `Virtual Wii U.exe`. Plug in a dedicated supported USB Wi-Fi adapter, such as the NETGEAR A6150 (0846:9055). Keep your internet connection on another adapter. Save your game, then choose **GamePad → Use Real GamePad**.

If asked, check the model, choose **Set Up Adapter** and approve the Windows administrator prompt. Windows uses its built-in WinUSB driver. No extra download is needed. The adapter stops working as an ordinary network connection while dedicated to the GamePad. If several adapters match, leave only the one you want plugged in for setup.

After the USB check, restart the console when prompted. Choose **Console → Press Sync**, press the red SYNC button on the physical GamePad and enter the four symbols shown on the TV. To request the previous driver, switch back to the built-in GamePad and open **Settings → GamePad Connection → Restore Previous Driver**. This requires a backup driver saved by Windows.

## Run

```sh
virtual-wii-u                                   # the window
virtual-wii-u --headless --data <data folder> --control <pipe>
```

During first-time pairing, select **Console → Press Sync**, then **GamePad → Press Sync**. Tap the four symbols on the GamePad in the order shown on the TV. To pair a physical GamePad, save first and choose **GamePad → Use Real GamePad**. Changing modes restarts the console.

For disc images, keep the corresponding 16-byte key or its 32-digit hexadecimal representation beside the image as `game.key` or with the same base name and a `.key` extension. Use copies of SD and USB images when testing writes.

The console starts in stand-by: press **Ctrl+P** (its POWER button) or the toolbar's Power button. Every action is in the menus; their shortcuts:

| Keys | |
| --- | --- |
| Ctrl+1, Ctrl+2, Ctrl+3 | both screens, TV only, GamePad only |
| F11, Alt+Enter, Ctrl+F | full screen (Escape leaves it) |
| Ctrl+P, Ctrl+Y, Ctrl+E | the console's POWER, SYNC and EJECT buttons (F12 is SYNC too) |
| Ctrl+Shift+P, Ctrl+Shift+Y, Ctrl+T | the GamePad's POWER, SYNC and TV buttons |
| Ctrl+Up, Ctrl+Down | the GamePad's volume |
| Ctrl+O | insert a disc (`.wud`/`.wux`); dropping one on the window works too |
| Ctrl+D, Ctrl+U (with Shift: remove) | SD card image, USB drive image |
| Ctrl+B (with Shift: remove) | scan an amiibo |
| Ctrl+S | screenshot, to Pictures/Virtual Wii U |
| Ctrl+Shift+S | open the screenshots folder |
| Ctrl+I, Ctrl+Shift+A, Ctrl+Shift+N | the Input, Audio and GamePad Connection windows |
| Ctrl+M | minimise |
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

The control pipe takes the commands in [control.h](src/app/control.h): GamePad touches and buttons, controllers, discs, SD cards, USB drives, power, screenshots and `quit`. On Linux and macOS the pipe is a FIFO at the path you give. On Windows it is the named pipe `\\.\pipe\<name>`.

On macOS the default data folder and settings live in `~/Library/Application Support/Virtual Wii U`. The default data folder is `~/.local/share/virtual-wii-u` on Linux and `%LOCALAPPDATA%\Virtual Wii U` on Windows. Settings are kept in `settings.ini`, in `~/.config/virtual-wii-u` or `%APPDATA%\Virtual Wii U`.

## Development

Read the [emulation rules](PHILOSOPHY.md) and the [codebase map](ARCHITECTURE.md). The project models hardware interfaces and runs the guest software unchanged.

Virtual Wii U is licensed under [GPL v3 or later](LICENSE). This independent project is unaffiliated with Nintendo.
