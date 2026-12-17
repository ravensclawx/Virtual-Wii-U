# Virtual Wii U

[Download for Mac](https://github.com/ravensclawx/Virtual-Wii-U/releases/latest) · [Watch the trailer](https://ravensclawx.github.io/Virtual-Wii-U/#video) · [Screenshots](https://ravensclawx.github.io/Virtual-Wii-U/#gallery)

Virtual Wii U emulates the console and GamePad on Apple silicon. Each runs its own firmware and communicates over an emulated Wi-Fi link. Keep both screens in one window or switch to just the TV or GamePad.

<img src="docs/media/menu.png" width="720" alt="WaraWara Plaza and the Wii U Menu running on Mac">

**Experimental.** Some games have graphics or timing issues, and others won’t start. Online features depend on service availability.

## Install

You’ll need an Apple silicon Mac running macOS 27 or later, an internet connection for setup and keys from your own Wii U. The download includes runtime libraries and [Realtek adapter firmware](resources/firmware/NOTICE.txt). Wii U system software, keys, console identities and games are not included.

Download the ZIP from [Releases](https://github.com/ravensclawx/Virtual-Wii-U/releases/latest), unzip it and move **Virtual Wii U** to Applications. This build is ad hoc signed and hasn’t been notarized by Apple. macOS may block it on first launch.

## Set up your Wii U

1. Select your region and system version. **Latest** is the default.
2. For a fresh console, leave **Console Identity** blank. To import your console’s identity, select its matching `otp.bin` and `seeprom.bin` files.
3. Enter any missing keys as 32 hexadecimal digits each. Importing an identity can supply four keys. You’ll still need the Espresso Ancast key.
4. Click **Download & Install**. The installer downloads system software from Nintendo where available and creates a virtual NAND for your settings and saves.
5. Allow camera and microphone access if you want to use them with the built-in GamePad. You can change these permissions later.
6. The console and GamePad start automatically. When prompted, choose **Console → Press Sync** (⌘Y), then **GamePad → Press Sync** (Y). Tap the four symbols on the GamePad in the order shown on the TV.
7. Follow the remaining prompts on the GamePad. On later launches, press ⌘P to turn on the console.

To pair a physical GamePad, connect a supported RTL8822BU 5 GHz USB Wi-Fi adapter and choose **GamePad → Use Real GamePad**. Save your progress first. Switching modes restarts the console.

## Play

Choose **File → Insert Disc** (⌘O) to open a `.wud` or `.wux` image. Keep its 16-byte key in the same folder as `game.key` or give it the same base name as the image with the extension `.key`. The key can also be written as 32 hexadecimal digits. Press ⌘E to eject.

| Action | Shortcut |
| --- | --- |
| Both screens, TV only, GamePad only | ⌘1, ⌘2, ⌘3 |
| Full screen | ⌃⌘F |
| Input, Audio, GamePad Connection | ⌘I, ⇧⌘A, ⇧⌘N |
| Console power, sync | ⌘P, ⌘Y |
| Scan amiibo, remove amiibo | ⌘B, ⇧⌘B |
| Take a screenshot, open screenshots folder | ⌘S, ⇧⌘S |

Virtual Wii U follows your Mac’s Light or Dark appearance automatically. Display transitions follow the Mac’s Reduce Motion setting.

Click the GamePad screen to touch it. The **GamePad** menu includes power, volume, battery, headphones and amiibo. Choose **GamePad → Camera & Microphone…** to review access or grant it later. The built-in GamePad uses only devices allowed by macOS. Speaker playback needs no microphone access.

## Controllers

Press **⌘I** and choose which controller the keyboard controls. The GamePad is selected by default. Click a binding to change it or right-click to clear it.

The **GamePad** menu shows the current keys while the keyboard controls the built-in GamePad. By default, press **P** for Power, **Y** for Sync, **T** for TV, and **[** or **]** to lower or raise the volume.

<img src="docs/media/controls.png" width="700" alt="Keyboard shortcuts and profiles for the Wii U GamePad">

With the Wii U Menu open, press **⌘I** and select **Wii Remote** or **Pro Controller**. Click **Pair**. Wait for **Connected**. The app reads the controller tables from your system software during pairing. For the Wii Remote, you can also attach a Nunchuk or use your mouse as the pointer.

| GamePad | Keyboard |
| --- | --- |
| A, B, X, Y | L, K, I, J |
| Control Pad | Arrow keys |
| Left stick | W, A, S, D |
| Right stick | U, B, N, M |
| Stick clicks | F, G |
| L, R, ZL, ZR | Q, E, Z, X |
| Plus, Minus, Home | Return, Delete, H |
| Power, TV, Sync | P, T, Y |
| Volume down and up | [ and ] |

## Storage and privacy

- **File → Open System Data Folder** opens `~/Library/Application Support/Virtual Wii U`. Quit before copying it. Back up the entire folder to keep saves and pairing data together.
- **Virtual Wii U → Install System Software** creates a new system. If you restart to install it, the old system and saves move to a **Previous System** folder.
- **File → SD Card** and **File → USB Drive** connect disk images. The console writes to them directly. Back them up before use.
- Screenshots go to `~/Pictures/Virtual Wii U`. Logs go to `~/Library/Logs/Virtual Wii U` when launched from Finder. Check both for personal information before sharing.

## Build from source

Install the Xcode Command Line Tools and Homebrew, then run these commands from the repository root.

```sh
brew install cmake ninja pkgconf sdl2-compat sdl3 openssl@3
tools/package.sh
open "dist/Virtual Wii U.app"
```

The packaging script builds the patched x264 encoder, bundles the libraries and creates a ZIP and SHA-256 checksum in `dist/`. It signs the app locally unless you set `SIGN_IDENTITY`.

Virtual Wii U is licensed under [GPL v3 or later](LICENSE). This independent project is unaffiliated with Nintendo.
