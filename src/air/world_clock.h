/* The emulated world's clock: microseconds of emulated time since the emulator started. The console's hardware
 * model moves it while the console has power, and the console's stand-by does while it has none; a device with
 * a processor of its own on another host thread (the GamePad) keeps in step with it, so that everything in the
 * emulated world runs at one rate however fast the host manages to go.
 * This is the emulator's scheduling, not a connection between the devices: nothing emulated can read it. */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void world_clock_add_ticks(uint64_t ticks);   /* periods of the console's 1.8984375 MHz timer: 128/243 us each */
uint64_t world_clock_us(void);                /* 0: no console has run yet */
#ifdef __cplusplus
}
#endif
