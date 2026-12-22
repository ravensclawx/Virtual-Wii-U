#pragma once
// The Wii U GamePad as a device inside the emulator: its chips run the GamePad's own boot ROM and flash on a
// host thread of their own, and its only connection to the console is the air (air/air.h), as a radio is the
// only connection of a real one. This is what the rest of the program may touch: the things a person touches
// (screen, loudspeaker, buttons, sticks, touch panel, the tag on the reader), nothing inside.
#include <cstdint>
#include <string>

namespace gamepad {

inline constexpr int kScreenWidth = 854, kScreenHeight = 480;

struct Input {
    uint16_t buttons = 0;         // the bits in buttons.h
    bool l3 = false, r3 = false, power = false;
    float lx = 0, ly = 0, rx = 0, ry = 0;     // -1..1, up and right positive
    bool touch = false; int tx = 0, ty = 0;   // screen coordinates, 0..853 and 0..479
};

// Starts the GamePad from the system files in `dir` (flash.bin, uic_eeprom.bin). False with a message in
// `error` when flash.bin is missing. `realtime` false: as fast as the host allows (tests). The GamePad is switched
// on `onAfter` seconds of the console's time after the console (gamepad.cpp says why not at once).
// `mode`: the mode the button controller starts the system chip in (0: the usual one).
// `startOff`: begin powered off (or in stand-by if its Wi-Fi chip holds a wake filter) until POWER, TV, SYNC or a wake packet.
bool Start(const std::string& dir, bool realtime, double onAfter, std::string& error, int mode = 0, bool startOff = false);
void Stop();                                     // switches it off and writes what its flash holds
bool Running();
void SetInput(const Input& in);
void Volume(int step);                           // the volume slider, up or down a step
void SetVolume(int position);                    // the volume slider put at a place, 0 (lowest) .. 255 (highest)
int VolumeSlider();                              // where the volume slider is, 0..255
// Motion sensors, raw units as the button controller reports them: accelerometer x y z (16 bits), gyroscope
// x y z (24 bits). STAND-IN: no sensor is modelled; the values stay until set again.
void Motion(const int16_t acc[3], const int32_t gyro[3]);
// The same from real sensors held as the GamePad would be: `acc` what an accelerometer reads, in g (at rest, 1 g
// away from the ground); `rate` the turning rate in radians a second, right-handed about each axis. The axes
// are the GamePad's, held with its screen facing up: [0] to the right, [1] out of the screen, [2] towards the
// person. gamepad.cpp says how these become raw values, and what is assumed in that.
void MotionSensed(const float acc[3], const float rate[3]);
void MotionAtRest();                             // lying flat and still
void PressSync();                                // the SYNC button on the back
void PressTv();                                  // the TV button
void Headphones(bool in);                        // a plug in the headphone socket
bool HeadphonesIn();
void Charger(bool in);                           // the AC adapter
bool ChargerIn();
// The battery's charge: 6 full .. 2 low, and 1 empty, at which the firmware switches the GamePad off.
void Battery(int level);
int BatteryLevel();
bool TagPresent();
bool Tag(const char* path, std::string* error = nullptr);                      // a tag dump on the NFC reader; null takes it away
// The screen as it is now: kScreenWidth x kScreenHeight, bytes R G B A.
// Returns whether the GamePad had power when this frame was published.
bool Screen(uint8_t* rgba);
uint64_t ScreenGeneration();
// The loudspeaker: 48 kHz, 16-bit stereo. Hands over up to `max` frames it was given since last asked; returns
// how many. May be called from the host's audio thread.
int Speaker(int16_t* out, int max);
// The camera: true while the GamePad's software has it taking pictures; only then is what it is given seen.
// A picture is 640 x 480, bytes R G B x; null: nothing to see (dark). May be called from any thread.
inline constexpr int kCameraWidth = 640, kCameraHeight = 480;
bool Rumbling();                                 // the rumble motor is running
bool SensorBarOn();                              // its Sensor Bar lights (for a Wii Remote's camera) are lit
bool CameraOn();
void Camera(const uint8_t* rgbx);
// The microphone: 48 kHz, 16 bits, one channel. True while the GamePad's software has it switched on; only then
// is what it is given heard. May be called from the host's audio thread.
bool MicrophoneOn();
void Microphone(const int16_t* samples, int count);
uint64_t Cycles();                               // 108 MHz periods run since the system chip last started

} // namespace gamepad
