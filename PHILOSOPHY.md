# Virtual-Wii-U: the rules

This file is binding. Anyone working on this emulator, human or AI, follows it. If a change
conflicts with it, the change is wrong, however well it works.

## The one sentence

**Emulate the hardware. Run Nintendo's software untouched.**

## The rules

### 1. The boundary is the hardware interface

Every chip is modelled at the level its software talks to it: registers, interrupts, memory,
buses, command streams, USB and radio packets. Nothing above that line is ours.

IOSU, the Cafe OS kernel, the loader, the system libraries, the Wii U Menu and every title run
exactly as shipped, from the console's own dumps.

### 2. Never rewrite, patch or fake the guest's software

- No reimplemented system libraries or system calls.
- No patches to guest code or data to get past a problem.
- No replies invented at the operating-system level (a faked IPC answer, a skipped driver, a
  forced return value).
- No per-title hacks.

If the real software asks the hardware a question, the hardware model answers it.

### 3. A hang or crash is a hardware gap

When something stalls, the question is always: *which chip behaviour was the real code waiting
for?* Find it by reading what the guest is doing (its own log text, its code, its threads), then
add that behaviour to the model.

Fixes found this way so far: the inter-core interrupt, the USB 1.1 controllers, the Bluetooth
module the driver waits for, the graphics chip's resolve copy. Each one was a missing piece of
hardware. None needed a change to the guest.

### 4. How the host executes it is free

Faithful means the guest cannot tell the difference. It does not mean slow.

- CPUs and the audio DSP: translate to the host's instructions (JIT).
- Graphics: the real driver writes the real registers and command stream; the guest's own shader
  programs are translated to the host's GPU (Vulkan).
- Video, audio and similar blocks: answer at the chip's real interface, do the heavy work with
  the host's own facilities.

The target is real Wii U speed on an ordinary x86-64 PC, on Linux and Windows.

### 5. Do not simulate what nothing can observe

No transistor-level timing, no chip internals that no software can see. They cost enormous
speed and buy nothing. Model timing only where real software depends on it.

### 6. Shortcuts are stepping stones, and are labelled

A stand-in is allowed when the real thing is not built yet, on three conditions:

1. It sits at a real hardware boundary (for example, a device's USB side), never inside the
   guest's software.
2. It is named as a stand-in in the code and in the notes.
3. It is meant to be replaced.

The console's GamePad host chip (DRH, src/console/drh) and the GamePad (src/gamepad) are the chips themselves, each
running Nintendo's firmware. The GamePad is a device of its own in the same program: its only connection to the
console is the air (src/air).

Current stand-ins, each labelled in the code with what it rests on:
(What is marked as seen below was seen on the macOS version, kept at the git tag macos-final, unless said
otherwise. On Linux and Windows the Wii U Menu has been seen on both screens through the Vulkan renderer.)
- **The air**, in place of the radio: which network is up, joining it by name and key, whole Ethernet frames,
  and the network's clock (the 'T' message, in place of beacons). The 802.11 exchange and the encryption are
  left out. It has two carriers with the same messages: inside the program, or UDP for a station outside it
  (another GamePad emulator; or an external radio bridge). When **Real GamePad (USB Wi-Fi)** mode is chosen
  (`src/host/radio`), the air stand-in is bypassed at `DrhWifi`'s hardware boundary and backed directly by a
  supported 5 GHz USB Wi-Fi adapter driven in userspace via libusb (`RadioDevice` + `Rtw8822buDevice` +
  IEEE 802.11n `SoftAp`): live hardware TSF anchors guest-clock pacing (`scheduler.cpp`) and `Event(82)`,
  open-mode EAPOL passes straight through so untouched `drh_fw.bin` runs real WPS pairing, secured mode runs
  Nintendo's WPA2-PSK/AES-128-CCMP 4-way handshake and data encryption over real 5 GHz radio frames (with
  audio/control queued ahead of video bursts and 5 GHz IQK enabled), and `DrhUsbf` aborts active endpoint DMA
  on buffer flush/disable for clean camera suspend/resume. Stepping stone: `Rtw8822buDevice` currently runs
  single-MPDU 20 MHz HT20 (MCS4) rather than 40 MHz HT40 + A-MPDU, so `DrhVideo` caps its H.264 target bitrate
  at 7.5 Mbps when `UsbAirBridge` is active to fit the 20 MHz airtime budget without stalls; this cap is meant
  to be lifted once 40 MHz + A-MPDU support is added.
- **Wake packets on the air**: 'W' carries the packet a chip sends to wake another device. The
  packet's contents are carried but not checked against the wake key.
- **Both Wi-Fi chips**, modelled at their SDIO interface. Each keeps the wake settings its firmware gives it:
  the DRH's module keeps the wake key across power-off (a file beside the DRH's flash, drh_wifi_memory.bin) and
  listens while the console is off (assumption: always, once it has a key); the GamePad's keeps its packet
  filter while the GamePad is in stand-by (persisted across runs in gamepad_wifi_memory.bin). Each reports a wake packet as sent 100 ms after it was given (event 81 in the
  DRH's chip, 79 in the GamePad's, from the two firmwares; that the event means "sent" and not "heard" is an
  assumption, made because the DRH's firmware waits for it without end and a console starts with no GamePad). The GamePad's chip sends a frame of the header alone when the firmware's
  send window is nearly used and nothing else is going out (assumption: when), and leaves the network when
  told to (no event of its own, an assumption). In the DRH's: the send window (the same in every frame), the report of the network's clock (event 82 every 100 ms), and what happens to stations when the
  network goes down (they are dropped and reported gone with event 12, an assumption). In the GamePad's: link
  loss reported as event 16 with flags 0 (an assumption).
- **The DRH's flash contents and boot loader**, built from the update file.
- **The GamePad's boot ROM and SPL** (src/gamepad/soc.cpp, `Soc::BootFromFlash`): `LVC_` is loaded straight from
  the active `INDX` volume in `flash.bin` into RAM at address 0, with the boot handoff word at `0x003FFFFC`
  (UIC boot state `0x2F`) and the post-bootrom system, timer, SPI, and GPIO register state written in place
  before starting at the reset vector.
- **The DRH's audio input** (0xF0005440): ring, position and period interrupt are from the firmware's driver;
  the sample layout in the ring and when the position starts again are assumptions.
- **The system chips' DMA block** (src/soc/dma.h, in the DRH and the GamePad): a transfer and a memory copy
  are done at once; the meaning of the copy units' row, step and fill registers is worked out from the values
  the two firmwares write.
- **The GamePad's one-channel sound output** (bit 7 at 0xF0005404): from one case in the firmware.
- **The GamePad's microphone**: the sound input block (0xF0005440, the DRH's model) filled from the host's
  microphone while the codec's converter is on and not muted. The codec's gain settings are not applied. That
  bit 5 at 0xF0005404 makes the input one channel is an assumption (it rests on the firmware's echo canceller).
  When the host produces audio slightly faster than the guest consumes it, `SoundIn` applies a short phase-locked
  crossfade splice (WSOLA) to keep latency bounded without hard sample drops. Seen working in System Settings'
  Microphone Test and Wii U Chat. On Linux: seen in the Microphone Test with SDL's file-fed `disk` audio driver (its
  meter follows bursts of noise; a steady tone does not move it); no physical microphone tried.
- **The GamePad's camera**: the video input and encoder blocks are the DRH's encoder model at 640x480, fed from
  the host's camera; frames come while the sensor is awake, at the rate its register gives. Seen working in Mii
  Maker's QR Code reader and Wii U Chat, through the DRH, the console's isochronous USB and its video decoder. On
  Linux: seen live in Mii Maker's QR Code reader from a V4L2 loopback camera fed a test picture (1280 x 720, cut to
  4:3 from the middle: our choice, src/app/camera.cpp); no physical camera tried.
- **The DRH's H.264 encoder** (src/console/drh/video.h): the block's interface is the chip's; the compression is done
  asynchronously on a worker thread by x264 with the GamePad patch (third_party/x264-drh-mode.patch, GPL) using
  zero-latency slice pacing, reporting encoded frames as the chunk count programmed in `kVenc + 0x38` (`rowsPerSlice`,
  e.g. 5 chunks of 6 MB rows for 480p so a real GamePad's `VDEC` completes frames with camera mode active).
  The console's refresh is taken to be 60000/1001 Hz.
- **The GamePad's video decoder**: the firmware's queue, ring and events; pictures decoded by FFmpeg.
- **The GamePad's serial ports' bit rate** (src/gamepad/uart.cpp), which sets how long a transfer to one takes: a
  16 MHz clock scaled by two registers, an assumption that fits the infrared driver's table of serial rates and
  the remote control's 38 kHz carrier.
- **The GamePad's infrared port** (serial port 2, src/gamepad/uart.h): the registers its driver uses, the
  transmitter-empty interrupt, and what it sends kept and shown (the TV Remote's codes, as on and off times).
  The light is not modelled and nothing is in front of the port: no byte ever arrives, and a receive ends by the
  firmware's own time limit (the DMA block's stop bit, an assumption from the driver). Whether a real port
  sees its own light is not known. The data link between two devices ("ircom") has only been run as far as
  its set-up.
- **The GamePad's Sensor Bar lights**: pin 5 (0xF0005118), taken as lit while it is high. Written, not run: no
  software tried so far switches them on.
- **The GamePad's NFC reader chip**, and its **motion sensors and touch pressure**: raw values set by hand; the motion
  sensors also from a host game controller's accelerometer and gyroscope (src/app/controls.cpp), whose axes are
  taken to be the GamePad's held the same way (SDL's: right, out of the face, towards the person; an ASSUMPTION
  resting on SDL's definition, then gamepad.cpp's own assumptions about the raw units).
- **The GamePad's touch panel**: no panel is modelled. Its reading for a finger at a place on the screen is the
  one that the calibration kept in the UIC's settings memory maps back to that place (the record at 0x1344, whose
  place and layout are from the firmware's own table and default; the firmware's default when the record is not
  valid). System Settings' calibration writes that record, and touches follow it. The same bytes are also at
  0x1253 and 0x12D3 in the dump, and their part is not known.
- **The Bluetooth module** (src/console/bluetooth.h), modelled at its USB side as IOSU's stack uses it, with the
  link keys it keeps for the console (a file, bt_module_memory.bin). Its radio has no physics: devices are in
  range or not, and what passes between module and device below L2CAP (paging, the link manager, the key
  arithmetic) is not modelled; a pairing makes a random key both sides keep. The module's address and
  versions are made up. It has its own clock, not the USB bus's. With the console's Bluetooth mode pin low
  (Latte's pin 27, as IOSU leaves it before power-off and in its background mode) the module works alone: a
  call from a device it holds a key for makes it ask the power controller (assumption: that this is what the
  mode is, from IOSU's side alone). SYNC held gives the event on which IOSU forgets every controller (that the
  event stands for the long press is taken from the Wii; written, not yet run).
- **A Wii Remote** (src/remote): a device of its own on that radio, from L2CAP up: service record, HID
  channels, reports, memory, the camera's view of the Sensor Bar. Its firmware is not among the dumps; the
  behaviour is from public knowledge of the remote and from what the console's software asks. The service
  record is rebuilt. When the compatibility USB controllers reset, a remote paired
  and linked within the last five seconds retries paging for up to five seconds.
  Both intervals are assumptions. Connection and HID setup remain guest-driven.
  The address is made up, and where the camera sees the lights for a given pointer position
  was measured against the Wii U Menu and the Wii video output separately.
  The Wii fit uses quarter-screen targets and assumes a Sensor Bar above the TV.
  The television's Sensor Bar is taken as always lit. Pointed at the
  GamePad's screen the remote sees the GamePad's lights while those are on, placed by the same rule (an
  assumption, not measured). Its player lamps and rumble motor are kept as the console's reports
  set them (rumble: bit 0 of every output report) and shown. Its loudspeaker (src/remote/speaker.h) takes both public
  formats and is heard from the host (run only by tests/remote_speaker_check.cpp: no software tried so far uses it). Its
  acceleration and a Nunchuk are numbers set from the host's side, scaled by calibration blocks of typical public values
  (the directions of the axes and the pause after a Nunchuk comes are assumptions; run only by tests/wii_remote_check.cpp).
  From a host game controller (src/app/controls.cpp): its accelerometer is the remote's, the controller taken to be
  held as the default bindings have it (sideways, pointer end to the left; upright when a Nunchuk is in), an
  ASSUMPTION about how the person holds it; its rumble motor is felt in the host controller driving it.
  No Motion Plus: the console checks that one is genuine. A paired one whose
  button is pressed calls its console for 30 s (how long a real one does is not known).
- **Host game controllers** (src/app/controls.cpp): a person's hands, not a chip: they give the emulated
  controllers' buttons and sticks at the place a person does (gamepad::Input, remote::Hands), so nothing of the
  hardware is skipped. ASSUMPTION: the GamePad's stick reading is linear over the full 12-bit range of the button
  controller's report (gamepad.cpp, Stick) and a stick pushed all the way reaches its ends, as keys do; the real
  sticks' range and the console's calibration of them are not known. The dead zone (15% of travel) and the rumble
  strengths are our choices. Seen on Linux with a uinput controller: the Wii U Menu and New Super Mario Bros. U
  played with its D-pad, buttons and stick, and the GamePad's rumble felt in it.
- **A Wii U Pro Controller**: the same model with the extension registers and the extension cipher the console
  switches on. The cipher's tables are not ours to ship: they are taken from the console's own memory
  during console sync (src/host/controller_tables.h, also tools/extension_cipher.py), into the data folder.
  Without them the controller is left out.
- **The Espresso's boot ROM** (src/console/boot.h): its one job, decrypting and checking the kernel image using
  `espresso_ancast.key`, is done in its place. For Wii mode the model uses `vwii_ancast.key` and
  the MEM1 boot image at 0x01330000. The header hash can cover encrypted data. It does not prove
  that decryption succeeded. Signature verification and the physical keybank lock are unmodelled.
- **Wii compatibility mode** is a stand-in at the memory controller and interrupt registers. C2WBoot
  stores its loader at 0x01800000 and reads its entry at 0x01000000 after switching buses. We assume
  LT_CAMCOMPAT bit 0 selects the upper eight MiB window, core 1 alone runs, and the last 32 KiB of
  SRAM appear at 0xFFFE0000. The complete memory controller block permutation is unmodelled.
  Flush completion is immediate. During cache invalidation the low nibble of 0x0D80018C
  reports master 9 when IOS configures the AHB arbiter for it. This is inferred from the
  register sequence, with no contention or grant latency. The legacy mailbox uses its own latches. On the Mac headless build, Wii IOS and the PPC image
  accepted A on the Health and Safety screen and displayed the Wii Menu channel grid.
  Tests reached the 3D Mii editor, navigated the Electronic Manual and booted back
  to Wii U. Launching a Wii game remains unverified.
- **Wii USB reset** uses combined CPU and system reset assertion in compatibility
  mode as a stand-in for the USB reset line during IOS reload. The two legacy OHCI
  controllers drop their old schedules and reenter USB reset with devices attached.
  A controller command reset still enters suspend. The wiring and timing are inferred.
- **Wii video** uses a beam counter and four programmable comparisons driven by the Latte
  timer. CPU-written YCbCr framebuffers are decoded as full-width pictures. We weave paired
  fields and omit scaling, filtering, stereo, and odd-pixel offsets. GX rendering is incomplete.
- **Wii GX** gathers 32-byte bursts into RAM. When GPLink is set, the decoder
  consumes them immediately. It handles one level of display lists and indexed
  XF loads. With the machine running, a thread of the chip's own reads the FIFO and draws, so the processor goes on meanwhile; the pixel engine's finish and token events are raised when that thread reaches them. The processor waits only when more than 1 MiB is unread (our choice: FIFO size, watermarks and breakpoints are not modelled). Seen on the Mac: opening and closing a Wii Menu channel holds 99-101% speed (67% for half a second before). The CPU handles a limited fixed-function path for solid,
  axis-aligned rectangles with direct XYZ coordinates, clears, and unscaled YCbCr copies.
  A second path handles direct positions, RGBA8 and float or fixed-point ST. It samples
  tiled intensity, RGB, indexed and CMPR textures. Rectangles choose nearest or
  bilinear filtering from the base-level footprint. Triangles approximate the footprint
  at the centroid and select one filter per texture for the entire triangle.
  Mip selection and anisotropic filtering are missing. Palette loads
  use a separate memory buffer. Texture cache invalidation and bus contention are unmodelled.
  It assumes affine rectangles, interpolates vertex colors over two triangles and
  applies alpha comparisons after shading. It keeps an 8-bit alpha plane for
  RGBA6 targets without reproducing the hardware's 6-bit color precision. TEV uses the requested stage
  order, color inputs and destination registers, with an optimized path for intensity
  interpolation. Packed R8, GR16 and BGR24 comparisons share color operands with
  the alpha stage. RGB8 and A8 compare each component independently. It clamps
  intermediate results and omits indirect textures. Each stage selects separate texture and raster
  channel swaps. Before the first writes we assume all four tables preserve RGBA.
  The polygon path covers lists, fans, strips and quads with direct or independently
  byte- or halfword-indexed XY/XYZ, one normal, one color and one ST. It supports all
  six packed vertex color encodings. The first color channel models ambient,
  diffuse, spot and specular lighting, using floating point for attenuation.
  Exact rounding and degenerate light vectors are unverified. Polygon TEV stages can
  select projected coordinates from ST0, object positions and normals, with
  optional normalization and a post-transform. Bump mapping and additional
  vertex ST inputs on triangles remain unmodelled. It clips eye-crossing polygons in homogeneous
  space to a one-pixel guard band outside the framebuffer and rejects out-of-range
  depth per fragment. The guard band is a stand-in for the exact hardware clip volume.
  Coverage uses a 1/16-pixel grid and top-left fill rule. Cached affine rectangles
  bypass depth. Multi-ST quads still assume affine mapping.
  The pixel engine supports all 16 bitwise logic operations. XFB copies combine the
  seven filter coefficients into three rows for non-AA pixels, assuming a centered
  filter before the first BP write. AA sample locations and vertical scaling are missing.
  RGB565, RGB5A3 and RGBA8 texture copies use 4x4 tiles with optional box filtering.
  Pixel engine interrupts follow decoded commands. Unsupported primitives stop decoding.
  We treat PI FIFO abort (0x0C003018 bit 0) as immediate, dropping partial commands
  and ignoring gather writes until released. A combined compatibility reset clears
  the FIFO state. The timing and exact reset scope are assumptions.
  Watermarks, breakpoints, other texture formats and general rasterization are missing.
- **Wii instruction fetch** in the JIT retains whole 32-byte instruction lines until
  invalidation, so a data-side clear cannot erase the tail of an executing block.
  Replacement is coupled to translation lifetime. Cache associativity and latency
  are unmodelled. The standalone interpreter still fetches directly from memory.
- **Wii locked cache** transfers treat the RAM address in DMAU as physical.
  The cache operand uses the data translation map. The first 16 KiB at
  0xE0000000 aliases the local locked-cache buffer. Timing and queue contention
  are unmodelled. Cafe retains its existing translated DMA path.
- **Wii drive interface** carries the Wii drive's commands to the existing drive model: inquiry, read and
  read ID (A8), burst cutting area (DA, taken as zeros), request error (E0), stop motor, seek and audio set-up
  (accepted, nothing to turn). The DVD-Video commands are refused. DMA is immediate.
  The cover signal follows disc presence. The status interrupt uses Starlet IRQ 18.
  A Wii disc is a plain image (.iso). To IOSU the drive reports it as a Wii disc and answers its packet forms
  of the same reads (E8, DA) and the 32 bytes it takes after each read (ED: their contents are an assumption).
  Seen on the Mac with a made-up, unsigned image only: the Wii U Menu shows the Wii disc icon and starts Wii
  mode; Wii IOS reads the ID, partition table, region block and ticket; the Disc Channel then says "Unable to
  read the disc", as it must for a ticket Nintendo did not sign. A real Wii disc has not been tried.
- **Wii mode buttons** use an idle-high reset pin at PI bit 16 and a separate power input
  on [Hollywood GPIO 0](https://www.wiibrew.org/wiki/Hardware/Hollywood_GPIOs). The active-high
  pulse duration of 10 ms is an assumption. Cafe mode uses the active-low SMC line.
- **Wii serial interface** probes of the four wired controller ports complete immediately
  with no response. Only transfer completion and the empty-port status are modelled.
- **Wii EXI** channels 1 and 2 complete transfers immediately with no accessories attached.
  We assume an undriven data line reads high. DMA to accessories is unmodelled.
- **NAND** reset completes synchronously. Bit 29 is held clear because controller failures are
  unmodelled. IOS acknowledges with 0x7FFFFFFF and checks that bit before requesting the chip ID.
  The hardware checksum result currently mirrors the stored spare bytes. This keeps earlier
  overlays readable but prevents detection of bit errors by that mechanism.
- **HDMI transmitter** status 0x96 latches bits 0x14 on command 0x95, inferred from the guest’s
  polling loop. The electrical link and the time needed for training are unmodelled.
- **Classic Controller extensions** use synthetic calibration and button-driven trigger clicks.
  The default and high-resolution report formats, replacement and interleaved IR reports are
  exercised by `wii_remote_check`. Spot brightness and size are approximations.
- **Vulkan logic operations** on devices without native support use a pre-draw destination snapshot.
  Overlapping primitives within the same draw may see an earlier destination colour.

In the console, besides the above:
- **Starbuck's boot chain** (boot0, boot1): not run (though boot1 is provisioned onto raw SLC blocks 0–1). IOSU's
  image is loaded straight into memory and the record the boot chain hands over is written in its place. Because
  `boot0`/`boot1` are skipped, `Latte::PowerDrh` (src/console/latte/latte.cpp) advances the DRH ~1 s before IOSU
  starts so it is already enumerated on EHCI-2, matching real hardware boot order.
- **The console's Wi-Fi chip**, at its SDIO interface: the answers of its firmware are written by hand. Its memory is
  240 KiB (how that is divided into banks is an assumption). There is
  no radio behind it but one made-up network, with its own address service (DHCP, ARP, DNS) and the host's
  sockets carrying UDP and TCP to the internet.
- **The sound DSP's boot ROM and coefficient ROM**: neither is among the dumps. The ROM's services (the mail
  exchange that loads a program, call 0x8085, the return to the ROM) are done in its place; the coefficients
  are computed. Wii mode maps the three sample conversion tables at DSP word
  0x1000. They approximate the ROM contents and write protection is unmodelled.
  AI DMA follows the guest's 32/48 kHz selection at 3 ms granularity. Conversion
  to 48 kHz uses our own windowed sinc filter with 12 input frames of delay.
  Sub-period DMA timing and the console's exact filter response are unverified.
  Wii mode exposes one boot message per release from halt. Its ARAM DMA
  uses the first 64 MiB of MEM2 and raises completion immediately. DSP DMA in Wii mode
  takes the low 29 address bits, inferred from cached pointers in boot messages. Timing, contention and
  transfers outside the mapped range are unmodelled. The layout of the output registers is worked out from the console's output program.
- **Six-channel sound on the TV output** (src/console/latte/dsp_interface.h, latte.cpp at 0x0D006E00): the
  output takes six channels to a frame while bit 2 of 0x0D006E00 is set (which of the two words the sound
  library writes there carries it is an assumption). Which of the DSP's two sets of output registers is the
  TV's (the FFC8 set) and which the GamePad's is taken from where the two sound libraries put their
  six-channel blocks. The order of the six in a frame is worked out from System
  Settings' surround sample and the audio infoframe, with one assumption (that the three pairs are alike:
  right before left); the two-channel order follows from it and was changed to match. Seen: the sample's five
  sounds each in its channel in a recording of the output (audio.tv.wav). Not listened to. On a host output
  with fewer than six channels the six are mixed down to two (ITU-R BS.775 coefficients, our choice).
- **The graphics chip's microcode and command processor**: the microcode the driver uploads is stored, not run;
  the command stream it would interpret is interpreted directly. Status registers always read idle, the
  display always reports vertical blanking, queries and waits in the command stream are not modelled.
- **Clears and copies drawn as rectangles**: a three- or four-corner draw the renderer does not take is
  recognised by its register pattern and done as a clear or a copy. This is a guess at what the draw means,
  not the draw; it is to be replaced by running the draw. Of the stencil state of such a draw it reads two
  cases: the stencil clear bit of DB_RENDER_CONTROL (seen: Mii Maker), and a state that writes the reference
  value everywhere (written, not run).
- **The renderer, where the host draws differently from the chip** (src/host/gpu/vk_*.cpp, the Vulkan renderer, which
  carries over the choices of the Metal one at macos-final; each marked NOT DONE or ASSUMPTION at its place). Seen on
  Linux (RADV) and Windows (lavapipe): the Wii U Menu on both screens as on the macOS version. Stream-out and the geometry
  stage are compute programs, as on the Metal renderer (see the translator below); a device without 32-bit index values
  (fullDrawIndexUint32) leaves geometry-stage draws out and says so once in the log:
  - Depth is kept as 32-bit float whatever the guest's depth format; a format with a stencil plane gets an
    8-bit one beside it. The stencil test and operations are the chip's, from DB_DEPTH_CONTROL and
    DB_STENCILREFMASK (written, not run: no title tried so far draws with the stencil test on).
  - Multisampled surfaces: the samples are the host's, averaged into the surface at the end of every pass (depth
    and stencil: sample 0 kept), not at the guest's resolve, which is then a plain copy. They are never in guest
    memory; a shader that reads single samples gets the average; eight samples become the host's most.
    PA_SC_AA_MASK selects covered samples by pixel parity in the fragment shader. Before any mask write we
    assume full coverage. When the host has fewer samples only corresponding low bits participate. Masking
    before centroid determination is unmodelled. When samples are filled from a surface the stencil plane is set to 0. The guest's sample
    positions (PA_SC_AA_SAMPLE_LOCS) are set with each draw where the host has VK_EXT_sample_locations (RADV); without
    it (lavapipe) the host's standard ones are used and the log says so once. Positions left at 0 are taken as not set
    (the host's standard ones). Seen on Linux: Mii Maker asks for two samples and is drawn with two, its picture as on
    the macOS version; the guest's positions run only by tests/geometry_check.cpp.
  - The logic operation between source and destination (ROP3) is done by the host's logic operation on 8-bit targets
    that are not sRGB, for the codes that do not use the pattern, with blending off (an assumption); on others it is a
    copy. Blend factors of the pixel shader's second colour output are done for the first target. Both run only by
    tests/geometry_check.cpp. The constant blend colour is done (written, not run).
  - A colour target of 32-bit float channels is blended only when its CB_COLORn_INFO has BLEND_FLOAT32 set, and no
    target is blended with BLEND_BYPASS set; otherwise the colour is written as it is (from the R6xx/R7xx register
    reference). Seen: the Wii U Menu's sun glare, whose visibility points sum into a 1x1 32_32_32_32_FLOAT target
    with additive blending and neither bit set; blended, the glare whites out the television's picture. (The Metal
    renderer never drew those points: Metal drops points whose size the vertex program does not give.)
  - The blend word shared by all colour targets when CB_COLOR_CONTROL's per-target bit is clear is taken to
    be CB_BLEND0_CONTROL, because that is where the console's driver puts it; on the R700 family it is
    CB_BLEND_CONTROL.
  - Points are drawn at the size in PA_SU_POINT_SIZE, its width taken for the height too, or with
    PA_CL_VS_OUT_CNTL.USE_VTX_POINT_SIZE at the size in x of the vertex program's misc vector (export 61, the whole
    width as Mesa's r600 driver exports it), clamped to PA_SU_POINT_MINMAX (assumption: the clamp applies to that size
    only). The vertex program's size runs only by tests/geometry_check.cpp: the only points seen in titles are one pixel.
  - A pixel program's own depth (export 61, in x) replaces the interpolated one whenever the program exports it
    (assumption: DB_SHADER_CONTROL's Z_EXPORT_ENABLE is taken as set with it, as the console's driver sets it from the
    program's header); the stencil and sample-mask exports beside it are not done. Run only by tests/geometry_check.cpp.
  - Further colour targets are drawn by repeating the draw for each.
  - A rectangle list's fourth corner is made from the vertex shader's inputs, not from its outputs (written,
    not run). Flat shading takes its vertex as the host does. The chip's 2D primitive types are not drawn.
  - Textures: integer and scaled number types are read as normalised; the stencil plane cannot be sampled;
    a 3D texture is an 8-bit atlas of its slices. The bit layouts of 4_4, 1_5_5_5, 4_4_4_4, 5_5_5_1,
    10_10_10_2 and 11_11_10_FLOAT are taken from the formats' names (written, not run). A format that is
    not converted is said so once in the log and its bytes are used as they are.
- **The translation of the guest's shader programs** (src/host/gpu/shader.cpp; assumptions marked at their place):
  - The geometry stage (VGT_GS_MODE mode 3) runs the guest's vertex and geometry programs as GLSL compute programs
    and the copy program as the draw's vertex program, as on the macOS version: checked by tests/geometry_check.cpp
    with programs assembled by hand (Linux, RADV and lavapipe); no title tried so far uses one. The two rings are the
    host's own; the guest's ring memory is not written. A draw that needs more than 128 MiB of the second ring is done
    in parts. Assumptions: the order in which the vertices of strips, quads and adjacency primitives reach the
    program. The other modes of that register, the compute shaders among them, are not modelled: such a draw is
    left out and said so once in the log.
  - Stream-out: the vertex program (with a geometry stage, the copy program) runs as a compute program once for each
    vertex of each whole point, line or triangle, and its MEM_STREAM writes are copied into the guest's buffer. Strips,
    fans and loops are recorded as separate primitives, in the order the host would draw them (assumption: which
    order the chip writes them in); adjacency and rectangle lists are not done without a geometry program (left out,
    said once in the log). A draw that writes several stream-out buffers is run once for each. Checked by
    tests/geometry_check.cpp (with and without a geometry stage); not seen in a title on Linux (the Wii U Menu, New
    Super Mario Bros. U to its world map).
  - Loops, calls, loop-indexed addressing, the boolean and loop constants and most of the rarer arithmetic and
    texture instructions are checked by tests/shader_run_check.cpp (run by Vulkan for one pixel) with programs
    assembled by hand; few are used by the titles tried. An instruction the translator does not know gives 0 and is
    named once in the log.
- **The video decoder in the graphics chip (UVD)**: registers, ring and interrupts are the chip's. Its firmware
  is not run: the messages meant for it are read on the host and the pictures decoded by FFmpeg.
  Only H.264; scaling lists are not passed. After a picture the result word the driver library reads is
  written to the feedback buffer (2 for a decoded picture, 6 for one the host could not decode: the second
  is an assumption). In a session made with flag bit 1, as the camera library makes it, the stream is taken
  to be one slice without escape bytes, as the GamePad's encoder sends it (assumption: that the firmware
  goes by that flag; nothing on the PowerPC side marks such a stream).
- **The disc drive** (src/console/disc_drive.h): the drive's firmware is not among the dumps; its commands are
  answered as IOSU's drive code expects, read from that code. It holds the key it shares with its console
  (taken from the console's key stores) and does its side of the proof and the session key. A disc is an
  image file (.wud or .wux, with its key beside it) put in and taken out by hand or by EJECT; reads are
  answered from it. Seen working with a retail .wux image: accepted by the Wii U Menu and launched into the
  title. Assumptions: its answer to a wrong proof, its sense key with no disc, a serial number of zeros. The
  SATA block's interrupt registers and the cover signal (0x0D006004) are from IOSU's driver.
- **A USB drive** (src/console/usb_drive.h): no particular drive; a generic high-speed mass-storage device at
  its USB side (descriptors, bulk-only transport, the SCSI commands a disk gets), its sectors an image file
  written in place. Made-up identity; a fixed disk with 512-byte sectors, always ready, never failing, with no
  ATA pass-through. It goes into a port of the first USB 2.0 controller (assumption: those are the rear
  sockets). Seen: IOSU's USB stack enumerates it, its
  mass-storage driver (TEST UNIT READY, READ CAPACITY (10), MODE SENSE (10), READ (10), WRITE (10)) attaches
  it, System Settings formats it and lists it with its free space; plugging and unplugging while running are
  noticed. NOT SEEN: a title on the drive, the drive after a restart of the emulator. The other commands are
  written from the standards and run only by tests/removable_media_check.cpp.
- **A USB keyboard** (src/console/usb_keyboard.h): no particular keyboard; a generic full-speed USB 1.1 HID Boot
  Keyboard (interface class 3, subclass 1, protocol 1; standard 63-byte report descriptor, 8-byte interrupt IN
  reports, GET/SET_REPORT/IDLE/PROTOCOL) on OHCI-0:0 port 1. Made-up identity (VID 0x1209, PID 0x0002). Hot-plugged
  when enabled in Controllers; host keyboard events map directly to USB HID usage IDs while
  pausing keyboard-to-controller bindings. Seen: IOSU's UHS0 enumerates it, PID 4 (IOS-PAD/HID) claims interface 0
  and enables interrupt IN endpoint 0x81, interrupt IN reports are delivered, and hot-unplug tears it down cleanly.
  Checked by tests/usb_keyboard_check.cpp.
- **An SD card** (src/console/sd_card.h) in the front slot (the SDHCI controller at 0x0D070000): no particular
  card. The image supplies writable sectors unless opened read-only. Images through 2 GiB use standard
  capacity with byte addresses and CSD v1. Larger images use sector addresses and CSD v2.
  Capacity rounds down to 512 KiB units. Only 512-byte transfers are supported. Identity is synthetic.
  Commands complete immediately and the card never reports busy.
  3.3 V signalling at default and high speed only. The slot's controller reports the card-detect and
  write-protect switches and raises the insertion and removal interrupts (its interrupt line to Latte is a
  level for this controller); data moves by SDMA all at once, or a block at a time through the data port. 
  Seen: IOSU's driver takes the insertion interrupt, starts the card (CMD0, 8, 55/ACMD41, 2, 3, 9, 7, 13, 16,
  ACMD6, CMD6, ACMD13, CMD17, all data by SDMA), attaches its FAT volume, and detaches it on removal.
  Wii mode detected removal and reinsertion of a 4 GiB FAT32 image. An original Wii title enumerated
  JPEGs on a 512 MiB FAT16 image. Guest writes and the data port still need live verification.
- **The power controller's I2C port in Latte** (src/console/latte/i2c.h): the read register gives a byte one
  read behind its queue, as IOSU's driver uses it (one read for the count, then one a byte).
- **The clock chip and its memory** (EXI) and **the television** (one HDMI sink with a made-up EDID, which by a
  setting offers two-channel sound only or six-channel as well):
  register stores and fixed answers. The clock chip is also the power switch: writing its power-off bit ends
  the power cycle (src/console/rtc.h). Its seconds counter counts with the host's clock, also while the emulator is
  not running, and it and the chip's memory are kept in a file (rtc_memory.bin); its two timers are not counted.
- **The power controller** (SMC, on I2C, src/console/smc.h): a register store that keeps its contents while the
  console is off, and the stand-by timer IOSU arms before power-off (15 s after a shutdown, an hour after a
  background update), which switches the console on again. While the console runs it reports the POWER
  button: a bit in its event flags and its interrupt line, which reaches IOSU on Latte's pin 0 (assumptions: the
  line is low while a flag is set, reading the flags clears them), and the EJECT button, a disc going in or
  out and the Bluetooth module's request the same way.
  Its POWER lamp is kept as the system software's commands leave it (the commands' numbers and names are from
  IOSU's table; that the three "indicators" are the lamp's blue, orange and red, and the values off, on and
  pulsing, are assumptions), with two things the chip is taken to do by itself: blue when it switches the
  console on for a person, and while the console is off, orange if the stand-by timer is armed (Standby Functions
  enabled) and red otherwise. The notification lamp's register is kept and shown as written. Single-byte commands
  reach the model through the I2C port (`I2cSmc::Write32`).
- **Stand-by** (src/console/console.cpp): the console off is a loop in which only the clock, the power
  controller's timer, the POWER and EJECT buttons, the DRH's Wi-Fi module and a paired controller's call exist.
  What switched the console on (button, timer, GamePad, controller) is handed to IOSU by the boot chain
  stand-in as the power-on flags; the flag used for a wake by the GamePad (WAKEREQ1) is an assumption that
  IOSU's own log confirms as a normal start.
- **The console's reset** (bit 0 of 0x0D8005E0 cleared, as IOSU's kernel does to leave its background mode):
  the power cycle ends and a new one starts with the main memory kept. The boot chain stand-in hands back the
  boot record IOSU left in memory unchanged. We assume resets from Wii mode require a fresh
  record because Wii IOS can overwrite the shared heap. We rebuild the PRSH section table
  on both paths. The exact reset flags supplied by physical boot1 are unknown.
- **The GamePad's button controller (UIC) and power**: stand-by and off are states of the UIC model, which
  keeps the start data and sub-parameter across restarts of the system chip. From stand-by, POWER starts the
  firmware in its Quick Start mode (14, parameter 1) and a wake packet from the console in mode 14, parameter 0;
  from off, POWER starts mode 0. Which mode the real UIC picks is worked out from the firmware's side only.
- **Waiting without running**: when the code a processor is in is known to be its operating system's idle loop
  (Starbuck's, by address; Cafe OS's, by address ranges), the instructions are not run and time moves to the
  next event. This knows one version of Nintendo's software and is to be replaced by detection that does not.
  (Neither system signals the hardware when it waits, and a first detector by behaviour did not hold: see
  src/console/idle.h.)
  Wii mode also recognizes three-instruction load, compare and branch loops polling
  RAM for a nonzero value. The scheduler assumes another CPU or device cannot change
  that word within the skipped part of one slice. It checks memory again each slice.
  It only shortens a loop when its destination and flags are already stable.
- Processor details taken as instant or absent: the Espresso's locked-cache transfers and floating-point
  exception flags. In the ARM cores (one model, src/cpu/arm926): the pages' own permission bits are not
  checked; domain access is checked in the DRH and the GamePad but not in Starbuck; taking an interrupt costs
  no time.

Smaller assumptions in the DRH and the GamePad, each marked at its place in the code:
- DRH: its reset line taken as pulled high while the console's pin is not driving it; its chip revision (0x40, the
  lowest for which IOSU uses the chip's wake-on-wireless); the flash part (an 8 MiB
  Macronix, never busy); the Wi-Fi chip's identity, memory size and
  answer delay, its signal strength answer, how its send window refills; the interrupt controller's threshold
  on acknowledge; the SD host's capability and version words; one instruction per clock; in the USB function,
  what a full packet does; in the video blocks, the frame time held, when data follows a start, the error bit,
  the colour matrix; no rate control, no reference store.
- GamePad: the flash part (a 32 MiB Macronix, never busy); the SD host's capability word (its version, 0x8901, is the one the firmware's echo canceller checks for); the microsecond counter running at 0.9973 of its nominal rate
  (from the firmware's own trim); the layers' opacity, black with both layers off, and the scan timing of the screen controller; the screen
  driver chip as its commands for display on and off and the backlight (the light taken as in proportion to the duty the firmware sets, and Screen Brightness 5, the brightest it sets, shown at the host's full brightness: a choice of ours; Power-Saving Mode shown by a rule of our own, the chip's not being known); the camera sensor as its registers alone; the sound input's second line (30) as a 180 Hz
  tick; the Wi-Fi chip's channel and signal answers, its scan and join-failure reports, and the report of
  the network's clock every 100 ms; the UIC's version taken from the flash's contents, its state at start, its
  settings memory when no dump exists (provisioning writes the factory initial-boot flag `1` + CRC-16 at
  `0x1374..0x1376` so `LVC_` shows its out-of-box first-boot screen until pairing clears it to `0`), a battery level set by hand (one number in the input report and in the answer to command 0x10; 0 with the AC adapter in), the screen-state bits it puts in the input
  report (from the console's GamePad library, which reads them back), and the headphone and AC adapter bits
  set by hand; the rumble motor taken to be pin 4 (0xF0005114): seen switching on Linux, on for about 200 ms twice
  when Mario loses a life in New Super Mario Bros. U (felt through a host controller).
- The UIC's commands whose meaning is not known (uic.cpp says what the firmware's side shows of each): 0x0c
  with its 0x66 bytes is kept and not acted on; 0x0a is answered with six zeros (an assumption; the firmware
  hands them to the console as they are); 0x0f is answered with the mode the UIC started the system chip in
  (the first byte's meaning is from the firmware; the second is taken as 0); 0x14 and 0x17 are ignored. Not
  listed before, and still unanswered: 0x00, 0x08, 0x09, 0x0d, 0x0e, 0x21 and 0x31, which the firmware can
  also send.

Not modelled, and visible:
- How long the GamePad takes to start. This model is ready to join 0.6 s after power-on, far sooner than a real
  one, and a GamePad that joins before the console's host chip has restarted its network (about 1 s after the
  console starts) is dropped and its firmware gives up. Until the start-up times are modelled the GamePad is
  switched on 2 s of console time after the console (Settings), as a person would.
- The GamePad's infrared light itself (what the port sends goes nowhere), the 802.11 exchange and encryption.

### 7. The end state

Every chip in the console emulated, the console's real software running on all of it, and the
GamePad as a separately emulated device talking to the console over virtual Wi-Fi.

## Why

Correctness comes from the console itself. If the hardware model is right, everything Nintendo
wrote works, without anyone reimplementing it or guessing at it. Every gap found is a real fact
about the machine, and fixing it fixes every title that depends on it.

## For AI assistants

- Read this before changing anything. It overrides convenience.
- If the quickest fix breaks a rule above, do not make it. Say so, and find the hardware gap.
- If a stand-in is truly needed, propose it, label it, and record it under rule 6.
- Report what was verified and what was not. An untested model is said to be untested.
