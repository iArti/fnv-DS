// Texture packs for the GLES front end: the game's DXT/ATI texture levels transcoded ahead of time to ETC2/EAC,
// found at run time by the content of the level the game uploads. Shared by the offline
// tool (tools/texpack/texpack.cpp) and the renderer (gfx_gles.cpp).
//
// File (all little-endian):
//   header  { char magic[8] "FNVETC2\0"; u32 version; u32 count; u32 skip; u32 reserved; }   24 bytes
//   index   count x Entry, sorted by (hash, w, h)                                           32 bytes each
//   data    the ETC2/EAC levels, each a whole level (4x4 blocks, rows of blocks)
// `skip`: top mip levels left out of textures whose largest side is >= 512 (the renderer's FNV_TEX_SKIP rule).
#pragma once
#include <stdint.h>
#include <string.h>

namespace texpack {

const char kMagic[8] = {'F', 'N', 'V', 'E', 'T', 'C', '2', 0};
const uint32_t kVersion = 1;

// GL formats (GLES 3.0 core)
const uint32_t GL_ETC2_RGB8 = 0x9274, GL_ETC2_RGBA8_EAC = 0x9278, GL_EAC_R11 = 0x9270, GL_EAC_RG11 = 0x9272;

struct Header { char magic[8]; uint32_t version, count, skip, reserved; };
struct Entry
{
    uint64_t hash;          // of the source level's DXT/ATI bytes (hash() below)
    uint16_t w, h;          // level size in pixels
    uint32_t fourcc;        // source format (DXT1..5, ATI1, ATI2)
    uint32_t glfmt;         // what the data is (GL_ETC2_*/GL_EAC_*)
    uint32_t size;          // bytes of data
    uint64_t offset;        // from the start of the file
};
static_assert(sizeof(Header) == 24, "header layout");
static_assert(sizeof(Entry) == 32, "entry layout");

inline uint32_t fourcc(const char* c)
{
    return (uint32_t)c[0] | ((uint32_t)c[1] << 8) | ((uint32_t)c[2] << 16) | ((uint32_t)c[3] << 24);
}

// 64-bit content hash: fast on an A53 (a level is hashed once, when the game uploads it), not cryptographic
inline uint64_t hash(const uint8_t* p, size_t n)
{
    uint64_t h = 0x9E3779B97F4A7C15ull ^ ((uint64_t)n * 0xC2B2AE3D27D4EB4Full);
    size_t i = 0;
    for (; i + 8 <= n; i += 8)
    {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h ^= w * 0x87C37B91114253D5ull;
        h = ((h << 31) | (h >> 33)) * 0x4CF5AD432745937Full;
    }
    uint64_t t = 0;
    for (size_t k = 0; i + k < n; ++k) t |= (uint64_t)p[i + k] << (8 * k);
    h ^= t * 0x87C37B91114253D5ull;
    h ^= h >> 33; h *= 0xFF51AFD7ED558CCDull; h ^= h >> 33; h *= 0xC4CEB9FE1A85EC53ull; h ^= h >> 33;
    return h;
}

// bytes of one DXT/ATI level
inline uint32_t block_bytes(uint32_t f)
{
    return f == fourcc("DXT1") || f == fourcc("ATI1") ? 8 : 16;
}
inline uint32_t level_bytes(uint32_t f, uint32_t w, uint32_t h)
{
    return ((w + 3) / 4) * ((h + 3) / 4) * block_bytes(f);
}
inline bool is_block_format(uint32_t f)
{
    return f == fourcc("DXT1") || f == fourcc("DXT2") || f == fourcc("DXT3") || f == fourcc("DXT4") || f == fourcc("DXT5") ||
           f == fourcc("ATI1") || f == fourcc("ATI2");
}

// DXT/ATI blocks -> RGBA8 (byte order R, G, B, A), cropped to w x h. ATI1/ATI2 land in red (and green).
inline void decode(uint32_t f, const uint8_t* src, size_t srclen, uint32_t w, uint32_t h, uint32_t src_row, uint8_t* out)
{
    bool bc1 = f == fourcc("DXT1"), bc2 = f == fourcc("DXT2") || f == fourcc("DXT3"), bc4 = f == fourcc("ATI1"),
         bc5 = f == fourcc("ATI2");
    uint32_t bb = bc1 || bc4 ? 8 : 16;
    uint8_t pal[16], alpha[16], red[16], green[16];
    auto ramp = [](const uint8_t* s, uint8_t* dst) {
        uint32_t a0 = s[0], a1 = s[1], lv[8] = {a0, a1, 0, 0, 0, 0, 0, 0};
        if (a0 > a1) for (int i = 1; i < 7; ++i) lv[i + 1] = ((7 - i) * a0 + i * a1 + 3) / 7;
        else { for (int i = 1; i < 5; ++i) lv[i + 1] = ((5 - i) * a0 + i * a1 + 2) / 5; lv[6] = 0; lv[7] = 255; }
        uint64_t bits = 0;
        for (int i = 0; i < 6; ++i) bits |= (uint64_t)s[2 + i] << (8 * i);
        for (int i = 0; i < 16; ++i) dst[i] = (uint8_t)lv[(bits >> (3 * i)) & 7];
    };
    for (uint32_t by = 0; by < h; by += 4)
        for (uint32_t bx = 0; bx < w; bx += 4)
        {
            size_t o = (size_t)(by >> 2) * src_row + (bx >> 2) * bb;
            if (o + bb > srclen) continue;
            const uint8_t* s = src + o;
            const uint8_t* col = nullptr;
            if (bc4) ramp(s, red);
            else if (bc5) { ramp(s, red); ramp(s + 8, green); }
            else if (bc1) col = s;
            else
            {
                col = s + 8;
                if (bc2) for (int i = 0; i < 16; ++i) alpha[i] = (uint8_t)(((s[i >> 1] >> ((i & 1) * 4)) & 15) * 17);
                else ramp(s, alpha);
            }
            uint32_t idx = 0;
            if (col)
            {
                uint32_t c0 = col[0] | (col[1] << 8), c1 = col[2] | (col[3] << 8);
                uint32_t r0 = (c0 >> 11) * 255 / 31, g0 = ((c0 >> 5) & 63) * 255 / 63, b0 = (c0 & 31) * 255 / 31;
                uint32_t r1 = (c1 >> 11) * 255 / 31, g1 = ((c1 >> 5) & 63) * 255 / 63, b1 = (c1 & 31) * 255 / 31;
                uint8_t p[16] = {(uint8_t)r0, (uint8_t)g0, (uint8_t)b0, 255, (uint8_t)r1, (uint8_t)g1, (uint8_t)b1, 255};
                if (!bc1 || c0 > c1)
                {
                    p[8] = (uint8_t)((2 * r0 + r1) / 3); p[9] = (uint8_t)((2 * g0 + g1) / 3); p[10] = (uint8_t)((2 * b0 + b1) / 3); p[11] = 255;
                    p[12] = (uint8_t)((r0 + 2 * r1) / 3); p[13] = (uint8_t)((g0 + 2 * g1) / 3); p[14] = (uint8_t)((b0 + 2 * b1) / 3); p[15] = 255;
                }
                else
                {
                    p[8] = (uint8_t)((r0 + r1) / 2); p[9] = (uint8_t)((g0 + g1) / 2); p[10] = (uint8_t)((b0 + b1) / 2); p[11] = 255;
                    p[12] = p[13] = p[14] = p[15] = 0;                  // BC1 three-colour mode: transparent black
                }
                memcpy(pal, p, 16);
                idx = col[4] | (col[5] << 8) | (col[6] << 16) | ((uint32_t)col[7] << 24);
            }
            for (uint32_t py = 0; py < 4 && by + py < h; ++py)
                for (uint32_t px = 0; px < 4 && bx + px < w; ++px)
                {
                    uint32_t i = py * 4 + px;
                    uint8_t* d = out + ((size_t)(by + py) * w + bx + px) * 4;
                    if (col)
                    {
                        uint32_t c = ((idx >> (i * 2)) & 3) * 4;
                        d[0] = pal[c]; d[1] = pal[c + 1]; d[2] = pal[c + 2]; d[3] = bc1 ? pal[c + 3] : alpha[i];
                    }
                    else { d[0] = red[i]; d[1] = bc5 ? green[i] : 0; d[2] = 0; d[3] = 255; }
                }
        }
}

}  // namespace texpack
