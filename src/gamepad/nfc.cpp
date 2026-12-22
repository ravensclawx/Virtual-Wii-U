// See nfc.h.
#include "debug/switches.h"
#include "gamepad/nfc.h"
#include "host/storage/atomic_file.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace gamepad {

std::shared_ptr<TagImage> TagImage::Load(const char* path, std::string& error) {
    auto image = std::make_shared<TagImage>();
    auto& tag = image->pages;
    if (!strcmp(path, "blank") || !strcmp(path, "test")) {
        static const uint8_t head[16] = { 0x04, 0x11, 0x22, 0xbf, 0x33, 0x44, 0x55, 0x66, 0x44, 0x48, 0x00, 0x00, 0xe1, 0x10, 0x3e, 0x00 };
        memcpy(tag, head, 16); tag[0x208 + 3] = 0xbd; tag[0x20c + 3] = 0xff;   /* lock bytes; no page is protected */
        if (path[0] == 't') {            /* "test": the capability bytes the firmware's amiibo check wants (it reports "CC mismatch"
                                            for the blank tag's), pages 4 and up protected, no content: for exercising the read path */
            static const uint8_t cc[4] = { 0xf1, 0x10, 0xff, 0xee }; memcpy(tag + 12, cc, 4);
            tag[0x20c + 3] = 0x04; tag[536] = tag[537] = 0x80;
        }
        return image;
    }

    namespace fs = std::filesystem;
    image->overlay = std::string(path) + ".written";
    std::error_code ec;
    const bool saved = fs::exists(host::Utf8Path(image->overlay), ec);
    std::ifstream in(host::Utf8Path(saved ? image->overlay : path), std::ios::binary | std::ios::ate);
    if (ec || !in) {
        error = "The amiibo file could not be opened. Check that it is still available and readable.";
        return {};
    }
    const auto size = in.tellg();
    if (saved ? size != 540 : (size < 520 || size > 540 || size % 4 != 0)) {
        error = saved ? "The .written file is incomplete. Move it aside to use the original dump."
                      : "Choose a raw NTAG215 dump with 520 to 540 bytes in complete four-byte pages.";
        return {};
    }
    if (!in.seekg(0).read(reinterpret_cast<char*>(tag), size)) {
        error = "The amiibo file could not be read completely.";
        return {};
    }
    return image;
}

struct Nfc::Impl {
    Services& soc;
    explicit Impl(Services& soc) : soc(soc) {}

    int lg = -1;                     /* pad.nfc: every message */
    uint8_t tx[1024] = {}; int ntx = 0;
    int rd_pos = -1;                      /* in a read transfer: bytes given so far (-1: not a read) */

#define QN 16
    struct Message { uint8_t d[300]; int n; };
    Message q[QN] = {}; int qh = 0, qt = 0;
    void Say(const char *dir, const uint8_t *d, int n) {
        if (!lg) return;
        fprintf(stderr, "[nfc] t=%.3f %s", soc.Now() / 108e6, dir);
        for (int i = 0; i < n && i < 80; i++) fprintf(stderr, " %02x", d[i]);
        fprintf(stderr, "\n");
    }
    void Put(const uint8_t *d, int n) {
        if ((qt + 1) % QN == qh || n > (int)sizeof q[0].d) return;
        memcpy(q[qt].d, d, n); q[qt].n = n; qt = (qt + 1) % QN;
        Say("chip:", d, n);
    }
    bool InterruptLow() const { return qh != qt; }

    /* An NCI answer: type byte, then header (message type and group, operation, length), then the payload. */
    void Nci(uint8_t b0, uint8_t oid, const uint8_t *p, int n) {
        uint8_t m[300] = { 0x10, b0, oid, (uint8_t)n };
        if (n) memcpy(m + 4, p, n);
        Put(m, n + 4);
    }
    bool tag_on = false, discovering = false, active = false;
    void Command(const uint8_t *m, int n) {
        Say("firmware:", m, n);
        if (n >= 4 && m[0] == 0x10 && (m[1] & 0xe0) == 0x00) { Data(m + 4, n - 4 < m[3] ? n - 4 : m[3]); return; }
        if (n >= 4 && m[0] == 0x01) {       /* a vendor command in HCI form (opcode low, high, length): "command complete", status 0 */
            const uint8_t e[] = { 0x04, 0x0e, 0x04, 0x01, m[1], m[2], 0x00 };
            Put(e, sizeof e); return;
        }
        if (n < 4 || m[0] != 0x10 || (m[1] & 0xe0) != 0x20) return;      /* only NCI commands are answered */
        const uint8_t gid = m[1] & 0x0f, oid = m[2] & 0x3f, rsp = 0x40 | gid;
        static const uint8_t ok[1] = { 0 };
        if (gid == 0 && oid == 0) { const uint8_t r[] = { 0x00, 0x10, 0x01 }; Nci(rsp, oid, r, sizeof r); return; }        /* reset: status, version 1.0, configuration reset */
        if (gid == 0 && oid == 1) {                                        /* init */
            const uint8_t r[] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x01, 0x02, 0x01, 0x00, 0x00, 0xff, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00 };
            Nci(rsp, oid, r, sizeof r); return;
        }
        if (gid == 0 && oid == 2) { const uint8_t r[] = { 0x00, 0x00 }; Nci(rsp, oid, r, sizeof r); return; }              /* set configuration: status, no bad parameters */
        if (gid == 1 && oid == 3) { Nci(rsp, oid, ok, 1); discovering = true; active = false; if (tag_on) Activate(); return; }   /* discovery starts */
        if (gid == 1 && oid == 6) {                                        /* deactivate: answer, then the notification (type, reason 0) */
            const uint8_t t = n > 4 ? m[4] : 0, ntf[] = { t, 0x00 };
            Nci(rsp, oid, ok, 1);
            if (active || discovering) Nci(0x61, 0x06, ntf, sizeof ntf);
            active = false; discovering = t == 3;                          /* type 3: back to discovery */
            if (discovering && tag_on) Activate();
            return;
        }
        Nci(rsp, oid, ok, 1);                                              /* everything else: status OK (to be refined) */
    }

    /* ---- a Type 2 tag in front of the reader (NTAG215 layout: 135 pages of 4 bytes), from a dump file ----
       ASSUMPTIONS, from the NCI and tag conventions and not from this firmware's code: the activation
       notification's fields, one credit per data packet, a status byte after data from the tag, the tag's answers
       (READ 16 bytes, FAST_READ, GET_VERSION, PWD_AUTH answering the two PACK bytes, WRITE answering 0x0a).
       Each stays only if the firmware is seen to accept it. */
    std::shared_ptr<TagImage> image;
    void Activate(void) {
        const auto& tag = image->pages;
        uint8_t p[40]; int n = 0;
        p[n++] = 0x01; p[n++] = 0x01; p[n++] = 0x02; p[n++] = 0x00;      /* discovery id, frame interface, Type 2, NFC-A poll */
        p[n++] = 0xff; p[n++] = 0x01;                                    /* largest data payload, one credit */
        p[n++] = 12;                                                     /* NFC-A parameters: */
        p[n++] = 0x44; p[n++] = 0x00;                                    /*   SENS_RES */
        p[n++] = 7; memcpy(p + n, tag, 3); n += 3; memcpy(p + n, tag + 4, 4); n += 4;   /*   the 7-byte identifier */
        p[n++] = 1; p[n++] = 0x00;                                       /*   SEL_RES */
        p[n++] = 0x00; p[n++] = 0x00; p[n++] = 0x00; p[n++] = 0x00;      /* data exchange: NFC-A, 106 kbit/s both ways; no activation parameters */
        Nci(0x61, 0x05, p, n);
        discovering = false; active = true;
    }
    void Tag(std::shared_ptr<TagImage> next) {
        image = std::move(next);
        tag_on = bool(image);
        if (!tag_on) {
            if (lg > 0) fprintf(stderr, "[nfc] tag taken away\n");
            return;
        }
        if (lg < 0) lg = debug::Value("pad.nfc") != NULL;
        if (lg) fprintf(stderr, "[nfc] tag on the reader\n");
        if (discovering) Activate();
    }
    void Data(const uint8_t *d, int n) {          /* a data packet for the tag: d = the tag command */
        static const uint8_t credit[] = { 0x01, 0x00, 0x01 };
        uint8_t r[300] = { 0x10, 0x00, 0x00, 0 }; int k = -1;
        Nci(0x60, 0x06, credit, sizeof credit);
        if (!active || !tag_on || n < 1) { const uint8_t e[] = { 0xb2, 0x00 }; Nci(0x60, 0x08, e, sizeof e); return; }   /* nothing answers: timeout */
        auto& tag = image->pages;
        uint8_t *o = r + 4;
        switch (d[0]) {
        case 0x30: if (n >= 2) { for (k = 0; k < 16; k++) o[k] = tag[((unsigned)d[1] * 4 + k) % sizeof tag]; } break;
        case 0x3a: if (n >= 3 && d[2] >= d[1] && d[2] < 135) { k = (d[2] - d[1] + 1) * 4; if (k > 240) k = 240; memcpy(o, tag + d[1] * 4, k); } break;
        case 0x60: { static const uint8_t v[] = { 0x00, 0x04, 0x04, 0x02, 0x01, 0x00, 0x11, 0x03 }; memcpy(o, v, k = sizeof v); break; }
        case 0x1b: o[0] = tag[536] | tag[537] ? tag[536] : 0x80; o[1] = tag[536] | tag[537] ? tag[537] : 0x80; k = 2; break;
        case 0x3c: memset(o, 0, k = 32); break;
        case 0xa2:
            if (n == 6 && d[1] >= 2 && d[1] < 135) {
                auto* page = tag + d[1] * 4;
                uint8_t old[4];
                memcpy(old, page, 4);
                memcpy(page, d + 2, 4);
                if (!image->overlay.empty() && !host::WriteAtomic(image->overlay, [&](std::ofstream& out) {
                    out.write(reinterpret_cast<const char*>(tag), sizeof tag);
                })) {
                    memcpy(page, old, 4);
                    std::fprintf(stderr, "[nfc] Failed to save the tag. Previous page retained.\n");
                    break;
                }
                o[0] = 0x0a;
                k = 1;
            }
            break;
        case 0x50: return;                                /* halt: no answer */
        }
        if (k < 0) { const uint8_t e[] = { 0xb2, 0x00 }; Nci(0x60, 0x08, e, sizeof e); return; }
        o[k++] = 0x00;                                    /* status after the tag's bytes */
        r[3] = (uint8_t)k; Put(r, k + 4);
    }

    void ChipSelect(bool selected) {
        if (lg < 0) lg = debug::Value("pad.nfc") != NULL;
        if (selected) { ntx = 0; rd_pos = -1; return; }
        if (ntx >= 4 && ntx <= int(sizeof tx) && tx[0] == 0x01) {
            int n = tx[2] << 8 | tx[3];
            if (n > ntx - 4) n = ntx - 4;
            Command(tx + 4, n);
        }
        if (rd_pos >= 2 && qh != qt && rd_pos >= 2 + q[qh].n) qh = (qh + 1) % QN;   /* the message was read whole */
    }
    void Send(uint8_t b) { if (ntx < (int)sizeof tx) tx[ntx] = b; ntx++; if (ntx == 2 && tx[0] == 0x02) rd_pos = 0; }
    uint8_t Receive(void) {
        if (rd_pos < 0) return 0;
        const int n = qh != qt ? q[qh].n : 0, i = rd_pos++;
        if (i == 0) return (uint8_t)(n >> 8);
        if (i == 1) return (uint8_t)n;
        return i - 2 < n ? q[qh].d[i - 2] : 0;
    }
};

Nfc::Nfc(Services& soc) : impl_(new Impl(soc)) {}
Nfc::~Nfc() = default;
void Nfc::Select(bool active) { impl_->ChipSelect(active); }
void Nfc::Send(uint8_t byte) { impl_->Send(byte); }
uint8_t Nfc::Receive() { return impl_->Receive(); }
bool Nfc::InterruptLow() const { return impl_->InterruptLow(); }
void Nfc::Tag(std::shared_ptr<TagImage> image) { impl_->Tag(std::move(image)); }

} // namespace gamepad
