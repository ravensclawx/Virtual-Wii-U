// The Wii Remote's acceleration and a Nunchuk, through its Bluetooth channels as the console uses them: the
// interrupt channel opened, a report mode set, a Nunchuk plugged in, its registers read and its data reported.
#include "remote/wii_remote.h"
#include <cstdio>
#include <vector>

namespace {
using Bytes = std::vector<uint8_t>;
struct Air : console::BtRadio {
    std::vector<Bytes> got;                                   // reports from the remote (after 0xA1)
    unsigned pages = 0;
    bool Page(console::BtPeer&) override { ++pages; return true; }
    void ToHost(console::BtPeer&, const Bytes& f) override {
        if (f.size() > 5 && f[2] == 0x70 && f[4] == 0xA1) got.emplace_back(f.begin() + 5, f.end());
    }
    void Drop(console::BtPeer&) override {}
};
void Frame(remote::WiiRemote& w, uint16_t cid, Bytes p) {
    Bytes f = { uint8_t(p.size()), uint8_t(p.size() >> 8), uint8_t(cid), uint8_t(cid >> 8) };
    f.insert(f.end(), p.begin(), p.end());
    w.FromHost(f);
}
}

int main() {
    int bad = 0;
    auto expect = [&](bool ok, const char* what) { if (!ok) { std::fprintf(stderr, "%s\n", what); bad++; } };
    remote::WiiRemote w;
    Air air;
    remote::Hands& h = remote::TheHands();
    auto run = [&](int ms) { for (int i = 0; i < ms; i++) w.Millisecond(air); };
    const auto& feedback = remote::TheFeedback();
    h.sync.fetch_add(1);
    run(1);
    expect(w.Discoverable() && feedback.pairing && !feedback.linked, "missing pairing status");
    expect(!remote::TheFeedback(remote::Kind::Pro).pairing, "unrelated controller shows pairing");
    run(19999);
    expect(!w.Discoverable() && !feedback.pairing && !feedback.linked, "pairing did not expire");
    h.sync.fetch_add(1);
    run(1);
    w.LinkUp(air, {}, false);
    expect(!feedback.pairing && feedback.linked, "link did not replace pairing status");
    // The console opens the interrupt channel (its end 0x70; the remote's will be 0x40) and both sides configure it.
    Frame(w, 1, { 0x02, 1, 4, 0, 0x13, 0, 0x70, 0 });
    Frame(w, 1, { 0x04, 2, 4, 0, 0x40, 0, 0, 0 });
    Frame(w, 1, { 0x05, 3, 6, 0, 0x40, 0, 0, 0, 0, 0 });
    auto output = [&](Bytes r) { r.insert(r.begin(), 0xA2); Frame(w, 0x40, r); };
    auto last = [&](uint8_t kind) { for (auto i = air.got.rbegin(); i != air.got.rend(); ++i) if ((*i)[0] == kind) return *i; return Bytes(); };

    // Acceleration: tilted on its left side (X one g), then pointing up (-Y one g), with A held.
    output({ 0x12, 0x04, 0x31 });
    h.buttons.store(remote::kA); h.ax.store(1000); h.ay.store(0); h.az.store(0);
    run(30);
    Bytes r = last(0x31);
    expect(r.size() == 6, "no report 0x31");
    if (r.size() == 6) {
        const int x = r[3] << 2 | (r[1] >> 5 & 3), y = r[4] << 2 | (r[2] >> 4 & 2), z = r[5] << 2 | (r[2] >> 5 & 2);
        expect(x == 0x209 + 0x6A && (y & ~1) == 0x208 && (z & ~1) == 0x208, "acceleration with X at one g is wrong");
        expect((r[2] & 0x9F) == 0x08, "button A is lost among the acceleration's bits");
    }
    h.ax.store(0); h.ay.store(-1000);
    run(30);
    r = last(0x31);
    expect(r.size() == 6 && (r[4] << 2 | (r[2] >> 4 & 2)) == ((0x209 - 0x69) & ~1), "acceleration with -Y at one g is wrong");

    // Interleaved reports split an eight-bit Z sample over two pairs of button bytes.
    h.pointX = 500; h.pointY = 500; h.az = 1000;
    output({ 0x13, 4 });
    output({ 0x12, 0, 0x3E });
    run(35);
    const auto first = last(0x3E), second = last(0x3F);
    expect(first.size() == 22 && second.size() == 22, "interleaved pair missing");
    if (first.size() == 22 && second.size() == 22) {
        auto half = [](const Bytes& a) { return (a[1] >> 5 & 3) | (a[2] >> 3 & 12); };
        expect((half(first) << 4 | half(second)) == (0x209 + 0x6F) >> 2, "interleaved Z axis");
        expect(first[3] == (0x209 >> 2) && second[3] == ((0x209 - 0x69) >> 2), "interleaved X/Y");
        expect(first[12] == 0x80 && first[21] == 0x80 && second[4] == 255 && second[21] == 255, "full IR data");
    }
    // Host pointing spans the bottom-left controls on each TV output.
    // Decode the first spot and verify that both lights stay in view.
    h.pointX = 0; h.pointY = 1000;
    for (bool wii : {false, true}) {
        h.wiiTv = wii;
        output({ 0x12, 4, 0x33 });
        run(35);
        r = last(0x33);
        expect(r.size() == 18, "extended IR report missing");
        if (r.size() != 18) continue;
        const int x = r[6] | ((r[8] & 0x30) << 4);
        const int y = r[7] | ((r[8] & 0xC0) << 2);
        const int other = r[9] | ((r[11] & 0x30) << 4);
        expect(x == (wii ? 729 : 671) && y == (wii ? 674 : 745) &&
               other-x == 200, "TV pointer calibration");
    }
    h.wiiTv = false;
    // A Nunchuk: the status report says so, and data reports stop until the mode is set again.
    h.extension.store(remote::Extension::Nunchuk);
    air.got.clear();
    run(30);
    r = last(0x20);
    expect(r.size() == 7 && (r[3] & 0x02), "no status report with the extension bit");
    expect(last(0x31).empty(), "data reports go on after the Nunchuk came");
    // Its identity and calibration (the cipher switched off as the console's library may do it).
    output({ 0x16, 0x04, 0xA4, 0x00, 0xF0, 1, 0x55 });
    output({ 0x16, 0x04, 0xA4, 0x00, 0xFB, 1, 0x00 });
    output({ 0x17, 0x04, 0xA4, 0x00, 0xFA, 0, 6 });
    r = last(0x21);
    expect(r.size() == 22 && r[3] == 0x50 && r[6] == 0x00 && r[8] == 0xA4 && r[9] == 0x20 && r[10] == 0 && r[11] == 0, "wrong identity");
    output({ 0x17, 0x04, 0xA4, 0x00, 0x20, 0, 16 });
    r = last(0x21);
    if (r.size() == 22) {
        unsigned sum = 0;
        for (int i = 0; i < 14; i++) sum += r[6 + i];
        expect(r[20] == uint8_t(sum + 0x55) && r[21] == uint8_t(sum + 0xAA), "calibration checksum is wrong");
    } else expect(false, "no calibration");
    // Its data in report 0x35: stick right and up, C held, Z not.
    output({ 0x12, 0x04, 0x35 });
    h.buttons.store(remote::kC); h.nx.store(1000); h.ny.store(500); h.nax.store(0); h.nay.store(0); h.naz.store(1000);
    run(30);
    r = last(0x35);
    expect(r.size() == 22 && r[6] == 0xE0 && r[7] == 0xB0 && r[10] == ((0x200 + 0xCC) >> 2) && (r[11] & 3) == 1, "Nunchuk data are wrong");
    // Out again: status without the bit, and the registers no longer answer.
    h.extension.store(remote::Extension::None);
    run(30);
    r = last(0x20);
    expect(r.size() == 7 && !(r[3] & 0x02), "taking it out is not reported");
    output({ 0x17, 0x04, 0xA4, 0x00, 0xFA, 0, 6 });
    r = last(0x21);
    expect(r.size() == 22 && (r[3] & 0x0F) == 7, "an empty port answers");
    h.extension = remote::Extension::Classic;
    run(20);
    output({ 0x17, 4, 0xA4, 0, 0xFA, 0, 6 });
    r = last(0x21);
    expect(r.size() == 22 && r[6] == 0 && r[10] == 1 && r[11] == 1, "Classic identity");
    h.pro = remote::kProA | remote::kProRight | remote::kProL;
    h.lx = -1000; h.rx = 1000; h.rt = 500;
    output({ 0x12, 4, 0x35 });
    run(30);
    r = last(0x35);
    expect(r.size() == 22 && r[6] == 0xC8 && r[7] == 0xA0 && r[8] == 0x70 &&
           r[9] == 0xEF && r[10] == 0x5F && r[11] == 0xEF, "Classic packed report");
    for (uint8_t format : {2, 3}) {
        output({ 0x16, 4, 0xA4, 0, 0xFE, 1, format });
        output({ 0x17, 4, 0xA4, 0, 8, 0, 9 });
        r = last(0x21);
        const int i = format == 2 ? 11 : 10;
        expect(r.size() == 22 && r[6] == 32 && r[7] == 224 && r[i] == 255 && r[i+1] == 127 &&
               r[i+2] == 0x5F && r[i+3] == 0xEF, "Classic high resolution register read");
    }
    h.extension = remote::Extension::ClassicPro;
    run(1);
    r = last(0x20);
    expect(r.size() == 7 && !(r[3] & 2), "extension change omitted removal");
    run(2);
    output({ 0x17, 4, 0xA4, 0, 0xFA, 0, 6 });
    r = last(0x21);
    expect(r.size() == 22 && r[6] == 1 && r[10] == 1, "Classic Pro identity or reset");
    w.LinkDown();
    expect(!feedback.pairing && !feedback.linked, "stale link status");
    h.buttons.store(0);
    h.pro.store(0);
    w.RadioRestarted();
    run(100);
    expect(!air.pages, "unpaired controller paged the radio");
    w.StoreKey({}, {});
    w.LinkUp(air, {}, false);
    w.LinkDown();
    run(250);
    expect(!air.pages, "disconnect alone triggered a page");
    w.RadioRestarted();
    run(5000);
    expect(air.pages == 50 && !feedback.linked && !feedback.pairing, "radio retry or link state");
    run(200);
    expect(air.pages == 50, "retry timeout");
    w.LinkUp(air, {}, false);
    w.LinkDown();
    run(5100);
    w.RadioRestarted();
    run(200);
    expect(air.pages == 50, "stale controller retried");
    if (bad) return 1;
    std::printf("wii_remote_check: acceleration, IR and extensions as expected\n");
    return 0;
}
