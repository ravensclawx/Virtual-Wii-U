#include "host/metal/block_formats.h"

namespace host {
namespace metal_detail {

// BC2 and BC3 store alpha separately and always use the four-color palette.
void DecodeBcColor(const uint8_t* blk, uint8_t outRgba[16][4], bool allowTransparent) {
    uint16_t c0 = uint16_t(blk[0]) | (uint16_t(blk[1]) << 8);
    uint16_t c1 = uint16_t(blk[2]) | (uint16_t(blk[3]) << 8);
    uint32_t bits = uint32_t(blk[4]) | (uint32_t(blk[5]) << 8) | (uint32_t(blk[6]) << 16) | (uint32_t(blk[7]) << 24);
    uint8_t pal[4][4];
    auto unpack565 = [](uint16_t c, uint8_t dst[4]) {
        dst[0] = uint8_t(((c >> 11) & 31) * 255 / 31);
        dst[1] = uint8_t(((c >> 5) & 63) * 255 / 63);
        dst[2] = uint8_t((c & 31) * 255 / 31);
        dst[3] = 255;
    };
    unpack565(c0, pal[0]);
    unpack565(c1, pal[1]);
    if (!allowTransparent || c0 > c1) {
        for (int i = 0; i < 3; i++) {
            pal[2][i] = uint8_t((2 * pal[0][i] + pal[1][i]) / 3);
            pal[3][i] = uint8_t((pal[0][i] + 2 * pal[1][i]) / 3);
        }
        pal[2][3] = 255; pal[3][3] = 255;
    } else {
        for (int i = 0; i < 3; i++) pal[2][i] = uint8_t((pal[0][i] + pal[1][i]) / 2);
        pal[2][3] = 255;
        pal[3][0] = pal[3][1] = pal[3][2] = pal[3][3] = 0;
    }
    for (int i = 0; i < 16; i++) {
        uint32_t idx = (bits >> (i * 2)) & 3u;
        std::memcpy(outRgba[i], pal[idx], 4);
    }
}

void DecodeBc4Block(const uint8_t* blk, uint8_t outVal[16]) {
    uint8_t a0 = blk[0], a1 = blk[1];
    uint64_t bits = 0;
    for (int k = 0; k < 6; k++) bits |= uint64_t(blk[2 + k]) << (k * 8);
    for (int k = 0; k < 16; k++) {
        uint32_t ai = uint32_t((bits >> (k * 3)) & 7u);
        uint8_t av = 255;
        if (ai == 0) av = a0;
        else if (ai == 1) av = a1;
        else if (a0 > a1) av = uint8_t(((8 - ai) * a0 + (ai - 1) * a1) / 7);
        else if (ai < 6) av = uint8_t(((6 - ai) * a0 + (ai - 1) * a1) / 5);
        else av = (ai == 6) ? 0 : 255;
        outVal[k] = av;
    }
}

void DecodeBc123Block(const uint8_t* blk, uint8_t px[16][4], uint32_t fmt) {
    if (fmt == 49u) {
        DecodeBcColor(blk, px, true);
        return;
    }
    DecodeBcColor(blk + 8, px, false);
    if (fmt == 50u) {
        for (int k = 0; k < 16; ++k)
            px[k][3] = ((blk[k / 2] >> ((k & 1) * 4)) & 15u) * 17u;
    } else {
        uint8_t alpha[16];
        DecodeBc4Block(blk, alpha);
        for (int k = 0; k < 16; ++k) px[k][3] = alpha[k];
    }
}

// BC4 block with signed endpoints (the form BC5 normal maps use); results are signed bytes, -127..127.
void DecodeBc4BlockSigned(const uint8_t* blk, uint8_t outVal[16]) {
    int a0 = std::max<int>(int8_t(blk[0]), -127), a1 = std::max<int>(int8_t(blk[1]), -127);
    uint64_t bits = 0;
    for (int k = 0; k < 6; k++) bits |= uint64_t(blk[2 + k]) << (k * 8);
    for (int k = 0; k < 16; k++) {
        const int ai = int((bits >> (k * 3)) & 7u);
        int av;
        if (ai == 0) av = a0;
        else if (ai == 1) av = a1;
        else if (a0 > a1) av = ((8 - ai) * a0 + (ai - 1) * a1) / 7;
        else if (ai < 6) av = ((6 - ai) * a0 + (ai - 1) * a1) / 5;
        else av = (ai == 6) ? -127 : 127;
        outVal[k] = uint8_t(int8_t(av));
    }
}

void ApplyDstSel(std::vector<uint8_t>& rgba, uint32_t w4, uint8_t one) {
    uint32_t sel[4] = {
        (w4 >> 16) & 7u, (w4 >> 19) & 7u, (w4 >> 22) & 7u, (w4 >> 25) & 7u
    };
    if (sel[0] == 0 && sel[1] == 1 && sel[2] == 2 && sel[3] == 3) return;
    if (sel[0] == 0 && sel[1] == 0 && sel[2] == 0 && sel[3] == 0 && w4 == 0) return;
    for (size_t i = 0; i < rgba.size(); i += 4u) {
        uint8_t s[4] = {rgba[i + 0], rgba[i + 1], rgba[i + 2], rgba[i + 3]};
        for (int c = 0; c < 4; c++) {
            if (sel[c] < 4u) rgba[i + c] = s[sel[c]];
            else if (sel[c] == 4u) rgba[i + c] = 0;
            else if (sel[c] == 5u) rgba[i + c] = one;
        }
    }
}

bool FirstUse(uint32_t group, uint32_t id) {
    static uint64_t s_seen[8][4] = {};
    uint64_t& w = s_seen[group & 7u][(id >> 6) & 3u];
    const uint64_t bit = 1ull << (id & 63u);
    if (w & bit) return false;
    w |= bit;
    return true;
}

} // namespace metal_detail
} // namespace host
