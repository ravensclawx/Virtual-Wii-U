#include "remote/wii_remote.h"
#include "remote/speaker.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <utility>

namespace remote {

using console::BtAddress;
using console::BtKey;
using Bytes = std::vector<uint8_t>;

Hands& TheHands(Kind kind) { static Hands h[2]; return h[kind == Kind::Pro ? 1 : 0]; }
Feedback& TheFeedback(Kind kind) { static Feedback f[2]; return f[kind == Kind::Pro ? 1 : 0]; }

uint32_t ProButtonNamed(const std::string& n) {
    static const std::pair<const char*, uint32_t> names[] = {
        { "a", kProA }, { "b", kProB }, { "x", kProX }, { "y", kProY }, { "l", kProL }, { "r", kProR }, { "zl", kProZL }, { "zr", kProZR },
        { "plus", kProPlus }, { "minus", kProMinus }, { "home", kProHome }, { "up", kProUp }, { "down", kProDown }, { "left", kProLeft },
        { "right", kProRight }, { "l3", kProL3 }, { "r3", kProR3 },
    };
    for (const auto& p : names) if (n == p.first) return p.second;
    return 0;
}

uint32_t ButtonNamed(const std::string& n) {
    static const std::pair<const char*, uint32_t> names[] = {
        { "left", kLeft }, { "right", kRight }, { "down", kDown }, { "up", kUp }, { "plus", kPlus }, { "2", kTwo },
        { "1", kOne }, { "b", kB }, { "a", kA }, { "minus", kMinus }, { "home", kHome }, { "c", kC }, { "z", kZ },
    };
    for (const auto& p : names) if (n == p.first) return p.second;
    return 0;
}

bool CallsSleepingConsole(const std::string& dir) {
    static const struct { Kind kind; const char* file; uint8_t first; } all[] = { { Kind::Remote, "wii_remote_memory.bin", 0x21 }, { Kind::Pro, "pro_controller_memory.bin", 0x22 } };
    for (const auto& d : all) {
        Hands& h = TheHands(d.kind);
        if (!(d.kind == Kind::Pro ? h.pro.load() : (h.buttons.load() || h.pro.load()))) continue;
        bool paired = false, known = false;
        if (FILE* f = std::fopen((dir + d.file).c_str(), "rb")) { paired = std::fgetc(f) > 0; std::fclose(f); }
        if (FILE* f = std::fopen((dir + "bt_module_memory.bin").c_str(), "rb")) {
            uint8_t rec[22];
            while (std::fread(rec, 1, 22, f) == 22) known |= rec[0] == d.first && rec[1] == 0x43 && rec[2] == 0x65;
            std::fclose(f);
        }
        if (paired && known) { h.calling.store(30000); return true; }
    }
    return false;
}

namespace {
constexpr size_t kMemorySize = 0x1700;

// ---- the service record, in the service discovery protocol's data elements ----
Bytes U8(uint8_t v) { return { 0x08, v }; }
Bytes U16(uint16_t v) { return { 0x09, uint8_t(v >> 8), uint8_t(v) }; }
Bytes Uuid(uint16_t v) { return { 0x19, uint8_t(v >> 8), uint8_t(v) }; }
Bytes Bool(bool v) { return { 0x28, uint8_t(v) }; }
Bytes Text(const char* s) { Bytes b = { 0x25, uint8_t(std::strlen(s)) }; b.insert(b.end(), s, s + std::strlen(s)); return b; }
Bytes Seq(std::initializer_list<Bytes> parts) {
    Bytes all;
    for (const Bytes& p : parts) all.insert(all.end(), p.begin(), p.end());
    Bytes b = all.size() < 256 ? Bytes{ 0x35, uint8_t(all.size()) } : Bytes{ 0x36, uint8_t(all.size() >> 8), uint8_t(all.size()) };
    b.insert(b.end(), all.begin(), all.end());
    return b;
}
Bytes Wrap(const Bytes& all) { return Seq({ all }); }

// The HID report descriptor: every report as so many opaque bytes.
Bytes ReportDescriptor() {
    Bytes d = { 0x05, 0x01, 0x09, 0x05, 0xA1, 0x01 };
    static const uint8_t out[][2] = { {0x10,1},{0x11,1},{0x12,2},{0x13,1},{0x14,1},{0x15,1},{0x16,21},{0x17,6},{0x18,21},{0x19,1},{0x1A,1} };
    static const uint8_t in[][2] = { {0x20,6},{0x21,21},{0x22,4},{0x30,2},{0x31,5},{0x32,10},{0x33,17},{0x34,21},{0x35,21},{0x36,21},{0x37,21},{0x3D,21},{0x3E,21},{0x3F,21} };
    for (const auto& r : out) { const uint8_t b[] = { 0x85, r[0], 0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, r[1], 0x06, 0x00, 0xFF, 0x09, 0x01, 0x91, 0x00 }; d.insert(d.end(), b, b + sizeof b); }
    for (const auto& r : in) { const uint8_t b[] = { 0x85, r[0], 0x95, r[1], 0x09, 0x01, 0x81, 0x00 }; d.insert(d.end(), b, b + sizeof b); }
    d.push_back(0xC0);
    return d;
}

std::vector<std::pair<uint16_t, Bytes>> Record(const char* name) {
    Bytes desc = ReportDescriptor();
    Bytes descText = desc.size() < 256 ? Bytes{ 0x25, uint8_t(desc.size()) } : Bytes{ 0x26, uint8_t(desc.size() >> 8), uint8_t(desc.size()) };
    descText.insert(descText.end(), desc.begin(), desc.end());
    return {
        { 0x0000, { 0x0A, 0x00, 0x01, 0x00, 0x00 } },                                // the record's handle
        { 0x0001, Seq({ Uuid(0x1124) }) },                                           // a human interface device
        { 0x0004, Seq({ Seq({ Uuid(0x0100), U16(0x0011) }), Seq({ Uuid(0x0011) }) }) }, // L2CAP channel 0x11, HID
        { 0x0005, Seq({ Uuid(0x1002) }) },
        { 0x0006, Seq({ U16(0x656E), U16(0x006A), U16(0x0100) }) },
        { 0x0009, Seq({ Seq({ Uuid(0x1124), U16(0x0100) }) }) },
        { 0x000D, Seq({ Seq({ Seq({ Uuid(0x0100), U16(0x0013) }), Seq({ Uuid(0x0011) }) }) }) }, // and channel 0x13
        { 0x0100, Text(name) },
        { 0x0101, Text(name) },
        { 0x0102, Text("Nintendo") },
        { 0x0200, U16(0x0100) },
        { 0x0201, U16(0x0111) },
        { 0x0202, U8(0x04) },                                                        // subclass: joystick
        { 0x0203, U8(0x33) },
        { 0x0204, Bool(false) },
        { 0x0205, Bool(true) },                                                      // it reconnects by itself
        { 0x0206, Seq({ Seq({ U8(0x22), descText }) }) },
        { 0x0207, Seq({ Seq({ U16(0x0409), U16(0x0100) }) }) },
        { 0x0208, Bool(false) },
        { 0x0209, Bool(true) },
        { 0x020A, Bool(true) },
        { 0x020B, U16(0x0100) },
        { 0x020C, U16(0x0C80) },
        { 0x020D, Bool(false) },
        { 0x020E, Bool(false) },
    };
}

// The length of a data element sequence's header and its contents.
bool SeqAt(const uint8_t* p, size_t n, size_t& head, size_t& len) {
    if (n >= 2 && p[0] == 0x35) { head = 2; len = p[1]; }
    else if (n >= 3 && p[0] == 0x36) { head = 3; len = size_t(p[1]) << 8 | p[2]; }
    else return false;
    return head + len <= n;
}
} // namespace

// The Wii U Pro Controller is, on the air, a Wii Remote with another name whose buttons and sticks are in an
// "extension" that is always there: identity 00 00 A4 20 01 20 at register 0xA400FA, and eleven bytes of state in
// the reports (four sticks' axes of 12 bits around 0x800, then three bytes of buttons, a pressed one being 0).
// ASSUMPTIONS: all of that is from public descriptions of the controller, as is its battery byte; its service
// record is the remote's with the name changed.
WiiRemote::WiiRemote(Kind kind) : memory_(kMemorySize, 0), pro_(kind == Kind::Pro), tag_(pro_ ? "PRO" : "REMOTE"), hands_(TheHands(kind)), feedback_(TheFeedback(kind)) {
    feedback_.pairing.store(false);
    feedback_.linked.store(false); feedback_.rumble.store(false); feedback_.leds.store(0);
    static const uint8_t id[6] = { 0x00, 0x00, 0xA4, 0x20, 0x01, 0x20 };
    std::memcpy(&extension_[0xFA], id, 6);
    // The calibration blocks a remote leaves the factory with: the camera's (twice) and the acceleration
    // sensor's (twice): zero at 0x82, one g 0x1A above. Each ends in a sum of its bytes plus 0x55.
    static const uint8_t cam[11] = { 0xA1, 0xAA, 0x8B, 0x99, 0xAE, 0x9E, 0x78, 0x30, 0xA7, 0x74, 0xD3 };
    static const uint8_t acc[10] = { 0x82, 0x82, 0x82, 0x15, 0x9C, 0x9C, 0x9E, 0x38, 0x40, 0x3E };
    std::memcpy(&memory_[0x00], cam, 11); std::memcpy(&memory_[0x0B], cam, 11);
    std::memcpy(&memory_[0x16], acc, 10); std::memcpy(&memory_[0x20], acc, 10);
}

void WiiRemote::LoadCipher(const std::string& file) {
    cipher_.clear();
    if (FILE* f = std::fopen(file.c_str(), "rb")) {
        Bytes t(42 + 9 * 256);
        if (std::fread(t.data(), 1, t.size(), f) == t.size()) cipher_ = t;
        std::fclose(f);
    }
}

// The extension cipher, as publicly described. The console writes 16 bytes at register 0x40: ten random ones and
// a six-byte key that fits them under one of seven rows; from those come two streams of eight bytes, and a byte
// at address a goes out as (byte - ft[a % 8]) ^ sb[a % 8].
void WiiRemote::MakeKey() {
    ciphered_ = false;
    if (cipher_.empty()) return;
    const uint8_t* rows = cipher_.data();
    auto first = [&](uint8_t v) { return cipher_[42 + v]; };                              // the table for fitting the key
    auto box = [&](unsigned i, uint8_t v) { return cipher_[42 + 256u + (i % 8u) * 256u + v]; }; // the eight for the streams
    uint8_t rand[10], key[6];
    for (int i = 0; i < 10; i++) rand[9 - i] = extension_[0x40 + i];
    for (int i = 0; i < 6; i++) key[5 - i] = extension_[0x4A + i];
    auto ror = [](uint8_t a, unsigned n) { n &= 7u; return uint8_t(n ? (a >> n) | (a << (8u - n)) : a); };
    unsigned idx = 7;
    for (unsigned r = 0; r < 7 && idx == 7; r++) {
        const uint8_t* a = rows + r * 6;
        uint8_t t[10];
        for (int i = 0; i < 10; i++) t[i] = first(rand[i]);
        const uint8_t k[6] = {
            uint8_t(uint8_t(ror(a[0] ^ t[5], t[2]) - t[9]) ^ t[4]), uint8_t(uint8_t(ror(a[1] ^ t[1], t[0]) - t[5]) ^ t[7]),
            uint8_t(uint8_t(ror(a[2] ^ t[6], t[8]) - t[2]) ^ t[0]), uint8_t(uint8_t(ror(a[3] ^ t[4], t[7]) - t[3]) ^ t[2]),
            uint8_t(uint8_t(ror(a[4] ^ t[1], t[6]) - t[3]) ^ t[4]), uint8_t(uint8_t(ror(a[5] ^ t[7], t[8]) - t[5]) ^ t[9]),
        };
        if (std::memcmp(k, key, 6) == 0) idx = r;
    }
    if (idx == 7) { std::printf("[%s] the console's cipher key fits no row\n", tag_); return; }
    // Which bytes go into which stream byte: the first stream as publicly described; the second corrected against
    // the streams the console's own library computed for a key (found in its memory), which is the reference.
    const unsigned a = idx, b = idx + 1;
    ft_[0] = box(a, key[4]) ^ box(b, rand[3]); ft_[1] = box(a, key[2]) ^ box(b, rand[5]);
    ft_[2] = box(a, key[5]) ^ box(b, rand[7]); ft_[3] = box(a, key[0]) ^ box(b, rand[2]);
    ft_[4] = box(a, key[1]) ^ box(b, rand[4]); ft_[5] = box(a, key[3]) ^ box(b, rand[9]);
    ft_[6] = box(a, rand[0]) ^ box(b, rand[6]); ft_[7] = box(a, rand[1]) ^ box(b, rand[8]);
    sb_[0] = box(a, key[0]) ^ box(b, rand[1]); sb_[1] = box(a, key[5]) ^ box(b, rand[4]);
    sb_[2] = box(a, key[3]) ^ box(b, rand[0]); sb_[3] = box(a, key[2]) ^ box(b, rand[9]);
    sb_[4] = box(a, key[4]) ^ box(b, rand[7]); sb_[5] = box(a, key[1]) ^ box(b, rand[8]);
    sb_[6] = box(a, rand[3]) ^ box(b, rand[5]); sb_[7] = box(a, rand[2]) ^ box(b, rand[6]);
    ciphered_ = true;
}

void WiiRemote::Encrypt(uint8_t* d, size_t n, uint32_t address) const {
    if (!ciphered_) return;
    for (size_t i = 0; i < n; i++) d[i] = uint8_t(uint8_t(d[i] - ft_[(address + i) & 7u]) ^ sb_[(address + i) & 7u]);
}

void WiiRemote::LoadMemory(const std::string& file) {
    file_ = file;
    if (FILE* f = std::fopen(file.c_str(), "rb")) {
        uint8_t head[23];
        Bytes m(kMemorySize);
        if (std::fread(head, 1, 23, f) == 23 && std::fread(m.data(), 1, kMemorySize, f) == kMemorySize) {
            paired_ = head[0] != 0;
            std::memcpy(host_.data(), head + 1, 6);
            std::memcpy(key_.data(), head + 7, 16);
            memory_ = m;
        }
        std::fclose(f);
    }
}

void WiiRemote::Save() const {
    if (file_.empty()) return;
    if (FILE* f = std::fopen(file_.c_str(), "wb")) {
        const uint8_t p = paired_;
        std::fwrite(&p, 1, 1, f); std::fwrite(host_.data(), 1, 6, f); std::fwrite(key_.data(), 1, 16, f);
        std::fwrite(memory_.data(), 1, memory_.size(), f);
        std::fclose(f);
    }
}

// Paired with SYNC, the PIN is the console's address, in the order it goes over the air.
bool WiiRemote::AcceptPin(const BtAddress& host, const uint8_t* pin, int len) {
    return len == 6 && std::memcmp(pin, host.data(), 6) == 0;
}
void WiiRemote::StoreKey(const BtAddress& host, const BtKey& key) { paired_ = true; host_ = host; key_ = key; Save(); }
bool WiiRemote::KeyFor(const BtAddress& host, BtKey& key) const {
    if (!paired_ || host != host_) return false;
    key = key_;
    return true;
}

void WiiRemote::LinkUp(console::BtRadio& radio, const BtAddress&, bool pagedByDevice) {
    recentLinkMs_ = retryMs_ = 0;
    radio_ = &radio; byDevice_ = pagedByDevice;
    for (Channel& c : channels_) c = Channel();
    if (!pro_) Plug(hands_.extension.load());
    ciphered_ = false; extension_[0xF0] = 0; paused_ = false;
    mode_ = 0x30; continuous_ = false; cameraOn_ = false; leds_ = 0; changed_ = true; syncMs_ = 0; hands_.calling.store(0);
    feedback_.leds.store(0); feedback_.rumble.store(false); feedback_.linked.store(true);
    feedback_.pairing.store(false);
    std::printf("[%s] linked with the console (%s)\n", tag_, pagedByDevice ? "it called the console" : "the console called it");
    if (pagedByDevice) Connect(0x11);
}

void WiiRemote::LinkDown() {
    if (!pro_) { TheSpeaker().Enable(false); TheSpeaker().Mute(false); }
    if (radio_ && paired_) recentLinkMs_ = 5000;
    if (radio_) std::printf("[%s] the link is gone\n", tag_);
    radio_ = nullptr;
    feedback_.linked.store(false); feedback_.rumble.store(false); feedback_.leds.store(0);   // without the link it switches itself off
}

WiiRemote::Channel* WiiRemote::ByMine(uint16_t cid) { for (Channel& c : channels_) if (c.psm && c.mine == cid) return &c; return nullptr; }
WiiRemote::Channel* WiiRemote::ByPsm(uint16_t psm) { for (Channel& c : channels_) if (c.psm == psm) return &c; return nullptr; }

void WiiRemote::Send(uint16_t cid, const Bytes& payload) {
    if (!radio_) return;
    Bytes f = { uint8_t(payload.size()), uint8_t(payload.size() >> 8), uint8_t(cid), uint8_t(cid >> 8) };
    f.insert(f.end(), payload.begin(), payload.end());
    radio_->ToHost(*this, f);
}

void WiiRemote::Signal(uint8_t code, uint8_t id, const Bytes& body) {
    Bytes p = { code, id, uint8_t(body.size()), uint8_t(body.size() >> 8) };
    p.insert(p.end(), body.begin(), body.end());
    Send(1, p);
}

void WiiRemote::Connect(uint16_t psm) {
    for (size_t i = 0; i < 4; i++) {
        Channel& c = channels_[i];
        if (c.psm) continue;
        c = Channel(); c.psm = psm; c.mine = uint16_t(0x40 + i);
        Signal(0x02, nextId_++, { uint8_t(psm), uint8_t(psm >> 8), uint8_t(c.mine), uint8_t(c.mine >> 8) });
        return;
    }
}

void WiiRemote::Configured(Channel& c) {
    if (c.open || !c.in || !c.out) return;
    c.open = true;
    std::printf("[%s] channel 0x%02x is open\n", tag_, c.psm);
    if (c.psm == 0x11 && byDevice_ && !ByPsm(0x13)) Connect(0x13);
    if (c.psm == 0x13) changed_ = true;
}

// The L2CAP signalling channel.
void WiiRemote::Signalling(const uint8_t* p, size_t n) {
    while (n >= 4) {
        const uint8_t code = p[0], id = p[1];
        const size_t len = size_t(p[2]) | size_t(p[3]) << 8;
        if (4 + len > n) return;
        const uint8_t* b = p + 4;
        auto u16 = [&](size_t at) { return at + 2 <= len ? uint16_t(b[at] | (b[at + 1] << 8)) : uint16_t(0); };
        auto configure = [&](Channel& c) { Signal(0x04, nextId_++, { uint8_t(c.theirs), uint8_t(c.theirs >> 8), 0, 0 }); };
        switch (code) {
        case 0x02: { // connection request: psm, their channel
            const uint16_t psm = u16(0), theirs = u16(2);
            Channel* c = nullptr;
            if ((psm == 0x01 || psm == 0x11 || psm == 0x13) && !ByPsm(psm))
                for (size_t i = 0; i < 4 && !c; i++) if (!channels_[i].psm) { c = &channels_[i]; *c = Channel(); c->psm = psm; c->mine = uint16_t(0x40 + i); c->theirs = theirs; }
            if (!c) { Signal(0x03, id, { 0, 0, uint8_t(theirs), uint8_t(theirs >> 8), 2, 0, 0, 0 }); break; } // refused
            Signal(0x03, id, { uint8_t(c->mine), uint8_t(c->mine >> 8), uint8_t(theirs), uint8_t(theirs >> 8), 0, 0, 0, 0 });
            configure(*c);
            break;
        }
        case 0x03: { // connection response: their channel, mine, result
            Channel* c = ByMine(u16(2));
            if (!c) break;
            if (u16(4) == 0) { c->theirs = u16(0); configure(*c); }
            else if (u16(4) != 1) { std::printf("[%s] the console refused channel 0x%02x (%u)\n", tag_, c->psm, u16(4)); *c = Channel(); if (radio_) radio_->Drop(*this); return; }
            break;
        }
        case 0x04: { // configuration request: accepted as it is
            Channel* c = ByMine(u16(0));
            if (!c) break;
            Signal(0x05, id, { uint8_t(c->theirs), uint8_t(c->theirs >> 8), 0, 0, 0, 0 });
            c->in = true; Configured(*c);
            break;
        }
        case 0x05: { // configuration response
            Channel* c = ByMine(u16(0));
            if (c) { c->out = true; Configured(*c); }
            break;
        }
        case 0x06: { // disconnection request
            Channel* c = ByMine(u16(0));
            Signal(0x07, id, Bytes(b, b + std::min<size_t>(len, 4)));
            if (c) *c = Channel();
            break;
        }
        case 0x08: Signal(0x09, id, Bytes(b, b + len)); break;                       // echo
        case 0x0A: Signal(0x0B, id, { b[0], uint8_t(len > 1 ? b[1] : 0), 1, 0 }); break; // information: not supported
        default: break;
        }
        p += 4 + len; n -= 4 + len;
    }
}

// The service discovery server: one record.
void WiiRemote::Services(Channel& c, const uint8_t* p, size_t n) {
    if (n < 5) return;
    const uint8_t pdu = p[0];
    const uint8_t* q = p + 5;
    size_t left = n - 5, head = 0, len = 0;
    auto answer = [&](uint8_t code, const Bytes& body) {
        Bytes r = { code, p[1], p[2], uint8_t(body.size() >> 8), uint8_t(body.size()) };
        r.insert(r.end(), body.begin(), body.end());
        Send(c.theirs, r);
    };
    bool wanted = true;
    if (pdu == 0x02 || pdu == 0x06) { // the services asked for: any of the record's classes and protocols
        if (!SeqAt(q, left, head, len)) return;
        wanted = false;
        for (size_t i = head; i + 3 <= head + len; ) {
            uint16_t u = 0; size_t step = 3;
            if (q[i] == 0x19) u = uint16_t(q[i + 1] << 8 | q[i + 2]);
            else if (q[i] == 0x1A && i + 5 <= head + len) { u = uint16_t(q[i + 3] << 8 | q[i + 4]); step = 5; }
            else if (q[i] == 0x1C && i + 17 <= head + len) { u = uint16_t(q[i + 3] << 8 | q[i + 4]); step = 17; }
            else break;
            if (u == 0x1124 || u == 0x0100 || u == 0x0011 || u == 0x1002) wanted = true;
            i += step;
        }
        q += head + len; left -= head + len;
    }
    if (pdu == 0x02) { // service search: the record's handle
        if (wanted) answer(0x03, { 0, 1, 0, 1, 0x00, 0x01, 0x00, 0x00, 0 });
        else answer(0x03, { 0, 0, 0, 0, 0 });
        return;
    }
    if (pdu != 0x04 && pdu != 0x06) { answer(0x01, { 0x00, 0x03 }); return; } // invalid request
    if (pdu == 0x04) { if (left < 4) return; q += 4; left -= 4; }
    if (left < 2) return;
    const size_t most = size_t(q[0]) << 8 | q[1];
    q += 2; left -= 2;
    if (!SeqAt(q, left, head, len)) return;
    Bytes attrs;
    if (wanted) for (const auto& a : Record(DeviceName())) {
        bool in = false;
        for (size_t i = head; i < head + len; ) {
            if (q[i] == 0x09 && i + 3 <= head + len) { in |= a.first == uint16_t(q[i + 1] << 8 | q[i + 2]); i += 3; }
            else if (q[i] == 0x0A && i + 5 <= head + len) { in |= a.first >= uint16_t(q[i + 1] << 8 | q[i + 2]) && a.first <= uint16_t(q[i + 3] << 8 | q[i + 4]); i += 5; }
            else break;
        }
        if (!in) continue;
        const Bytes id = U16(a.first);
        attrs.insert(attrs.end(), id.begin(), id.end());
        attrs.insert(attrs.end(), a.second.begin(), a.second.end());
    }
    q += head + len; left -= head + len;
    Bytes all = Wrap(attrs);
    if (pdu == 0x06) all = wanted ? Wrap(all) : Bytes{ 0x35, 0x00 };
    // The answer may come in parts: the continuation state is how far the last part went.
    size_t from = 0;
    if (left >= 3 && q[0] == 2) from = size_t(q[1]) << 8 | q[2];
    if (from > all.size()) from = all.size();
    const size_t part = std::min({ all.size() - from, most ? most : size_t(1), size_t(600) });
    Bytes body = { uint8_t(part >> 8), uint8_t(part) };
    body.insert(body.end(), all.begin() + long(from), all.begin() + long(from + part));
    if (from + part < all.size()) { body.push_back(2); body.push_back(uint8_t((from + part) >> 8)); body.push_back(uint8_t(from + part)); }
    else body.push_back(0);
    answer(pdu == 0x04 ? 0x05 : 0x07, body);
}

void WiiRemote::FromHost(const Bytes& f) {
    if (f.size() < 4) return;
    const uint16_t cid = uint16_t(f[2] | (f[3] << 8));
    const uint8_t* p = f.data() + 4;
    const size_t n = f.size() - 4;
    if (cid == 1) { Signalling(p, n); return; }
    Channel* c = ByMine(cid);
    if (!c || !n) return;
    if (c->psm == 0x01) Services(*c, p, n);
    else if (c->psm == 0x13) { if (p[0] == 0xA2 && n >= 2) Output(p + 1, n - 1); }
    else if (c->psm == 0x11) {
        // The control channel: an output report may come this way too; everything set is acknowledged.
        if ((p[0] & 0xF0) == 0x50 && n >= 2) { Output(p + 1, n - 1); Send(c->theirs, { 0x00 }); }
        else if (p[0] == 0x15) { if (radio_) radio_->Drop(*this); }                  // "unplug"
        else if ((p[0] & 0xF0) == 0x70 || (p[0] & 0xF0) == 0x90) Send(c->theirs, { 0x00 });
        else Send(c->theirs, { 0x03 });                                              // not supported
    }
}

void WiiRemote::Input(const Bytes& report) {
    Channel* c = ByPsm(0x13);
    if (!c || !c->open) return;
    Bytes p = { 0xA1 };
    p.insert(p.end(), report.begin(), report.end());
    Send(c->theirs, p);
}

void WiiRemote::Buttons(Bytes& r) const {
    const uint32_t b = pro_ ? 0u : hands_.buttons.load(std::memory_order_relaxed);
    r.push_back(uint8_t(b & 0x1F)); r.push_back(uint8_t(b >> 8 & 0x9F));   // the other bits carry acceleration
}

// The Nunchuk in or out: its registers (identity at 0xFA, calibration at 0x20 and again at 0x30), and the
// status report a remote sends of itself, after which it sends no data until the console sets a mode again.
// ASSUMPTION (public descriptions): that pause, and the calibration's layout: zero g X Y Z, their low bits, one
// g X Y Z, their low bits, the stick's X maximum, minimum, centre, Y the same, then the sum of those 14 bytes plus
// 0x55 and plus 0xAA. Values: zero g 0x80, one g 0xB3, the stick from 0x20 to 0xE0 around 0x80.
void WiiRemote::Plug(Extension device) {
    port_ = device;
    std::memset(extension_, 0, sizeof extension_);
    ciphered_ = false;
    if (Classic()) {
        extension_[0xFA] = device == Extension::ClassicPro ? 1 : 0;
        extension_[0xFC] = 0xA4;
        extension_[0xFD] = 0x20;
        extension_[0xFE] = extension_[0xFF] = 1;
        // Four sticks' max/min/centre values in eight-bit units and two trigger zeroes.
        for (int i = 0; i < 12; i += 3) {
            extension_[0x20 + i] = 0xE0;
            extension_[0x21 + i] = 0x20;
            extension_[0x22 + i] = 0x80;
        }
        extension_[0x2E] = uint8_t(4 * 0x180 + 0x55);
        extension_[0x2F] = uint8_t(4 * 0x180 + 0xAA);
        std::memcpy(extension_ + 0x30, extension_ + 0x20, 16);
    } else if (device == Extension::Nunchuk) {
        static const uint8_t id[6] = { 0x00, 0x00, 0xA4, 0x20, 0x00, 0x00 };
        std::memcpy(&extension_[0xFA], id, 6);
        uint8_t cal[16] = { 0x80, 0x80, 0x80, 0x00, 0xB3, 0xB3, 0xB3, 0x00, 0xE0, 0x20, 0x80, 0xE0, 0x20, 0x80 };
        unsigned sum = 0;
        for (int i = 0; i < 14; i++) sum += cal[i];
        cal[14] = uint8_t(sum + 0x55); cal[15] = uint8_t(sum + 0xAA);
        std::memcpy(&extension_[0x20], cal, 16); std::memcpy(&extension_[0x30], cal, 16);
    }
}

// WiiBrew, Classic Controller data formats 1..3. Register reads and streaming use the same sample.
void WiiRemote::SampleClassic() {
    const auto axis = [](int v) { return 512 + std::clamp(v, -1000, 1000) * 384 / 1000; };
    const int lx = axis(hands_.lx), ly = axis(hands_.ly), rx = axis(hands_.rx), ry = axis(hands_.ry);
    const uint32_t b = hands_.pro.load();
    const auto trigger = [&](uint32_t click, int v) {
        if (b & click) return 255;
        return port_ == Extension::ClassicPro ? 0 : std::clamp(v, 0, 1000) * 255 / 1000;
    };
    const int lt = trigger(kProL, hands_.lt), rt = trigger(kProR, hands_.rt);
    uint8_t* e = extension_ + 8;
    std::memset(e, 0, 21);
    if (extension_[0xFE] == 1) {
        *e++ = uint8_t((lx >> 4) | ((rx >> 2) & 0xC0));
        *e++ = uint8_t((ly >> 4) | (rx & 0xC0));
        *e++ = uint8_t((ry >> 5) | ((rx & 32) << 2) | ((lt >> 1) & 0x60));
        *e++ = uint8_t((lt << 2 & 0xE0) | (rt >> 3));
    } else {
        for (int v : {lx, rx, ly, ry}) *e++ = uint8_t(v >> 2);
        if (extension_[0xFE] == 2)
            *e++ = uint8_t((lx & 3) | (rx & 3) << 2 | (ly & 3) << 4 | (ry & 3) << 6);
        *e++ = uint8_t(lt);
        *e++ = uint8_t(rt);
    }
    *e++ = uint8_t(~b | 1);
    // The second byte's switches run in the opposite order to the Wii U Pro Controller.
    *e = 0xFF;
    for (unsigned i = 0; i < 8; ++i) if (b & (0x100u << i)) *e &= uint8_t(~(0x80u >> i));
}

// A number that changes when what the sensors and the sticks report changes.
uint32_t WiiRemote::Moved() const {
    const Hands& h = hands_;
    uint32_t v = uint32_t(h.lx.load() * 31 + h.ly.load() * 17 + h.rx.load() * 7 + h.ry.load());
    if (!pro_) for (const auto* a : { &h.ax, &h.ay, &h.az, &h.nx, &h.ny, &h.nax, &h.nay, &h.naz }) v = v * 131u + uint32_t(a->load(std::memory_order_relaxed));
    if (Classic()) v = ((v * 131u + h.pro.load()) * 131u + uint32_t(h.lt.load())) * 131u + uint32_t(h.rt.load());
    return v;
}

// An output report: p[0] is its number.
void WiiRemote::Output(const uint8_t* p, size_t n) {
    uint8_t d[22] = {};
    std::memcpy(d, p + 1, std::min<size_t>(n - 1, sizeof d));
    auto ack = [&](uint8_t error) { Bytes r = { 0x22 }; Buttons(r); r.push_back(p[0]); r.push_back(error); Input(r); };
    // The rumble motor: bit 0 of the first byte of every output report, as is publicly known of the remote.
    if (p[0] >= 0x10 && p[0] <= 0x1A) feedback_.rumble.store((d[0] & 0x01) != 0);
    switch (p[0]) {
    case 0x11: leds_ = d[0] >> 4; feedback_.leds.store(leds_); break;
    case 0x12:
        if (mode_ != d[1]) std::printf("[%s] the console asks for reports of kind 0x%02x\n", tag_, d[1]);
        continuous_ = (d[0] & 0x04) != 0; mode_ = d[1]; secondHalf_ = false; changed_ = true; paused_ = false;
        break;
    case 0x14: if (!pro_) TheSpeaker().Enable((d[0] & 0x04) != 0); break;
    case 0x19: if (!pro_) TheSpeaker().Mute((d[0] & 0x04) != 0); break;
    case 0x18: if (!pro_) TheSpeaker().Data(d + 1, std::min<size_t>({ size_t(d[0] >> 3), 20, n - 2 })); return; // never acknowledged
    case 0x13: case 0x1A: cameraOn_ = (d[0] & 0x04) != 0; break;
    case 0x15: { Bytes r = { 0x20 }; Buttons(r); r.insert(r.end(), { uint8_t(leds_ << 4 | (cameraOn_ ? 8 : 0) | (!pro_ && TheSpeaker().Enabled() ? 4 : 0) | (pro_ || port_ != Extension::None ? 2 : 0)), 0, 0, 0xA0 }); Input(r); return; }
    case 0x16: { // write: space, address, size, 16 bytes
        const uint32_t addr = uint32_t(d[1]) << 16 | uint32_t(d[2]) << 8 | d[3];
        const size_t size = std::min<size_t>(d[4], 16);
        if (d[0] & 0x04) { // the registers: the camera's, and the Pro Controller's extension
            const uint32_t page = addr >> 16 & 0xFE;
            if (page == 0xA4 && (pro_ || port_ != Extension::None)) {
                for (size_t i = 0; i < size; i++) if ((addr & 0xFF) + i < 0xFA) extension_[(addr & 0xFF) + i] = d[5 + i];
                // 0x55 at 0xF0 switches the cipher off; 0xAA there and then 16 bytes at 0x40 switch it on with a key.
                if ((addr & 0xFF) == 0xF0) ciphered_ = false;
                if (Classic() && (addr & 0xFF) == 0xFE && size && d[5] >= 1 && d[5] <= 3) extension_[0xFE] = d[5];
                if (extension_[0xF0] == 0xAA && (addr & 0xFF) <= 0x4F && (addr & 0xFF) + size > 0x4F) MakeKey();
            }
            else if (page == 0xA2 && !pro_) { for (size_t i = 0; i < size; i++) TheSpeaker().Write((addr & 0xFF) + uint32_t(i), d[5 + i]); }
            else if (page != 0xB0) { ack(7); return; }
            else for (size_t i = 0; i < size; i++) if ((addr & 0xFF) + i < sizeof camera_) camera_[(addr & 0xFF) + i] = d[5 + i];
        } else {
            if (addr + size > memory_.size()) { ack(8); return; }
            std::memcpy(&memory_[addr], d + 5, size);
            Save();
        }
        ack(0);
        return;
    }
    case 0x17: { // read: space, address, size
        uint32_t addr = uint32_t(d[1]) << 16 | uint32_t(d[2]) << 8 | d[3];
        size_t size = size_t(d[4]) << 8 | d[5];
        const bool regs = (d[0] & 0x04) != 0;
        uint8_t error = 0;
        const bool ext = regs && (addr >> 16 & 0xFE) == 0xA4 && (pro_ || port_ != Extension::None);
        const bool speaker = regs && (addr >> 16 & 0xFE) == 0xA2 && !pro_;
        if (regs && !ext && !speaker && (addr >> 16 & 0xFE) != 0xB0) error = 7;                 // nothing answers there
        else if (!regs && addr + size > memory_.size()) error = 8;
        if (error) { Bytes r = { 0x21 }; Buttons(r); r.insert(r.end(), { uint8_t(0xF0 | error), uint8_t(addr >> 8), uint8_t(addr) }); r.resize(22, 0); Input(r); return; }
        if (ext && Classic()) SampleClassic();
        while (size) {
            const size_t part = std::min<size_t>(size, 16);
            Bytes r = { 0x21 }; Buttons(r);
            r.insert(r.end(), { uint8_t((part - 1) << 4), uint8_t(addr >> 8), uint8_t(addr) });
            for (size_t i = 0; i < part; i++) r.push_back(ext ? extension_[(addr + i) & 0xFF] : speaker ? TheSpeaker().Read((addr & 0xFF) + uint32_t(i)) : regs ? ((addr & 0xFF) + i < sizeof camera_ ? camera_[(addr & 0xFF) + i] : 0) : memory_[addr + i]);
            if (ext) Encrypt(&r[6], part, addr & 0xFFFFu);
            r.resize(22, 0);
            Input(r);
            addr += uint32_t(part); size -= part;
        }
        return;
    }
    default: break; // 0x10 is the rumble bit alone
    }
    if (d[0] & 0x02) ack(0);
}

void WiiRemote::DataReport() {
    Bytes r = { mode_ };
    const bool noButtons = mode_ == 0x3D;
    if (!noButtons) Buttons(r);
    // The acceleration sensor: ten bits an axis, the top eight in their bytes, the lowest two of X in bits 5-6 of
    // the first button byte, bit 1 of Y and of Z in bits 5 and 6 of the second. The scale is the remote's own
    // calibration block (at 0x16 of its memory): zero 0x209, one g 0x6A (X), 0x69 (Y), 0x6F (Z) above.
    auto accel = [&] {
        if (noButtons) return;
        const int g[3] = { hands_.ax.load(), hands_.ay.load(), hands_.az.load() }, one[3] = { 0x6A, 0x69, 0x6F };
        int v[3];
        for (int i = 0; i < 3; i++) v[i] = std::clamp(0x209 + g[i] * one[i] / 1000, 0, 0x3FF);
        if (pro_) { v[0] = v[1] = 0x208; v[2] = 0x278; }
        if (mode_ == 0x3E || mode_ == 0x3F) {
            const int z = v[2] >> (mode_ == 0x3E ? 6 : 2);
            r[1] |= uint8_t((z & 3) << 5);
            r[2] |= uint8_t((z & 12) << 3);
            r.push_back(uint8_t(v[mode_ & 1] >> 2));
            return;
        }
        r[1] |= uint8_t((v[0] & 3) << 5); r[2] |= uint8_t((v[1] & 2) << 4 | (v[2] & 2) << 5);
        r.insert(r.end(), { uint8_t(v[0] >> 2), uint8_t(v[1] >> 2), uint8_t(v[2] >> 2) });
    };
    // The camera: the Sensor Bar's two lights, 200 of its 1024 points apart, placed by where the remote points.
    // Pointed at the television it sees the television's Sensor Bar (taken as always lit); pointed at the
    // GamePad it sees the GamePad's own lights, and only while the GamePad has them on.
    // ASSUMPTION: the GamePad's lights fall in the camera's picture as the television's bar does for the same
    // place on the screen (the same spacing, the same offset), though the GamePad's are nearer, closer together
    // and above a smaller screen. Not measured against any software that places a pointer by them.
    int x[2] = { -1, -1 }, y = -1;
    const int px = hands_.pointX.load(std::memory_order_relaxed), py = hands_.pointY.load(std::memory_order_relaxed);
    const bool lit = !hands_.atGamePad.load(std::memory_order_relaxed) || hands_.gamePadLights.load(std::memory_order_relaxed);
    if (cameraOn_ && lit && px >= 0 && py >= 0) {
        // Where the lights fall in the camera's picture for a pointer at (px, py) of the screen: measured
        // against the Wii U Menu's pointer (its library places the pointer from the lights; this is the inverse,
        // found by trial, for a Sensor Bar above the screen).
        // The Wii output has a different pointer gain in each axis.
        // Fit both from quarter-screen targets with the same bar spacing.
        const bool wii = hands_.wiiTv.load(std::memory_order_relaxed) && !hands_.atGamePad.load();
        const int ex = 475 + (std::min(px,1000) - 500) * (wii ? 570 : 456) / 1000;
        const int ey = (wii ? 662 : 667) + (std::min(py,1000) - 500) * (wii ? 436 : 611) / 1000;
        const int cx = 1023 - ex * 1023 / 1000;
        y = std::clamp(ey * 767 / 1000, 0, 767);
        x[0] = cx - 100; x[1] = cx + 100;
        for (int& v : x) if (v < 0 || v > 1023) v = -1;
    }
    auto camera = [&](bool wide) {
        if (wide) {
            for (int i = 0; i < 4; i++) {
                if (i < 2 && x[i] >= 0) r.insert(r.end(), { uint8_t(x[i]), uint8_t(y), uint8_t((y >> 8) << 6 | (x[i] >> 8) << 4 | 5) });
                else r.insert(r.end(), { 0xFF, 0xFF, 0xFF });
            }
        } else {
            const int a = x[0] >= 0 ? x[0] : 0x3FF, ay = x[0] >= 0 ? y : 0x3FF, b = x[1] >= 0 ? x[1] : 0x3FF, by = x[1] >= 0 ? y : 0x3FF;
            r.insert(r.end(), { uint8_t(a), uint8_t(ay), uint8_t((ay >> 8) << 6 | (a >> 8) << 4 | (by >> 8) << 2 | (b >> 8)), uint8_t(b), uint8_t(by) });
            r.insert(r.end(), { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF });
        }
    };
    auto extension = [&](size_t n) {
        Bytes e(n, pro_ || port_ != Extension::None ? 0x00 : 0xFF);                                // a remote: nothing plugged in
        if (Classic()) {
            SampleClassic();
            std::memcpy(e.data(), extension_ + 8, n);
        } else if (port_ == Extension::Nunchuk && n >= 6) {
            // Stick X, Y; acceleration X, Y, Z (top eight of ten bits); then Z and C (0: pressed) and the low bits.
            const int sx = std::clamp(0x80 + hands_.nx.load() * 0x60 / 1000, 0, 255), sy = std::clamp(0x80 + hands_.ny.load() * 0x60 / 1000, 0, 255);
            int a[3] = { hands_.nax.load(), hands_.nay.load(), hands_.naz.load() };
            for (int& v : a) v = std::clamp(0x200 + v * 0xCC / 1000, 0, 0x3FF);
            const uint32_t b = hands_.buttons.load();
            e[0] = uint8_t(sx); e[1] = uint8_t(sy); e[2] = uint8_t(a[0] >> 2); e[3] = uint8_t(a[1] >> 2); e[4] = uint8_t(a[2] >> 2);
            e[5] = uint8_t(((b & kZ) ? 0 : 1) | ((b & kC) ? 0 : 2) | (a[0] & 3) << 2 | (a[1] & 3) << 4 | (a[2] & 3) << 6);
        }
        if (pro_ && n >= 11) {
            const int axes[4] = { hands_.lx.load(), hands_.rx.load(), hands_.ly.load(), hands_.ry.load() };
            for (int i = 0; i < 4; i++) { const int v = std::clamp(0x800 + axes[i] * 0x460 / 1000, 0, 0xFFF); e[size_t(i) * 2] = uint8_t(v); e[size_t(i) * 2 + 1] = uint8_t(v >> 8); }
            const uint32_t b = ~hands_.pro.load();
            e[8] = uint8_t(b) | 0x01; e[9] = uint8_t(b >> 8);
            e[10] = uint8_t((b >> 16 & 0x03) | 0x0C | 4 << 4);                       // not charging, no cable, battery full
        }
        if (pro_ || port_ != Extension::None) Encrypt(e.data(), e.size(), 0);
        r.insert(r.end(), e.begin(), e.end());
    };
    switch (mode_) {
    case 0x31: accel(); break;
    case 0x32: extension(8); break;
    case 0x33: accel(); camera(true); break;
    case 0x34: extension(19); break;
    case 0x35: accel(); extension(16); break;
    case 0x36: camera(false); extension(9); break;
    case 0x37: accel(); camera(false); extension(6); break;
    case 0x3D: extension(21); break;
    case 0x3E: case 0x3F:
        accel();
        for (int i = mode_ == 0x3E ? 0 : 2, end = i + 2; i < end; ++i) {
            if (i >= 2 || x[i] < 0) {
                r.insert(r.end(), 9, 0xFF);
                continue;
            }
            // ASSUMPTION: a fixed five-pixel radius and brightness for both sensor bar spots.
            r.insert(r.end(), {uint8_t(x[i]), uint8_t(y), uint8_t((y >> 8) << 6 | (x[i] >> 8) << 4 | 5),
                uint8_t(std::max(x[i] - 5, 0) >> 3), uint8_t(std::max(y - 5, 0) >> 3),
                uint8_t(std::min(x[i] + 5, 1023) >> 3), uint8_t(std::min(y + 5, 767) >> 3), 0, 0x80});
        }
        mode_ ^= 1;
        secondHalf_ = !secondHalf_;
        if (secondHalf_) changed_ = true; // even in non-continuous mode send the rest of the sample
        break;
    default: r[0] = 0x30; break;
    }
    Input(r);
}

void WiiRemote::RadioRestarted() {
    // A session that was active immediately before the radio went away
    // may page its paired host again. No synthetic button, sync or link.
    if (paired_ && (recentLinkMs_ || radio_) && !syncMs_) retryMs_ = 5000;
    recentLinkMs_ = 0;
}

void WiiRemote::Millisecond(console::BtRadio& radio) {
    Hands& h = hands_;
    if (recentLinkMs_) --recentLinkMs_;
    if (h.sync.load(std::memory_order_relaxed) > 0) {
        h.sync.fetch_sub(1);
        if (!radio_) {
            recentLinkMs_ = retryMs_ = 0;
            syncMs_ = 20000;
            feedback_.pairing.store(true);
            std::printf("[%s] SYNC pressed: looking for a console for 20 s\n", tag_);
        }
    }
    if (syncMs_ && !--syncMs_) feedback_.pairing.store(false);
    const uint32_t buttons = pro_ ? h.pro.load(std::memory_order_relaxed) : h.buttons.load(std::memory_order_relaxed);
    const uint32_t sticks = Moved();
    if (!radio_) {
        // Off. A button switches it on and it calls its console, for a few seconds.
        // (How long a real one goes on calling is not known: 30 s here, so that a console it has woken finds it.)
        const uint32_t wake = buttons | h.pro.load();
        if (wake && !sentButtons_ && paired_ && !syncMs_) { h.calling.store(30000); std::printf("[%s] a button is pressed: calling the console\n", tag_); }
        sentButtons_ = wake;
        const int left = h.calling.load();
        if (retryMs_) {
            const bool page = (retryMs_ % 100) == 0;
            --retryMs_;
            if (page && !left && !syncMs_ && paired_) radio.Page(*this);
        }
        if (left > 0 && paired_) { h.calling.store(left - 1); if (left % 100 == 0) radio.Page(*this); }
        return;
    }
    // (What is compared is what the camera can see: a pointer at the GamePad with its lights off is no pointer.)
    const bool lit = !h.atGamePad.load(std::memory_order_relaxed) || h.gamePadLights.load(std::memory_order_relaxed);
    const int px = lit ? h.pointX.load(std::memory_order_relaxed) : -1, py = lit ? h.pointY.load(std::memory_order_relaxed) : -1;
    if (buttons != sentButtons_ || px != sentX_ || py != sentY_ || sticks != sentSticks_) changed_ = true;
    const Extension requested = h.extension.load();
    if (!pro_ && requested != port_) {
        // Report removal before insertion so the console reads the new identity and calibration.
        Plug(port_ == Extension::None ? requested : Extension::None);
        if (port_ != Extension::None && cipher_.empty()) std::printf("[%s] (without system/console/extension_cipher.bin it reads wrongly if the console switches the cipher on)\n", tag_);
        Bytes r = { 0x20 }; Buttons(r);
        r.insert(r.end(), { uint8_t(leds_ << 4 | (cameraOn_ ? 8 : 0) | (TheSpeaker().Enabled() ? 4 : 0) | (port_ != Extension::None ? 2 : 0)), 0, 0, 0xA0 });
        Input(r);
        paused_ = true;
    }
    if (reportMs_) reportMs_--;
    if (reportMs_ == 0 && !paused_ && (changed_ || continuous_)) {
        Channel* c = ByPsm(0x13);
        if (c && c->open) { sentButtons_ = buttons; sentX_ = px; sentY_ = py; sentSticks_ = sticks; changed_ = false; reportMs_ = 10; DataReport(); }
    }
}

} // namespace remote
