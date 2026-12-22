// A uinput game controller looking like an Xbox 360 pad (so SDL has its mapping), for end-to-end runs of the
// program's host controller support on Linux without a controller (docs/Development.md).
// Build: cc -O2 -o uinput_pad tools/uinput_pad.c   (needs write access to /dev/uinput: the `input` group)
// usage: mkfifo pad.fifo; uinput_pad pad.fifo   -- then commands on the FIFO, one a line (echo "b b 1" > pad.fifo):
//   b NAME 0|1   (NAME: a b x y lb rb back start guide ls rs)
//   a NAME VALUE (NAME: lx ly rx ry -32768..32767, lt rt 0..255, hx hy the D-pad -1..1)
//   quit
// Force feedback (rumble) uploads are answered; plays are logged to stdout with their strengths.
#include <errno.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static int fd;
static struct { int strong, weak; } effects[16];

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static void emit(int type, int code, int value) {
    struct input_event ev = {0};
    ev.type = type; ev.code = code; ev.value = value;
    if (write(fd, &ev, sizeof ev) < 0) perror("write");
}

static int key(const char* n) {
    static const struct { const char* n; int c; } k[] = {
        {"a", BTN_A}, {"b", BTN_B}, {"x", BTN_X}, {"y", BTN_Y}, {"lb", BTN_TL}, {"rb", BTN_TR},
        {"back", BTN_SELECT}, {"start", BTN_START}, {"guide", BTN_MODE}, {"ls", BTN_THUMBL}, {"rs", BTN_THUMBR} };
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++) if (!strcmp(k[i].n, n)) return k[i].c;
    return -1;
}
static int axis(const char* n) {
    static const struct { const char* n; int c; } k[] = {
        {"lx", ABS_X}, {"ly", ABS_Y}, {"rx", ABS_RX}, {"ry", ABS_RY}, {"lt", ABS_Z}, {"rt", ABS_RZ}, {"hx", ABS_HAT0X}, {"hy", ABS_HAT0Y} };
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++) if (!strcmp(k[i].n, n)) return k[i].c;
    return -1;
}

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    fd = open("/dev/uinput", O_RDWR | O_NONBLOCK);
    if (fd < 0) { perror("/dev/uinput"); return 1; }
    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    int keys[] = { BTN_A, BTN_B, BTN_X, BTN_Y, BTN_TL, BTN_TR, BTN_SELECT, BTN_START, BTN_MODE, BTN_THUMBL, BTN_THUMBR };
    for (unsigned i = 0; i < sizeof keys / sizeof keys[0]; i++) ioctl(fd, UI_SET_KEYBIT, keys[i]);
    ioctl(fd, UI_SET_EVBIT, EV_ABS);
    ioctl(fd, UI_SET_EVBIT, EV_FF);
    ioctl(fd, UI_SET_FFBIT, FF_RUMBLE);
    int axes[] = { ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_Z, ABS_RZ, ABS_HAT0X, ABS_HAT0Y };
    for (unsigned i = 0; i < 8; i++) {
        struct uinput_abs_setup a = {0};
        a.code = axes[i];
        if (i < 4) { a.absinfo.minimum = -32768; a.absinfo.maximum = 32767; a.absinfo.fuzz = 16; a.absinfo.flat = 128; }
        else if (i < 6) { a.absinfo.minimum = 0; a.absinfo.maximum = 255; }
        else { a.absinfo.minimum = -1; a.absinfo.maximum = 1; }
        ioctl(fd, UI_ABS_SETUP, &a);
    }
    struct uinput_setup s = {0};
    s.id.bustype = BUS_USB; s.id.vendor = 0x045e; s.id.product = 0x028e; s.id.version = 0x0114;
    strcpy(s.name, "Microsoft X-Box 360 pad");
    s.ff_effects_max = 16;
    ioctl(fd, UI_DEV_SETUP, &s);
    if (ioctl(fd, UI_DEV_CREATE) < 0) { perror("UI_DEV_CREATE"); return 1; }
    printf("uinput pad ready\n"); fflush(stdout);
    const double t0 = now();

    int fifo = open(argv[1], O_RDWR | O_NONBLOCK);
    if (fifo < 0) { perror(argv[1]); return 1; }
    char buf[4096]; size_t have = 0;
    for (;;) {
        struct pollfd p[2] = { { fd, POLLIN, 0 }, { fifo, POLLIN, 0 } };
        poll(p, 2, 1000);
        if (p[0].revents & POLLIN) {
            struct input_event ev;
            while (read(fd, &ev, sizeof ev) == sizeof ev) {
                if (ev.type == EV_UINPUT && ev.code == UI_FF_UPLOAD) {
                    struct uinput_ff_upload up = {0};
                    up.request_id = ev.value;
                    ioctl(fd, UI_BEGIN_FF_UPLOAD, &up);
                    if (up.effect.id >= 0 && up.effect.id < 16 && up.effect.type == FF_RUMBLE) {
                        effects[up.effect.id].strong = up.effect.u.rumble.strong_magnitude;
                        effects[up.effect.id].weak = up.effect.u.rumble.weak_magnitude;
                    }
                    up.retval = 0;
                    ioctl(fd, UI_END_FF_UPLOAD, &up);
                } else if (ev.type == EV_UINPUT && ev.code == UI_FF_ERASE) {
                    struct uinput_ff_erase er = {0};
                    er.request_id = ev.value;
                    ioctl(fd, UI_BEGIN_FF_ERASE, &er);
                    er.retval = 0;
                    ioctl(fd, UI_END_FF_ERASE, &er);
                } else if (ev.type == EV_FF && ev.code < 16) {
                    printf("%.3f rumble %s strong %d weak %d\n", now() - t0, ev.value ? "play" : "stop",
                           effects[ev.code].strong, effects[ev.code].weak);
                    fflush(stdout);
                }
            }
        }
        if (p[1].revents & POLLIN) {
            ssize_t n = read(fifo, buf + have, sizeof buf - have - 1);
            if (n > 0) have += (size_t)n;
            char* nl;
            while ((nl = memchr(buf, '\n', have))) {
                *nl = 0;
                char what[8], name[16]; int v;
                if (sscanf(buf, "%7s %15s %d", what, name, &v) == 3) {
                    int c = what[0] == 'b' ? key(name) : axis(name);
                    if (c >= 0) { emit(what[0] == 'b' ? EV_KEY : EV_ABS, c, v); emit(EV_SYN, SYN_REPORT, 0); }
                    else fprintf(stderr, "unknown %s\n", name);
                } else if (!strncmp(buf, "quit", 4)) {
                    ioctl(fd, UI_DEV_DESTROY); return 0;
                }
                have -= (size_t)(nl + 1 - buf);
                memmove(buf, nl + 1, have);
            }
        }
    }
}
