#include "console/bluetooth.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace console {

BtModule::BtModule() {
    // Device: wireless controller / RF controller / Bluetooth programming interface.
    device_ = { 18, 1, 0x00, 0x02, 0xE0, 0x01, 0x01, 64, 0x7E, 0x05, 0x05, 0x03, 0x00, 0x01, 0, 0, 0, 1 };
    // Interface 0: HCI events (interrupt IN), ACL data (bulk IN / OUT). Interface 1: voice, unused here.
    config_ = {
        9, 2, 0, 0, 2, 1, 0, 0xE0, 50,
        9, 4, 0, 0, 3, 0xE0, 0x01, 0x01, 0,
        7, 5, 0x81, 0x03, 16, 0, 1,
        7, 5, 0x82, 0x02, 64, 0, 0,
        7, 5, 0x02, 0x02, 64, 0, 0,
        9, 4, 1, 0, 2, 0xE0, 0x01, 0x01, 0,
        7, 5, 0x83, 0x01, 0, 0, 1,
        7, 5, 0x03, 0x01, 0, 0, 1,
    };
    config_[2] = uint8_t(config_.size());
    config_[3] = uint8_t(config_.size() >> 8);
    std::memcpy(name_, "Wii U", 6);
}

void BtModule::Complete(uint16_t opcode, const std::vector<uint8_t>& ret) {
    std::vector<uint8_t> e = { 0x0E, uint8_t(3 + ret.size()), 1, uint8_t(opcode), uint8_t(opcode >> 8) };
    e.insert(e.end(), ret.begin(), ret.end());
    events_.push_back(std::move(e));
}

void BtModule::Status(uint16_t opcode, uint8_t status) {
    events_.push_back({ 0x0F, 4, status, 1, uint8_t(opcode), uint8_t(opcode >> 8) });
}

void BtModule::Event(uint8_t code, std::vector<uint8_t> body) {
    std::vector<uint8_t> e = { code, uint8_t(body.size()) };
    e.insert(e.end(), body.begin(), body.end());
    events_.push_back(std::move(e));
}

void BtModule::LoadMemory(const std::string& file) {
    memoryFile_ = file;
    stored_.clear();
    if (FILE* f = std::fopen(file.c_str(), "rb")) {
        Stored s;
        while (stored_.size() < 16 && std::fread(s.address.data(), 1, 6, f) == 6 && std::fread(s.key.data(), 1, 16, f) == 16) stored_.push_back(s);
        std::fclose(f);
    }
}

void BtModule::SaveMemory() const {
    if (memoryFile_.empty()) return;
    if (FILE* f = std::fopen(memoryFile_.c_str(), "wb")) {
        for (const Stored& s : stored_) { std::fwrite(s.address.data(), 1, 6, f); std::fwrite(s.key.data(), 1, 16, f); }
        std::fclose(f);
    }
}

void BtModule::Reset() {
    for (Link& l : links_) if (l.up && l.peer) l.peer->LinkDown();
    links_.clear();
    events_.clear();
    aclIn_.clear();
    inquiryMs_ = 0;
    scanEnable_ = 0;
}

BtPeer* BtModule::PeerAt(const uint8_t* a) const {
    for (BtPeer* p : peers_) if (std::memcmp(p->Address().data(), a, 6) == 0) return p;
    return nullptr;
}
BtModule::Link* BtModule::LinkOf(const BtPeer* peer) {
    for (Link& l : links_) if (l.peer == peer) return &l;
    return nullptr;
}
BtModule::Link* BtModule::LinkAt(const uint8_t* a) { BtPeer* p = PeerAt(a); return p ? LinkOf(p) : nullptr; }
BtModule::Link* BtModule::LinkBy(uint16_t handle) {
    for (Link& l : links_) if (l.up && l.handle == handle) return &l;
    return nullptr;
}

void BtModule::Up(Link& link, bool pagedByDevice) {
    link.up = true; link.asked = false;
    const BtAddress a = link.peer->Address();
    Event(0x03, { 0, uint8_t(link.handle), uint8_t(link.handle >> 8), a[0], a[1], a[2], a[3], a[4], a[5], 1, 0 }); // connection complete: ACL, not encrypted
    link.peer->LinkUp(*this, address_, pagedByDevice);
}

void BtModule::Down(Link& link, uint8_t reason) {
    const bool up = link.up;
    const uint16_t h = link.handle;
    BtPeer* peer = link.peer;
    for (size_t i = 0; i < links_.size(); i++) if (&links_[i] == &link) { links_.erase(links_.begin() + long(i)); break; }
    if (up) {
        Event(0x05, { 0, uint8_t(h), uint8_t(h >> 8), reason });
        peer->LinkDown();
    }
}

bool BtModule::Page(BtPeer& peer) {
    if (standalone_) {
        const BtAddress a = peer.Address();
        // The request is made once; the module is reset before it is used again.
        for (const Stored& s : stored_) if (s.address == a && !asked_) { asked_ = true; if (wake) wake(); }
        return false;
    }
    if (!(scanEnable_ & 2u) || LinkOf(&peer)) return false;
    Link l; l.peer = &peer; l.asked = true;
    uint16_t h = 0x0B;
    for (bool used = true; used; ) { used = false; for (Link& o : links_) if (o.handle == h) { used = true; h++; } }
    l.handle = h;
    links_.push_back(l);
    const BtAddress a = peer.Address();
    const auto c = peer.ClassOfDevice();
    Event(0x04, { a[0], a[1], a[2], a[3], a[4], a[5], c[0], c[1], c[2], 1 }); // connection request, ACL
    return true;
}

void BtModule::ToHost(BtPeer& peer, const std::vector<uint8_t>& frame) {
    Link* l = LinkOf(&peer);
    if (!l || !l->up) return;
    for (size_t at = 0; at < frame.size() || at == 0; ) { // ACL packets of at most 339 bytes, as the module says it takes
        const size_t n = std::min<size_t>(339, frame.size() - at);
        const uint16_t hf = uint16_t(l->handle | (at == 0 ? 0x2000u : 0x1000u));
        std::vector<uint8_t> p = { uint8_t(hf), uint8_t(hf >> 8), uint8_t(n), uint8_t(n >> 8) };
        p.insert(p.end(), frame.begin() + long(at), frame.begin() + long(at + n));
        aclIn_.push_back(std::move(p));
        at += n;
        if (n == 0) break;
    }
}

void BtModule::Drop(BtPeer& peer) {
    if (Link* l = LinkOf(&peer)) {
        if (l->up) Down(*l, 0x13); // the other side ended the connection
        else Down(*l, 0);
    }
}

std::atomic<int>& SyncHolds() { static std::atomic<int> n{0}; return n; }

void BtModule::Millisecond() {
    if (SyncHolds().load(std::memory_order_relaxed) > 0) { SyncHolds().fetch_sub(1); std::printf("[BT] SYNC held: the module tells the console to forget its controllers\n"); HoldSync(); }
    for (BtPeer* p : peers_) p->Millisecond(*this);
    if (!inquiryMs_) return;
    inquiryMs_--;
    if (inquiryMs_ == inquiryAt_) {
        for (BtPeer* p : peers_) {
            if (!p->Discoverable() || LinkOf(p)) continue;
            const BtAddress a = p->Address();
            const auto c = p->ClassOfDevice();
            // One device: address, page scan repetition mode R1, class, clock offset, and with signal strength
            // (-50 dBm, made up: the stack wants at least -73) when the host asked for that form.
            if (inquiryMode_) Event(0x22, { 1, a[0], a[1], a[2], a[3], a[4], a[5], 1, 0, c[0], c[1], c[2], 0, 0, uint8_t(-50) });
            else Event(0x02, { 1, a[0], a[1], a[2], a[3], a[4], a[5], 1, 0, 0, c[0], c[1], c[2], 0, 0 });
        }
    }
    if (!inquiryMs_) Event(0x01, { 0 }); // inquiry complete
}

void BtModule::Command(const uint8_t* p, int len) {
    if (len < 3) return;
    const uint16_t opcode = uint16_t(p[0] | (p[1] << 8));
    const uint8_t plen = uint8_t(std::min<int>(p[2], len - 3));
    uint8_t arg[256] = {};
    std::memcpy(arg, p + 3, plen);
    if (trace && traceN_ < 4000u) {
        traceN_++;
        std::printf("[USB] BT: command %04x (group %02x, command %03x), %u parameter bytes:", opcode, opcode >> 10, opcode & 0x3FFu, plen);
        for (int i = 0; i < plen && i < 24; i++) std::printf(" %02x", arg[i]);
        std::printf("\n");
    }
    auto status = [&](std::initializer_list<uint8_t> more = {}) {
        std::vector<uint8_t> r = { 0 };
        r.insert(r.end(), more);
        Complete(opcode, r);
    };
    const uint16_t handle = uint16_t(arg[0] | (arg[1] << 8)) & 0x0FFFu;
    auto withAddress = [&](uint8_t st) { Complete(opcode, { st, arg[0], arg[1], arg[2], arg[3], arg[4], arg[5] }); };
    auto authenticated = [&](Link& l, uint8_t st) { Event(0x06, { st, uint8_t(l.handle), uint8_t(l.handle >> 8) }); };
    switch (opcode) {
    // ---- link control: these are acknowledged first and finish with their own event ----
    case 0x0401: // inquiry: for the given number of 1.28 s periods
        Status(opcode, 0);
        inquiryMs_ = uint32_t(arg[3] ? arg[3] : 1) * 1280u;
        inquiryAt_ = inquiryMs_ > 700u ? inquiryMs_ - 700u : 0u;
        return;
    case 0x0402: inquiryMs_ = 0; status(); return;                                   // inquiry cancel
    case 0x0405: {                                                                   // create connection
        Status(opcode, 0);
        BtPeer* peer = PeerAt(arg);
        if (!peer || !peer->Pageable() || LinkOf(peer)) {                            // page timeout
            Event(0x03, { 0x04, 0, 0, arg[0], arg[1], arg[2], arg[3], arg[4], arg[5], 1, 0 });
            return;
        }
        Link l; l.peer = peer;
        uint16_t h = 0x0B;
        for (bool used = true; used; ) { used = false; for (Link& o : links_) if (o.handle == h) { used = true; h++; } }
        l.handle = h;
        links_.push_back(l);
        Up(links_.back(), false);
        return;
    }
    case 0x0406: {                                                                   // disconnect
        Link* l = LinkBy(handle);
        Status(opcode, l ? 0 : 0x02);
        if (l) Down(*l, 0x16);                                                       // ended by this side
        return;
    }
    case 0x0409: {                                                                   // accept connection request
        Link* l = LinkAt(arg);
        Status(opcode, l && l->asked ? 0 : 0x0C);
        if (!l || !l->asked) return;
        if (arg[6] == 0) Event(0x12, { 0, arg[0], arg[1], arg[2], arg[3], arg[4], arg[5], 0 }); // role change: the console is master
        Up(*l, true);
        return;
    }
    case 0x040A: {                                                                   // reject connection request
        Link* l = LinkAt(arg);
        Status(opcode, 0);
        if (l && l->asked) { BtPeer* peer = l->peer; Down(*l, 0); (void)peer; }
        return;
    }
    case 0x040B: {                                                                   // link key reply
        withAddress(0);
        Link* l = LinkAt(arg);
        if (!l || !l->up) return;
        BtKey theirs;
        const bool same = l->peer->KeyFor(address_, theirs) && std::memcmp(theirs.data(), arg + 6, 16) == 0;
        authenticated(*l, same ? 0 : 0x05);                                          // or: authentication failure
        return;
    }
    case 0x040C: {                                                                   // no link key: ask for a PIN
        withAddress(0);
        Event(0x16, { arg[0], arg[1], arg[2], arg[3], arg[4], arg[5] });
        return;
    }
    case 0x040D: {                                                                   // PIN reply
        withAddress(0);
        Link* l = LinkAt(arg);
        if (!l || !l->up) return;
        const int n = arg[6] <= 16 ? arg[6] : 16;
        if (!l->peer->AcceptPin(address_, arg + 7, n)) { authenticated(*l, 0x05); return; }
        BtKey key;
        for (uint8_t& b : key) { random_ ^= random_ << 13; random_ ^= random_ >> 7; random_ ^= random_ << 17; b = uint8_t(random_ >> 32); }
        l->peer->StoreKey(address_, key);
        std::vector<uint8_t> e(arg, arg + 6);
        e.insert(e.end(), key.begin(), key.end());
        e.push_back(0);                                                              // a combination key
        Event(0x18, e);
        authenticated(*l, 0);
        return;
    }
    case 0x040E: {                                                                   // no PIN
        withAddress(0);
        if (Link* l = LinkAt(arg)) if (l->up) authenticated(*l, 0x06);
        return;
    }
    case 0x040F: {                                                                   // change packet type
        Link* l = LinkBy(handle);
        Status(opcode, l ? 0 : 0x02);
        if (l) Event(0x1D, { 0, arg[0], arg[1], arg[2], arg[3] });
        return;
    }
    case 0x0411: {                                                                   // authentication requested
        Link* l = LinkBy(handle);
        Status(opcode, l ? 0 : 0x02);
        if (l) { const BtAddress a = l->peer->Address(); Event(0x17, { a[0], a[1], a[2], a[3], a[4], a[5] }); }
        return;
    }
    case 0x0419: {                                                                   // remote name request
        Status(opcode, 0);
        BtPeer* peer = PeerAt(arg);
        std::vector<uint8_t> e = { uint8_t(peer && (peer->Pageable() || LinkOf(peer)) ? 0 : 0x04) };
        e.insert(e.end(), arg, arg + 6);
        e.resize(255, 0);
        if (e[0] == 0) std::strncpy(reinterpret_cast<char*>(e.data()) + 7, peer->DeviceName(), 247);
        Event(0x07, e);
        return;
    }
    case 0x041B: {                                                                   // read remote features
        Link* l = LinkBy(handle);
        Status(opcode, l ? 0 : 0x02);
        if (!l) return;
        std::vector<uint8_t> e = { 0, arg[0], arg[1] };
        const auto f = l->peer->Features();
        e.insert(e.end(), f.begin(), f.end());
        Event(0x0B, e);
        return;
    }
    case 0x041D: {                                                                   // read remote version: 1.2, Broadcom
        Link* l = LinkBy(handle);
        Status(opcode, l ? 0 : 0x02);
        if (l) Event(0x0C, { 0, arg[0], arg[1], 0x02, 0x0F, 0x00, 0x29, 0x02 });
        return;
    }
    case 0x041F: {                                                                   // read clock offset
        Link* l = LinkBy(handle);
        Status(opcode, l ? 0 : 0x02);
        if (l) Event(0x1C, { 0, arg[0], arg[1], 0, 0 });
        return;
    }
    // ---- link policy ----
    case 0x0803: case 0x0804: {                                                      // sniff mode, exit sniff mode
        Link* l = LinkBy(handle);
        Status(opcode, l ? 0 : 0x02);
        if (!l) return;
        if (opcode == 0x0803) Event(0x14, { 0, arg[0], arg[1], 2, arg[2], arg[3] }); // mode change: sniff, at the longest interval asked
        else Event(0x14, { 0, arg[0], arg[1], 0, 0, 0 });
        return;
    }
    case 0x0809: Complete(opcode, { uint8_t(LinkBy(handle) ? 0 : 0x02), arg[0], arg[1], 0 }); return; // role: master
    case 0x080B: {                                                                   // switch role
        Link* l = LinkAt(arg);
        Status(opcode, l ? 0 : 0x02);
        if (l) Event(0x12, { 0, arg[0], arg[1], arg[2], arg[3], arg[4], arg[5], arg[6] });
        return;
    }
    case 0x080D: case 0x0C37: case 0x0C28:                                           // link policy, supervision timeout, flush timeout
        Complete(opcode, { uint8_t(LinkBy(handle) ? 0 : 0x02), arg[0], arg[1] });
        return;
    case 0x080F: status(); return;                                                   // default link policy
    // ---- controller and baseband ----
    case 0x0C03: { Reset(); status(); return; }                                      // reset
    case 0x0C0D: {                                                                   // read stored link keys: all of them
        // The keys come first, each in its own event (IOSU 0x11f0e274 takes them only until the command completes).
        for (const Stored& s : stored_) {
            std::vector<uint8_t> e = { 1 };
            e.insert(e.end(), s.address.begin(), s.address.end());
            e.insert(e.end(), s.key.begin(), s.key.end());
            Event(0x15, e);
        }
        status({ 16, 0, uint8_t(stored_.size()), 0 });
        return;
    }
    case 0x0C11: {                                                                   // write stored link keys
        uint8_t n = 0;
        for (int i = 0; i < arg[0] && 1 + (i + 1) * 22 <= plen; i++) {
            Stored s;
            std::memcpy(s.address.data(), arg + 1 + i * 22, 6);
            std::memcpy(s.key.data(), arg + 7 + i * 22, 16);
            bool put = false;
            for (Stored& o : stored_) if (o.address == s.address) { o = s; put = true; }
            if (!put && stored_.size() < 16) { stored_.push_back(s); put = true; }
            if (put) n++;
        }
        SaveMemory();
        status({ n });
        return;
    }
    case 0x0C12: {                                                                   // delete stored link keys: one address or all
        uint16_t n = 0;
        for (size_t i = 0; i < stored_.size(); ) {
            if (arg[6] || std::memcmp(stored_[i].address.data(), arg, 6) == 0) { stored_.erase(stored_.begin() + long(i)); n++; }
            else i++;
        }
        SaveMemory();
        status({ uint8_t(n), uint8_t(n >> 8) });
        return;
    }
    case 0x0C13: std::memcpy(name_, arg, plen < 248 ? plen : 248); status(); return;
    case 0x0C14: {                                                                    // read local name
        std::vector<uint8_t> r(1 + 248, 0);
        std::memcpy(r.data() + 1, name_, 248);
        Complete(opcode, r);
        return;
    }
    case 0x0C19: status({ scanEnable_ }); return;
    case 0x0C1A: scanEnable_ = arg[0]; status(); return;
    case 0x0C23: status({ classOfDevice_[0], classOfDevice_[1], classOfDevice_[2] }); return;
    case 0x0C24: std::memcpy(classOfDevice_, arg, 3); status(); return;
    case 0x0C25: status({ 0x60, 0x00 }); return;                                      // voice setting
    case 0x0C35: return;                                                              // host number of completed packets: no event
    case 0x0C38: status({ 1 }); return;                                               // number of supported inquiry access codes
    case 0x0C45: inquiryMode_ = arg[0]; status(); return;                             // inquiry results with signal strength
    // ---- informational ----
    case 0x1001: status({ 0x03, 0x05, 0x42, 0x03, 0x0F, 0x00, 0x0C, 0x21 }); return;  // version: 2.0, Broadcom BCM20702A1 build 517 (0x4205)
    case 0x1002: { std::vector<uint8_t> r(1 + 64, 0xFF); r[0] = 0; Complete(opcode, r); return; }
    // Features: all packet types, role switch, hold, sniff, park, signal strength with inquiry results, AFH;
    // no secure simple pairing.
    case 0x1003: status({ 0xFF, 0xFF, 0x8D, 0xFE, 0x9B, 0xF9, 0x00, 0x80 }); return;
    case 0x1004: status({ arg[0], 0, 0, 0, 0, 0, 0, 0, 0, 0 }); return;
    case 0x1005: status({ 0x53, 0x01, 0x40, 0x0A, 0x00, 0x00, 0x00 }); return;        // buffers: 339-byte ACL x10
    case 0x1009: status({ address_[0], address_[1], address_[2], address_[3], address_[4], address_[5] }); return;
    case 0x1405: Complete(opcode, { uint8_t(LinkBy(handle) ? 0 : 0x02), arg[0], arg[1], uint8_t(-50) }); return; // signal strength
    // Broadcom's "read verbose config": the chip (0x3F, a BCM20702A1: IOSU 0x11f3db98) and five bytes not known.
    case 0xFC79:
        if (plen) Complete(opcode, {0x12}); // invalid command parameters
        else status({0x3f, 0, 0, 0, 0, 0});
        return;
    default: break;
    }
    // Other link-control and link-policy requests about a connection get a status ("no such connection");
    // everything else (set-ups, writes, vendor commands) simply succeeds.
    const uint16_t group = opcode >> 10;
    if (group == 1 || (group == 2 && (opcode & 0x3FFu) < 0x0C)) Status(opcode, 0x02);
    else status();
}

int BtModule::ClassRequest(const uint8_t setup[8], std::vector<uint8_t>& data) {
    if ((setup[0] & 0x60) == 0x20 && !(setup[0] & 0x80)) { // class request, host to device: an HCI command
        Command(data.data(), int(data.size()));
        return 0;
    }
    return kStall;
}

int BtModule::In(int ep, uint8_t* buf, int maxLen) {
    std::deque<std::vector<uint8_t>>* q = ep == 0x81 ? &events_ : ep == 0x82 ? &aclIn_ : nullptr;
    if (!q || q->empty()) return kNak;
    std::vector<uint8_t>& e = q->front();
    const int n = int(e.size()) < maxLen ? int(e.size()) : maxLen;
    std::memcpy(buf, e.data(), size_t(n));
    if (trace && traceN_ < 4000u) {
        traceN_++;
        std::printf("[USB] BT: %s, %d of %zu bytes:", ep == 0x81 ? "event" : "data in", n, e.size());
        for (int i = 0; i < n && i < 32; i++) std::printf(" %02x", e[size_t(i)]);
        std::printf("\n");
    }
    if (size_t(n) < e.size()) e.erase(e.begin(), e.begin() + n); // the rest follows in the next packet
    else q->pop_front();
    return n;
}

int BtModule::Out(int ep, const uint8_t* buf, int len) {
    if (ep != 0x02 || len < 4) return len;
    if (trace && traceN_ < 4000u) {
        traceN_++;
        std::printf("[USB] BT: data out, %d bytes:", len);
        for (int i = 0; i < len && i < 32; i++) std::printf(" %02x", buf[i]);
        std::printf("\n");
    }
    const uint16_t hf = uint16_t(buf[0] | (buf[1] << 8));
    Link* l = LinkBy(hf & 0x0FFFu);
    if (!l) return len;
    if (((hf >> 12) & 3u) != 1u) l->fromHost.clear(); // the start of an L2CAP frame
    l->fromHost.insert(l->fromHost.end(), buf + 4, buf + len);
    // The module has sent it: the host may send another (IOSU's stack stalls without this).
    Event(0x13, { 1, uint8_t(l->handle), uint8_t(l->handle >> 8), 1, 0 });
    if (l->fromHost.size() >= 4 && l->fromHost.size() >= 4u + (l->fromHost[0] | (l->fromHost[1] << 8))) {
        std::vector<uint8_t> frame;
        frame.swap(l->fromHost);
        l->peer->FromHost(frame);
    }
    return len;
}

} // namespace console
