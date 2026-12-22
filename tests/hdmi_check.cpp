// c++ -std=c++20 -Isrc tests/hdmi_check.cpp -o /tmp/hdmi_check && /tmp/hdmi_check
#include "console/hdmi_transmitter.h"
#undef NDEBUG   // the checks below are asserts: they must run in a release build too
#include <cassert>

int main() {
    constexpr auto edid = console::TvEdid(false);
    static_assert(edid[126] == 1 && edid[128] == 2);
    static_assert(edid[132] == 0x45 && edid[133] == 0x84);
    static_assert(edid[138] == 0x23 && edid[139] == 0x09);       // one audio descriptor: LPCM, two channels
    {   // The surround television: two audio descriptors (two and six channels of LPCM), the 5.1 speaker
        // allocation, and the detailed timings starting after the data blocks; both blocks still sum to zero.
        constexpr auto six = console::TvEdid(true);
        static_assert(six[130] == 27 && six[138] == 0x26 && six[139] == 0x09 && six[142] == 0x0d);
        static_assert(six[145] == 0x83 && six[146] == 0x0f && six[149] == 0x65);
        unsigned sum = 0;
        for (unsigned i = 128; i < 256; ++i) sum += six[i];
        assert((sum & 255) == 0);
        console::HdmiTransmitter tv;
        tv.surround = true;
        tv.Write(0x38, 0x9c, 0xe0);
        tv.Write(0x3d, 0x81, 0x88);
        tv.Write(0x3d, 0x83, 0x82);
        assert(tv.Read(0x3e, 142) == 0x0d);
    }
    console::HdmiTransmitter hdmi;
    assert(hdmi.Read(0x38, 2) == 0x18 && hdmi.Read(0x38, 3) == 7);
    assert(hdmi.Read(0x38, 8) == 0x18);

    auto acknowledge = [&](uint8_t bank, uint8_t status) {
        assert(hdmi.Read(0x38, 0x90) == (1u << bank));
        assert(hdmi.Read(0x38, 0x90 + bank) == status);
        hdmi.Write(0x38, 0x90 + bank, status);
        assert(hdmi.Read(0x38, 0x90) == 0);
    };
    hdmi.Write(0x38, 0x9c, 0xe0);
    assert(hdmi.Write(0x3d, 0x89, 3));
    acknowledge(4, 0x80);
    assert(hdmi.Read(0x3e, 1) == 0);
    for (unsigned block = 0; block < 2; ++block) {
        hdmi.Write(0x3d, 0x80, 0);
        hdmi.Write(0x3d, 0x81, block ? 0x88 : 0);
        hdmi.Write(0x3d, 0x82, 0x7f);
        assert(hdmi.Write(0x3d, 0x83, 0x82));
        acknowledge(4, 0x80);
        unsigned sum = 0;
        for (unsigned i = block * 128; i < block * 128 + 128; ++i) {
            const auto byte = hdmi.Read(0x3e, i);
            assert(byte == edid[i]);
            sum += byte;
        }
        assert((sum & 255) == 0);
        if (!block) assert(hdmi.Read(0x3e, 128) == 0);
    }
    assert(!hdmi.Write(0x38, 0x11, 0x94));
    hdmi.Write(0x38, 0x9e, 0x81);
    assert(hdmi.Write(0x38, 0x11, 0x94));
    acknowledge(6, 0x81);
    assert(hdmi.Write(0x38, 0x11, 0x95));
    assert(hdmi.Read(0x38, 0x96) == 0x95);
    hdmi.Write(0x38, 0x96, 0x81);
    assert(!hdmi.Read(0x38, 0x90));
    assert(hdmi.Read(0x38, 0x96) == 0x14);
    hdmi.Write(0x38, 0x96, 0x14);
    assert(!hdmi.Read(0x38, 0x96));
}
