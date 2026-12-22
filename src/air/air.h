/* The air: the space between the two Wi-Fi chips, the one on the console's GamePad host chip (DRH) and the one
 * in the GamePad. STAND-IN for the radio (PHILOSOPHY.md rule 6): there is no 802.11 exchange and no encryption.
 *
 * What crosses is what would cross the air, one level up: which network is there, joining it with its name and
 * key, whole Ethernet frames, and the network's clock. Each end is a Wi-Fi chip model; neither firmware can
 * tell that the two chips share a process. Messages (first byte):
 *   station -> access point   'S' scan
 *                             'J' mac(6) name-length(1) name key-length(1) key
 *                             'L' mac(6): leaving
 *   access point -> station   'N' up(1) security(4) wpa(4) bssid(6) name-length(1) name elements...
 *                             'A' joined, or 'R' reason(1)
 *                             'X' mac(6): that station is no longer on the network (the network went down)
 *                             'T' time(8, little-endian): the network's clock in microseconds, in place of the
 *                                 beacons that carry it on a radio, every millisecond of the access point's time
 *   both ways                 'D' an Ethernet frame
 *                             'W' from(6) to(6) contents: a wake packet for a chip that listens while its device
 *                                 is off (wake-on-wireless: the "wowl_pkt" both firmwares give their chips)
 * Messages arrive in the order sent. An end that is not being read loses what does not fit (as a radio would),
 * so a GamePad that is switched off costs nothing.
 *
 * Two carriers, the same messages on both:
 *   - inside the process (the default): the emulator's own GamePad (src/gamepad) is the station;
 *   - UDP, after air_listen_udp: the access point's end listens at that address, one datagram a message, and the
 *     station is whatever sends to it: a GamePad emulator in another process, or a bridge to a real radio with
 *     a real GamePad behind it. The emulator's own GamePad stays off. */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum { AIR_ACCESS_POINT = 0, AIR_STATION = 1 };
void air_put(int to, const uint8_t *msg, int len);   /* a message for that end */
int  air_get(int at, uint8_t *buf, int max);         /* the next message waiting at that end; 0: none */
int  air_wait(int at, int ms);                       /* waits until a message is there; 0: none came in that time */
int  air_listen_udp(const char *address, int port);  /* before anything else: puts the air on UDP; 0: could not */
int  air_external(void);                             /* 1: the station is outside this process (UDP) */
void air_clear(int at);                              /* forgets what waits at that end (the device there restarts) */
unsigned air_depth(int at);                          /* messages currently queued at that end */
uint64_t air_latest_time(void);                      /* latest 'T' clock (us) sent by the access point */
#ifdef __cplusplus
}
#endif
