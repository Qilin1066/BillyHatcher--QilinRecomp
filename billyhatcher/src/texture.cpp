// Textures from guest memory (texture.hpp).
//
// The formats, tiling and colour expansions are the hardware's, as YAGCD
// and Dolphin's TextureDecoder_Generic.cpp document them: 8x8, 8x4 or 4x4
// tiles of 32 bytes (RGBA8: 64, in two halves, AR then GB); 4-bit, 8-bit
// and 14-bit indices into a palette in TMEM; CMPR as 2x2 DXT1-like blocks
// with the console's own blends.
#include "pack_names.hpp"
#include "texture.hpp"
#include "os.hpp"
#include "recorder.hpp"
#include "qilin/rt/memory_fault.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <new>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <tuple>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "hash_bytes.hpp"
#include "priority.hpp"
#include "qilin/host/image.hpp"
#include "qilin/path.hpp"
#include "qilin/rt/system.hpp"
#include "qilin/rt/thread.hpp"

namespace billy::gx {
namespace rt = qilin::rt;

namespace {

// TMEM: 1 MB. Palettes in its upper half (their registers count from 0x80000, in 512-byte units, as
// GX's TLUT regions do), and what GXPreLoadEntireTexture puts anywhere in it.
uint8_t g_tmem[1024 * 1024];
constexpr uint32_t kTlutBase = 0x80000u;
// Preloaded textures' cache keys: an address no texture in memory has, with the even bank's place.
constexpr uint32_t kPreloadedKey = 0xF0000000u;

constexpr uint8_t c3(unsigned v) { return static_cast<uint8_t>((v << 5) | (v << 2) | (v >> 1)); }
constexpr uint8_t c4(unsigned v) { return static_cast<uint8_t>(v * 17); }
constexpr uint8_t c5(unsigned v) { return static_cast<uint8_t>((v << 3) | (v >> 2)); }
constexpr uint8_t c6(unsigned v) { return static_cast<uint8_t>((v << 2) | (v >> 4)); }

void put(uint8_t* p, unsigned r, unsigned g, unsigned b, unsigned a) {
    p[0] = static_cast<uint8_t>(r);
    p[1] = static_cast<uint8_t>(g);
    p[2] = static_cast<uint8_t>(b);
    p[3] = static_cast<uint8_t>(a);
}
void rgb565(uint8_t* p, uint16_t v) { put(p, c5(v >> 11), c6((v >> 5) & 63), c5(v & 31), 255); }
void rgb5a3(uint8_t* p, uint16_t v) {
    if (v & 0x8000) put(p, c5((v >> 10) & 31), c5((v >> 5) & 31), c5(v & 31), 255);
    else put(p, c4((v >> 8) & 15), c4((v >> 4) & 15), c4(v & 15), c3((v >> 12) & 7));
}
void ia8(uint8_t* p, uint8_t a, uint8_t i) { put(p, i, i, i, a); }
void palette(uint8_t* p, const uint8_t* tlut, unsigned index, unsigned format) {
    const uint8_t* e = tlut + 2 * index;
    const uint16_t v = static_cast<uint16_t>((e[0] << 8) | e[1]);
    switch (format) {
        case 0: ia8(p, e[0], e[1]); break;
        case 1: rgb565(p, v); break;
        default: rgb5a3(p, v); break;
    }
}


// (Below: sixteen texels, a tile's 32 bytes, to four rows of four pixels.)
template<bool HasAlpha> void decode_rgb16_tile(const uint8_t* src, uint8_t* dst, size_t pitch);
void decode_ia8_tile(const uint8_t* src, uint8_t* dst, size_t pitch);

// Expand the TLUT once, then write RGBA pixels with a single indexed copy.
// A clipped tile still advances by the full encoded row width.
template<bool FourBit>
void decode_indexed(const uint8_t* src, uint32_t w, uint32_t h, const uint8_t* tlut,
                    unsigned tf, uint8_t* out) {
    constexpr unsigned kEntries = FourBit ? 16 : 256;
    constexpr unsigned kTileHeight = FourBit ? 8 : 4;
    constexpr unsigned kSourcePitch = FourBit ? 4 : 8;
    uint8_t rgba[kEntries][4];
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
    const auto expand = tf == 0 ? decode_ia8_tile : tf == 1 ? decode_rgb16_tile<false> : decode_rgb16_tile<true>;
    for (unsigned i = 0; i < kEntries; i += 16) expand(tlut + 2 * i, rgba[i], 16);  // (its entries are texels of those formats)
#else
    for (unsigned i = 0; i < kEntries; ++i) palette(rgba[i], tlut, i, tf);
#endif

    const size_t pitch = size_t(w) * 4;
    for (uint32_t y0 = 0; y0 < h; y0 += kTileHeight) {
        const unsigned rows = std::min(h - y0, kTileHeight);
        for (uint32_t x0 = 0; x0 < w; x0 += 8, src += 32) {
            const unsigned columns = std::min(w - x0, 8u);
            for (unsigned y = 0; y < rows; ++y) {
                const uint8_t* row = src + y * kSourcePitch;
                uint8_t* dst = out + (size_t(y0) + y) * pitch + size_t(x0) * 4;
                if constexpr (FourBit) {
                    unsigned x = 0;
                    for (; x + 1 < columns; x += 2) {
                        const uint8_t pair = row[x / 2];
                        std::memcpy(dst + x * 4, rgba[pair >> 4], 4);
                        std::memcpy(dst + x * 4 + 4, rgba[pair & 15], 4);
                    }
                    if (x < columns) std::memcpy(dst + x * 4, rgba[row[x / 2] >> 4], 4);
                } else {
                    for (unsigned x = 0; x < columns; ++x) std::memcpy(dst + x * 4, rgba[row[x]], 4);
                }
            }
        }
    }
}

#if defined(__aarch64__) || defined(_M_ARM64)
constexpr auto kCmprRowOrder = [] {
    std::array<std::array<uint8_t, 16>, 256> order{};
    for (unsigned indices = 0; indices < order.size(); ++indices)
        for (unsigned pixel = 0; pixel < 4; ++pixel)
            for (unsigned channel = 0; channel < 4; ++channel)
                order[indices][4 * pixel + channel] = uint8_t(4 * ((indices >> (6 - 2 * pixel)) & 3) + channel);
    return order;
}();
#endif

void decode_cmpr(const uint8_t* src, uint32_t w, uint32_t h, uint8_t* out) {
    static_assert(std::endian::native == std::endian::little);
    constexpr uint32_t kAlpha = 0xFF000000u;
    const size_t pitch = size_t(w) * 4;
    const auto expand = [](unsigned v) {
        return uint32_t(c5(v >> 11)) | (uint32_t(c6((v >> 5) & 63)) << 8) | (uint32_t(c5(v & 31)) << 16);
    };
    // Red and blue have room for their weighted sums in independent lanes.
    const auto mix = [](uint32_t a, uint32_t b, unsigned wa, unsigned wb, unsigned shift) {
        constexpr uint32_t kRB = 0x00FF00FFu, kG = 0x0000FF00u;
        const uint32_t rb = ((a & kRB) * wa + (b & kRB) * wb) >> shift;
        const uint32_t g = ((a & kG) * wa + (b & kG) * wb) >> shift;
        return (rb & kRB) | (g & kG);
    };
    for (uint32_t ty = 0; ty < h; ty += 8) {
        for (uint32_t tx = 0; tx < w; tx += 8, src += 32) {
            for (unsigned b = 0; b < 4; ++b) {
                const uint32_t bx = tx + (b & 1) * 4, by = ty + (b >> 1) * 4;
                if (bx >= w || by >= h) continue;
                const uint8_t* block = src + b * 8;
                const unsigned v0 = (block[0] << 8) | block[1], v1 = (block[2] << 8) | block[3];
                const uint32_t a = expand(v0), c = expand(v1);
                uint32_t colors[4] = {a | kAlpha, c | kAlpha, 0, 0};
                if (v0 > v1) {
                    colors[2] = mix(a, c, 5, 3, 3) | kAlpha;
                    colors[3] = mix(a, c, 3, 5, 3) | kAlpha;
                } else {
                    colors[3] = mix(a, c, 1, 1, 1);  // transparent, with the same RGB as index 2
                    colors[2] = colors[3] | kAlpha;
                }

                const unsigned rows = std::min(h - by, 4u), columns = std::min(w - bx, 4u);
#if defined(__aarch64__) || defined(_M_ARM64)
                const uint8x16_t table = vld1q_u8(reinterpret_cast<const uint8_t*>(colors));
#elif defined(__x86_64__) || defined(_M_X64)
                // An index's two bits as masks choose by exclusive or: low takes colour 0 to 1, high 0 to 2, both on to 3.
                const __m128i first = _mm_set1_epi32(int(colors[0])), low_turns = _mm_set1_epi32(int(colors[0] ^ colors[1])),
                              high_turns = _mm_set1_epi32(int(colors[0] ^ colors[2])),
                              both_turn = _mm_set1_epi32(int(colors[0] ^ colors[1] ^ colors[2] ^ colors[3]));
                const __m128i low_bit = _mm_setr_epi32(0x40, 0x10, 0x04, 0x01), high_bit = _mm_setr_epi32(0x80, 0x20, 0x08, 0x02);
#endif
                for (unsigned y = 0; y < rows; ++y) {
                    uint8_t* dst = out + (size_t(by) + y) * pitch + size_t(bx) * 4;
                    const unsigned indices = block[4 + y];
                    if (columns == 4) {
#if defined(__aarch64__) || defined(_M_ARM64)
                        vst1q_u8(dst, vqtbl1q_u8(table, vld1q_u8(kCmprRowOrder[indices].data())));
#elif defined(__x86_64__) || defined(_M_X64)
                        const __m128i v = _mm_set1_epi32(int(indices));
                        const __m128i low = _mm_cmpeq_epi32(_mm_and_si128(v, low_bit), low_bit), high = _mm_cmpeq_epi32(_mm_and_si128(v, high_bit), high_bit);
                        const __m128i turned = _mm_xor_si128(_mm_xor_si128(_mm_and_si128(low, low_turns), _mm_and_si128(high, high_turns)),
                                                             _mm_and_si128(_mm_and_si128(low, high), both_turn));
                        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), _mm_xor_si128(first, turned));
#else
                        const uint32_t row[] = {colors[indices >> 6], colors[(indices >> 4) & 3],
                                                colors[(indices >> 2) & 3], colors[indices & 3]};
                        std::memcpy(dst, row, sizeof row);
#endif
                    } else {
                        for (unsigned x = 0; x < columns; ++x)
                            std::memcpy(dst + x * 4, &colors[(indices >> (6 - 2 * x)) & 3], 4);
                    }
                }
            }
        }
    }
}

// A full RGBA8 tile stores the AR and GB byte pairs in separate planes.
// Interleave them in four-pixel rows, matching the host RGBA byte order.
void decode_rgba8_tile(const uint8_t* src, uint8_t* dst, size_t pitch) {
#if defined(__x86_64__) || defined(_M_X64)
    for (unsigned y = 0; y < 4; y += 2) {
        const __m128i ar = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + y * 8));
        const __m128i gb = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + 32 + y * 8));
        const __m128i rg = _mm_or_si128(_mm_srli_epi16(ar, 8), _mm_slli_epi16(gb, 8));
        const __m128i ba = _mm_or_si128(_mm_srli_epi16(gb, 8), _mm_slli_epi16(ar, 8));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + y * pitch), _mm_unpacklo_epi16(rg, ba));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + (y + 1) * pitch), _mm_unpackhi_epi16(rg, ba));
    }
#elif defined(__aarch64__) || defined(_M_ARM64)
    static constexpr uint8_t kOrder[] = {1, 8, 9, 0, 3, 10, 11, 2, 5, 12, 13, 4, 7, 14, 15, 6};
    const uint8x16_t order = vld1q_u8(kOrder);
    for (unsigned y = 0; y < 4; ++y) {
        const uint8x16_t planes = vcombine_u8(vld1_u8(src + y * 8), vld1_u8(src + 32 + y * 8));
        vst1q_u8(dst + y * pitch, vqtbl1q_u8(planes, order));
    }
#else
    for (unsigned y = 0; y < 4; ++y) {
        for (unsigned x = 0; x < 4; ++x) {
            const unsigned i = y * 8 + x * 2;
            put(dst + y * pitch + x * 4, src[i + 1], src[32 + i], src[33 + i], src[i]);
        }
    }
#endif
}

#if defined(__x86_64__) || defined(_M_X64)
// Decode eight big-endian RGB565 or RGB5A3 texels into two RGBA8 rows.
template<bool HasAlpha>
void decode_rgb16_tile(const uint8_t* src, uint8_t* dst, size_t pitch) {
    const auto expand5 = [](__m128i v) {
        v = _mm_and_si128(v, _mm_set1_epi16(31));
        return _mm_or_si128(_mm_slli_epi16(v, 3), _mm_srli_epi16(v, 2));
    };
    const auto expand4 = [](__m128i v) {
        return _mm_mullo_epi16(_mm_and_si128(v, _mm_set1_epi16(15)), _mm_set1_epi16(17));
    };
    const auto pair = [](__m128i low, __m128i high) { return _mm_or_si128(low, _mm_slli_epi16(high, 8)); };
    const auto select = [](__m128i mask, __m128i a, __m128i b) {
        return _mm_or_si128(_mm_and_si128(mask, a), _mm_andnot_si128(mask, b));
    };
    const __m128i opaque = _mm_set1_epi16(255);
    for (unsigned y = 0; y < 4; y += 2) {
        const __m128i raw = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + y * 8));
        const __m128i v = _mm_or_si128(_mm_slli_epi16(raw, 8), _mm_srli_epi16(raw, 8));
        __m128i rg, ba;
        if constexpr (HasAlpha) {
            const __m128i rgb555 = _mm_srai_epi16(v, 15);
            const __m128i a3 = _mm_and_si128(_mm_srli_epi16(v, 12), _mm_set1_epi16(7));
            const __m128i alpha = _mm_or_si128(_mm_mullo_epi16(a3, _mm_set1_epi16(36)), _mm_srli_epi16(a3, 1));
            rg = select(rgb555, pair(expand5(_mm_srli_epi16(v, 10)), expand5(_mm_srli_epi16(v, 5))),
                        pair(expand4(_mm_srli_epi16(v, 8)), expand4(_mm_srli_epi16(v, 4))));
            ba = select(rgb555, pair(expand5(v), opaque), pair(expand4(v), alpha));
        } else {
            const __m128i g6 = _mm_and_si128(_mm_srli_epi16(v, 5), _mm_set1_epi16(63));
            const __m128i green = _mm_or_si128(_mm_slli_epi16(g6, 2), _mm_srli_epi16(g6, 4));
            rg = pair(expand5(_mm_srli_epi16(v, 11)), green);
            ba = pair(expand5(v), opaque);
        }
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + y * pitch), _mm_unpacklo_epi16(rg, ba));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + (y + 1) * pitch), _mm_unpackhi_epi16(rg, ba));
    }
}
#elif defined(__aarch64__) || defined(_M_ARM64)
template<bool HasAlpha>
void decode_rgb16_tile(const uint8_t* src, uint8_t* dst, size_t pitch) {
    const auto expand5 = [](uint16x8_t v) {
        v = vandq_u16(v, vdupq_n_u16(31));
        return vorrq_u16(vshlq_n_u16(v, 3), vshrq_n_u16(v, 2));
    };
    const auto expand4 = [](uint16x8_t v) {
        return vmulq_n_u16(vandq_u16(v, vdupq_n_u16(15)), 17);
    };
    const auto pair = [](uint16x8_t low, uint16x8_t high) { return vsliq_n_u16(low, high, 8); };
    const uint16x8_t opaque = vdupq_n_u16(255);
    for (unsigned y = 0; y < 4; y += 2) {
        const uint16x8_t v = vreinterpretq_u16_u8(vrev16q_u8(vld1q_u8(src + y * 8)));
        uint16x8_t rg, ba;
        if constexpr (HasAlpha) {
            const uint16x8_t rgb555 = vcgeq_u16(v, vdupq_n_u16(0x8000));
            const uint16x8_t a3 = vandq_u16(vshrq_n_u16(v, 12), vdupq_n_u16(7));
            const uint16x8_t alpha = vorrq_u16(vmulq_n_u16(a3, 36), vshrq_n_u16(a3, 1));
            rg = vbslq_u16(rgb555, pair(expand5(vshrq_n_u16(v, 10)), expand5(vshrq_n_u16(v, 5))),
                           pair(expand4(vshrq_n_u16(v, 8)), expand4(vshrq_n_u16(v, 4))));
            ba = vbslq_u16(rgb555, pair(expand5(v), opaque), pair(expand4(v), alpha));
        } else {
            const uint16x8_t g6 = vandq_u16(vshrq_n_u16(v, 5), vdupq_n_u16(63));
            const uint16x8_t green = vorrq_u16(vshlq_n_u16(g6, 2), vshrq_n_u16(g6, 4));
            rg = pair(expand5(vshrq_n_u16(v, 11)), green);
            ba = pair(expand5(v), opaque);
        }
        const uint16x8x2_t rows = vzipq_u16(rg, ba);
        vst1q_u8(dst + y * pitch, vreinterpretq_u8_u16(rows.val[0]));
        vst1q_u8(dst + (y + 1) * pitch, vreinterpretq_u8_u16(rows.val[1]));
    }
}
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
// These intensity formats share the three colour channels. Keep their
// expansion and interleaving in registers until the destination row is written.
uint8x8_t expand_nibbles(uint8x8_t v) { return vorr_u8(v, vshl_n_u8(v, 4)); }
void store_intensity(uint8_t* dst, uint8x8_t intensity, uint8x8_t alpha) {
    const uint8x8x4_t rgba{{intensity, intensity, intensity, alpha}};
    vst4_u8(dst, rgba);
}

void decode_i4_tile(const uint8_t* src, uint8_t* dst, size_t pitch) {
    for (unsigned y = 0; y < 8; y += 2) {
        const uint8x8_t packed = vld1_u8(src + y * 4);
        const uint8x8x2_t rows = vzip_u8(vshr_n_u8(packed, 4), vand_u8(packed, vdup_n_u8(15)));
        for (unsigned r = 0; r < 2; ++r) {
            const uint8x8_t v = expand_nibbles(rows.val[r]);
            store_intensity(dst + (y + r) * pitch, v, v);
        }
    }
}

template<bool HasAlpha>
void decode_i8_ia4_tile(const uint8_t* src, uint8_t* dst, size_t pitch) {
    for (unsigned y = 0; y < 4; ++y) {
        const uint8x8_t row = vld1_u8(src + y * 8);
        if constexpr (HasAlpha) {
            const uint8x8_t v = expand_nibbles(vand_u8(row, vdup_n_u8(15)));
            const uint8x8_t a = expand_nibbles(vshr_n_u8(row, 4));
            store_intensity(dst + y * pitch, v, a);
        } else {
            store_intensity(dst + y * pitch, row, row);
        }
    }
}

void decode_ia8_tile(const uint8_t* src, uint8_t* dst, size_t pitch) {
    static constexpr uint8_t kOrder[] = {1, 1, 1, 0, 3, 3, 3, 2, 5, 5, 5, 4, 7, 7, 7, 6};
    const uint8x16_t order = vld1q_u8(kOrder);
    for (unsigned y = 0; y < 4; ++y) {
        const uint8x8_t row = vld1_u8(src + y * 8);
        const uint8x16_t input = vcombine_u8(row, row);
        vst1q_u8(dst + y * pitch, vqtbl1q_u8(input, order));
    }
}
#endif

#if defined(__x86_64__) || defined(_M_X64)
// The same with SSE2: sixteen intensities and alphas to four registers of pixels (i i i a).
void store_intensities(uint8_t* first, uint8_t* second, __m128i intensity, __m128i alpha) {
    const __m128i ii_low = _mm_unpacklo_epi8(intensity, intensity), ia_low = _mm_unpacklo_epi8(intensity, alpha);
    const __m128i ii_high = _mm_unpackhi_epi8(intensity, intensity), ia_high = _mm_unpackhi_epi8(intensity, alpha);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(first), _mm_unpacklo_epi16(ii_low, ia_low));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(first + 16), _mm_unpackhi_epi16(ii_low, ia_low));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(second), _mm_unpacklo_epi16(ii_high, ia_high));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(second + 16), _mm_unpackhi_epi16(ii_high, ia_high));
}
// Nibbles in the low half of each byte to bytes (v * 17).
__m128i expand_nibbles(__m128i v) { return _mm_or_si128(v, _mm_slli_epi16(v, 4)); }

void decode_i4_tile(const uint8_t* src, uint8_t* dst, size_t pitch) {
    const __m128i low = _mm_set1_epi8(15);
    for (unsigned y = 0; y < 8; y += 4) {
        const __m128i packed = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + y * 4));
        const __m128i left = expand_nibbles(_mm_and_si128(_mm_srli_epi16(packed, 4), low)), right = expand_nibbles(_mm_and_si128(packed, low));
        const __m128i a = _mm_unpacklo_epi8(left, right), b = _mm_unpackhi_epi8(left, right);
        store_intensities(dst + y * pitch, dst + (y + 1) * pitch, a, a);
        store_intensities(dst + (y + 2) * pitch, dst + (y + 3) * pitch, b, b);
    }
}

template<bool HasAlpha>
void decode_i8_ia4_tile(const uint8_t* src, uint8_t* dst, size_t pitch) {
    const __m128i low = _mm_set1_epi8(15);
    for (unsigned y = 0; y < 4; y += 2) {
        const __m128i rows = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + y * 8));
        if constexpr (HasAlpha)
            store_intensities(dst + y * pitch, dst + (y + 1) * pitch, expand_nibbles(_mm_and_si128(rows, low)),
                              expand_nibbles(_mm_and_si128(_mm_srli_epi16(rows, 4), low)));
        else store_intensities(dst + y * pitch, dst + (y + 1) * pitch, rows, rows);
    }
}

void decode_ia8_tile(const uint8_t* src, uint8_t* dst, size_t pitch) {
    for (unsigned y = 0; y < 4; y += 2) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + y * 8));  // alpha, intensity
        const __m128i i = _mm_srli_epi16(v, 8), ii = _mm_or_si128(i, _mm_slli_epi16(i, 8));
        const __m128i ia = _mm_or_si128(i, _mm_slli_epi16(v, 8));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + y * pitch), _mm_unpacklo_epi16(ii, ia));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + (y + 1) * pitch), _mm_unpackhi_epi16(ii, ia));
    }
}
#endif

struct Layout {
    unsigned bw, bh, block;  // tile size in pixels, bytes per tile
};
Layout layout(unsigned format) {
    switch (format) {
        case 0: case 8: case 14: return {8, 8, 32};  // I4, C4, CMPR
        case 1: case 2: case 9: return {8, 4, 32};   // I8, IA4, C8
        case 6: return {4, 4, 64};                   // RGBA8
        default: return {4, 4, 32};                  // IA8, RGB565, RGB5A3, C14X2
    }
}

}  // namespace

uint32_t texture_bytes(unsigned format, uint32_t w, uint32_t h) {
    const Layout l = layout(format);  // (tiles of 4 or 8: shifts, not divisions, for every mip level of every lookup)
    const unsigned sx = l.bw == 8 ? 3 : 2, sy = l.bh == 8 ? 3 : 2;
    return ((w + l.bw - 1) >> sx) * ((h + l.bh - 1) >> sy) * l.block;
}

void decode_texture(unsigned format, const uint8_t* src, uint32_t w, uint32_t h, const uint8_t* tlut, unsigned tf,
                    uint8_t* out) {
    if (format == 14) return decode_cmpr(src, w, h, out);
    // Small mips can decode directly without paying to expand a whole palette.
    const uint64_t pixels = uint64_t(w) * h;
    if (format == 8 && pixels >= 64) return decode_indexed<true>(src, w, h, tlut, tf, out);
    if (format == 9 && pixels >= 1024) return decode_indexed<false>(src, w, h, tlut, tf, out);
    const Layout l = layout(format);
    const uint32_t tiles_x = (w + l.bw - 1) / l.bw, tiles_y = (h + l.bh - 1) / l.bh;
    const auto px = [&](uint32_t x, uint32_t y) -> uint8_t* {
        static uint8_t sink[4];
        return (x < w && y < h) ? out + (size_t(y) * w + x) * 4 : sink;
    };
    for (uint32_t ty = 0; ty < tiles_y; ++ty)
        for (uint32_t tx = 0; tx < tiles_x; ++tx, src += l.block) {
            const uint32_t x0 = tx * l.bw, y0 = ty * l.bh;
            switch (format) {
                case 0:  // I4
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
                    if (w - x0 >= 8 && h - y0 >= 8) {
                        decode_i4_tile(src, px(x0, y0), size_t(w) * 4);
                        break;
                    }
#endif
                    for (unsigned i = 0; i < 64; ++i) {
                        const unsigned v = (src[i / 2] >> ((i & 1) ? 0 : 4)) & 15;
                        put(px(x0 + i % 8, y0 + i / 8), c4(v), c4(v), c4(v), c4(v));
                    }
                    break;
                case 1:  // I8
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
                    if (w - x0 >= 8 && h - y0 >= 4) {
                        decode_i8_ia4_tile<false>(src, px(x0, y0), size_t(w) * 4);
                        break;
                    }
#endif
                    for (unsigned i = 0; i < 32; ++i) put(px(x0 + i % 8, y0 + i / 8), src[i], src[i], src[i], src[i]);
                    break;
                case 2:  // IA4: alpha in the high nibble
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
                    if (w - x0 >= 8 && h - y0 >= 4) {
                        decode_i8_ia4_tile<true>(src, px(x0, y0), size_t(w) * 4);
                        break;
                    }
#endif
                    for (unsigned i = 0; i < 32; ++i) {
                        const uint8_t a = c4(src[i] >> 4), v = c4(src[i] & 15);
                        put(px(x0 + i % 8, y0 + i / 8), v, v, v, a);
                    }
                    break;
                case 3:  // IA8: alpha, then intensity
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
                    if (w - x0 >= 4 && h - y0 >= 4) {
                        decode_ia8_tile(src, px(x0, y0), size_t(w) * 4);
                        break;
                    }
#endif
                    for (unsigned i = 0; i < 16; ++i) ia8(px(x0 + i % 4, y0 + i / 4), src[2 * i], src[2 * i + 1]);
                    break;
                case 4:  // RGB565
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
                    if (w - x0 >= 4 && h - y0 >= 4) {
                        decode_rgb16_tile<false>(src, px(x0, y0), size_t(w) * 4);
                        break;
                    }
#endif
                    for (unsigned i = 0; i < 16; ++i) rgb565(px(x0 + i % 4, y0 + i / 4), uint16_t((src[2 * i] << 8) | src[2 * i + 1]));
                    break;
                case 5:  // RGB5A3
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
                    if (w - x0 >= 4 && h - y0 >= 4) {
                        decode_rgb16_tile<true>(src, px(x0, y0), size_t(w) * 4);
                        break;
                    }
#endif
                    for (unsigned i = 0; i < 16; ++i) rgb5a3(px(x0 + i % 4, y0 + i / 4), uint16_t((src[2 * i] << 8) | src[2 * i + 1]));
                    break;
                case 6:  // RGBA8: AR pairs, then GB pairs
                    if (w - x0 >= 4 && h - y0 >= 4) {
                        decode_rgba8_tile(src, px(x0, y0), size_t(w) * 4);
                        break;
                    }
                    for (unsigned i = 0; i < 16; ++i)
                        put(px(x0 + i % 4, y0 + i / 4), src[2 * i + 1], src[32 + 2 * i], src[32 + 2 * i + 1], src[2 * i]);
                    break;
                case 8:  // C4
                    for (unsigned i = 0; i < 64; ++i) palette(px(x0 + i % 8, y0 + i / 8), tlut, (src[i / 2] >> ((i & 1) ? 0 : 4)) & 15, tf);
                    break;
                case 9:  // C8
                    for (unsigned i = 0; i < 32; ++i) palette(px(x0 + i % 8, y0 + i / 8), tlut, src[i], tf);
                    break;
                case 10:  // C14X2
                    for (unsigned i = 0; i < 16; ++i) palette(px(x0 + i % 4, y0 + i / 4), tlut, ((src[2 * i] << 8) | src[2 * i + 1]) & 0x3FFF, tf);
                    break;
                default: {  // (7, 11-13, 15: none of GX's; reads as transparent black rather than stopping the game)
                    static bool said = false;
                    if (!said) said = true, rt::log("textures: format %u is not one of GX's: drawn transparent black", format);
                    for (uint32_t y = 0; y < l.bh; ++y)
                        for (uint32_t x = 0; x < l.bw; ++x) put(px(x0 + x, y0 + y), 0, 0, 0, 0);
                    break;
                }
            }
        }
}

// ---- texture memory watched for writes (texture.hpp's PageWatch)
//
// The fault handler finds the watch a faulting address is in among those started (a fixed table,
// read without locks: a handler may not allocate or block). For a write to a protected page it
// marks the page written, then makes it writable, both under the watch's spin lock, and the write
// is retried. Marking first means no write can land unseen: a write that doesn't fault comes after
// the mark. protect() takes the same lock, so a page is never protected between the two steps.
// The whole run of pages one protect() call protected (a texture) goes with its first fault, each
// page marked: a texture the CPU rewrites (a movie's frame, 140 pages) takes one fault, not one a
// page, and is made again as it would be for any one of them.
namespace {
constexpr unsigned kWatches = 4;
std::atomic<PageWatch*> g_watches[kWatches];

bool os_protect(uint8_t* p, size_t bytes, bool writable) {
#if defined(_WIN32)
    DWORD old;
    return VirtualProtect(p, bytes, writable ? PAGE_READWRITE : PAGE_READONLY, &old) != 0;
#else
    return mprotect(p, bytes, writable ? PROT_READ | PROT_WRITE : PROT_READ) == 0;
#endif
}

bool fault_ours(const void* address) {
    for (auto& w : g_watches)
        if (PageWatch* p = w.load(std::memory_order_acquire); p && p->fault(address)) return true;
    return false;
}

#if defined(_WIN32)
LONG CALLBACK on_access_violation(EXCEPTION_POINTERS* e) {
    const EXCEPTION_RECORD* r = e->ExceptionRecord;
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2 && r->ExceptionInformation[0] == 1 &&
        fault_ours(reinterpret_cast<const void*>(r->ExceptionInformation[1])))
        return EXCEPTION_CONTINUE_EXECUTION;
    return EXCEPTION_CONTINUE_SEARCH;  // (report.cpp's crash report, in the end)
}
#else
struct sigaction g_old_segv, g_old_bus;
void on_fault(int sig, siginfo_t* info, void* context) {
    // Only a refused store: a jump into watched memory or a misaligned atomic there is a crash, and was made again without end.
    if (rt::write_refused(sig, info, context) && fault_ours(info->si_addr)) return;
    // Not ours: whatever handled it before (report.cpp's crash report), or the default.
    const struct sigaction& old = sig == SIGBUS ? g_old_bus : g_old_segv;
    if ((old.sa_flags & SA_SIGINFO) && old.sa_sigaction) return old.sa_sigaction(sig, info, context);
    if (old.sa_handler != SIG_DFL && old.sa_handler != SIG_IGN) return old.sa_handler(sig);
    signal(sig, SIG_DFL);  // (returning runs the access again, which now ends the program)
}
#endif

bool install_handler() {
    static const bool installed = [] {
#if defined(_WIN32)
        return AddVectoredExceptionHandler(1, on_access_violation) != nullptr;
#else
        struct sigaction sa;
        std::memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = on_fault;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        return sigaction(SIGSEGV, &sa, &g_old_segv) == 0 && sigaction(SIGBUS, &sa, &g_old_bus) == 0;
#endif
    }();
    return installed;
}

constexpr bool kSanitized =
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
    true;
#else
    false;
#endif
#else
    false;
#endif

// One page of its own, protected and written: whether the handler sees it and lets the write on.
bool self_test() {
    const size_t page = PageWatch::page_size();
#if defined(_WIN32)
    auto* p = static_cast<uint8_t*>(VirtualAlloc(nullptr, page, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
#else
    void* m = mmap(nullptr, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    auto* p = m == MAP_FAILED ? nullptr : static_cast<uint8_t*>(m);
#endif
    if (!p) return false;
    bool ok = false;
    {
        PageWatch w;
        if (w.start(p, page)) {
            const uint64_t mark = w.protect(p, page);
            *reinterpret_cast<volatile uint8_t*>(p + 7) = 0x5A;
            ok = w.written_since(p, page, mark) && w.faults() == 1 && p[7] == 0x5A;
            w.stop();
        }
    }
#if defined(_WIN32)
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, page);
#endif
    return ok;
}
}  // namespace

size_t PageWatch::page_size() {
    static const size_t size = [] {
#if defined(_WIN32)
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        return size_t(si.dwPageSize);
#else
        return size_t(sysconf(_SC_PAGESIZE));
#endif
    }();
    return size;
}

bool PageWatch::start(uint8_t* base, size_t bytes) {
    const size_t page = page_size();
    if (on() || kSanitized || !base || page == 0 || bytes == 0 || reinterpret_cast<uintptr_t>(base) % page || bytes % page) return false;
    if (!install_handler()) return false;
    pages_ = bytes / page, page_ = page;
    written_ = std::make_unique<std::atomic<uint64_t>[]>(pages_);
    protected_ = std::make_unique<std::atomic<uint8_t>[]>(pages_);
    run_ = std::make_unique<Run[]>(pages_);
    for (size_t i = 0; i < pages_; ++i) written_[i].store(0), protected_[i].store(0), run_[i] = {uint32_t(i), uint32_t(i)};
    for (auto& w : g_watches) {
        PageWatch* none = nullptr;
        if (w.compare_exchange_strong(none, this)) {
            base_ = base;
            return true;
        }
    }
    return false;  // (all in use)
}

// The watch's lock is taken in the fault handler too, so it spins. The thread that holds it may have
// lost its processor meanwhile (few cores, a busy machine): after a while of spinning the processor is
// given up, where each waiter burned its whole time slice. (Both calls may be made in the handler.)
void PageWatch::take_lock() {
    for (unsigned spins = 0; lock_.test_and_set(std::memory_order_acquire); ++spins) {
        if (spins < 256) continue;
#if defined(_WIN32)
        SwitchToThread();
#else
        sched_yield();
#endif
    }
}

void PageWatch::stop() {
    if (!on()) return;
    take_lock();
    os_protect(base_, pages_ * page_, true);
    for (size_t i = 0; i < pages_; ++i) protected_[i].store(0, std::memory_order_relaxed);
    lock_.clear(std::memory_order_release);
    for (auto& w : g_watches) {
        PageWatch* me = this;
        w.compare_exchange_strong(me, nullptr);
    }
    base_ = nullptr;
}

uint64_t PageWatch::protect(const uint8_t* p, size_t bytes) {
    const size_t first = size_t(p - base_) / page_, last = (size_t(p - base_) + std::max<size_t>(bytes, 1) - 1) / page_;
    take_lock();
    const uint64_t mark = ticks_.load(std::memory_order_relaxed);
    for (size_t i = first; i <= last && i < pages_;) {  // (runs of pages not yet protected, a call each)
        if (protected_[i].load(std::memory_order_relaxed)) {
            ++i;
            continue;
        }
        size_t end = i;
        const Run run{uint32_t(first), uint32_t(std::min(last, pages_ - 1))};
        while (end <= last && end < pages_ && !protected_[end].load(std::memory_order_relaxed))
            protected_[end].store(1, std::memory_order_relaxed), run_[end++] = run;
        if (!os_protect(base_ + i * page_, (end - i) * page_, false))
            rt::fatal(nullptr, "the texture cache can't write-protect guest memory (pages %zu-%zu): BILLY_TEXTURE_WATCH=0 hashes instead", i, end - 1);
        i = end;
    }
    lock_.clear(std::memory_order_release);
    return mark;
}

bool PageWatch::written_since(const uint8_t* p, size_t bytes, uint64_t mark) const {
    const size_t first = size_t(p - base_) / page_, last = (size_t(p - base_) + std::max<size_t>(bytes, 1) - 1) / page_;
    for (size_t i = first; i <= last && i < pages_; ++i)
        if (written_[i].load(std::memory_order_acquire) > mark) return true;
    return false;
}

bool PageWatch::fault(const void* address) {
    const auto* a = static_cast<const uint8_t*>(address);
    uint8_t* base = base_;
    if (!base || a < base || a >= base + pages_ * page_) return false;
    const size_t i = size_t(a - base) / page_;
    take_lock();
    if (protected_[i].load(std::memory_order_relaxed)) {
        // Marked first, then writable (see above): the page's run, each page of it still protected.
        const Run run = run_[i];
        const uint64_t tick = ticks_.fetch_add(1, std::memory_order_relaxed) + 1;
        for (size_t k = run.first; k <= run.last; ++k)
            if (protected_[k].load(std::memory_order_relaxed)) written_[k].store(tick, std::memory_order_release);
        faults_.fetch_add(1, std::memory_order_relaxed);
        seen_.fetch_add(1, std::memory_order_release);  // (after the marks, before the write can land)
        for (size_t k = run.first; k <= run.last; ++k) protected_[k].store(0, std::memory_order_relaxed);
        if (!os_protect(base + run.first * page_, (run.last - run.first + 1) * page_, true)) {
            lock_.clear(std::memory_order_release);
            return false;  // (the crash report then says where)
        }
    }
    lock_.clear(std::memory_order_release);
    return true;  // (made writable here, or by another thread's fault just before: the write goes on)
}

namespace {
// The texture cache's watch over MEM1, started at its first use (BILLY_TEXTURE_WATCH=0: never).
PageWatch g_watch;
bool watching() {
    static const bool on = [] {
        const char* e = std::getenv("BILLY_TEXTURE_WATCH");
        if (e && *e == '0') return false;
        if (!self_test()) {
            rt::log("textures: write protection can't be used here; textures are hashed again after each cache invalidation");
            return false;
        }
        if (!g_watch.start(rt::guest_ptr(0x80000000u), kMem1Size)) {
            rt::log("textures: guest memory can't be watched for writes; textures are hashed again after each cache invalidation");
            return false;
        }
        return true;
    }();
    return on;
}
}  // namespace

uint64_t texture_watch_faults() { return g_watch.faults(); }
bool texture_watch_on() { return watching(); }
uint64_t watch_guest(const uint8_t* p, size_t bytes) { return g_watch.protect(p, bytes); }
bool guest_written_since(const uint8_t* p, size_t bytes, uint64_t mark) { return g_watch.written_since(p, bytes, mark); }
uint64_t guest_writes_seen() { return g_watch.writes_seen(); }

namespace {


// Texture data hashed, by address and length. Watching (PageWatch), a hash
// holds until a page under the data is written. Else it holds until the GPU's
// texture cache is invalidated (BP 0x66) or the frame ends: the GPU keeps what
// it fetched until told to drop it, so a game that changes a texture in memory
// invalidates before drawing with it again, and until then the data the GPU
// would use is the data hashed.
struct Hashed {
    uint64_t hash, mark;  // mark: the watch's, when it was hashed
    uint64_t frame;       // last used (watching: kept ten seconds unused)
};
std::unordered_map<uint64_t, Hashed> g_hashed;
uint64_t g_hash_frame = 0;
uint64_t hash_texture(uint32_t address, const uint8_t* src, uint32_t bytes) {
    const uint64_t key = uint64_t(address) << 32 | bytes;
    const bool watch = watching();
    if (const auto it = g_hashed.find(key); it != g_hashed.end() && (!watch || !g_watch.written_since(src, bytes, it->second.mark))) {
        it->second.frame = g_hash_frame;
        return it->second.hash;
    }
    const uint64_t mark = watch ? g_watch.protect(src, bytes) : 0;  // (before reading: a write from now on is seen)
    recorder_stats().hashed_bytes.fetch_add(bytes, std::memory_order_relaxed);
    const uint64_t from = now_ns();
    const uint64_t h = hash_bytes(src, bytes);
    recorder_stats().hash_ns.fetch_add(now_ns() - from, std::memory_order_relaxed);
    g_hashed[key] = {h, mark, g_hash_frame};
    return h;
}

// `map`: the texture map it is for (0-7), for the report; 8: a palette load's source; 9: an EFB copy's
// destination; 10: a TMEM preload's source. Null, said once for each kind, where it isn't in memory (a
// texture object left over from a freed one): it is done without, as the console's GPU goes on (a
// texture reads as zeros). It ended the game.
const uint8_t* guest(uint32_t phys, uint32_t size, unsigned map) {
    const uint32_t a = phys & 0x03FFFFFFu;
    if (in_memory(a, size)) [[likely]] return rt::guest_ptr(0x80000000u | a);
    const uint32_t reg = map < 8 ? (map < 4 ? 0x94u : 0xB4u) + map % 4 : map == 8 ? 0x64u : map == 10 ? 0x60u : 0x4Bu;
    static std::atomic<uint32_t> said{0};
    if (const uint32_t kind = map < 8 ? 1u : 1u << map; said.fetch_or(kind) & kind) return nullptr;
    char from[96] = "unknown";
    if (g_bp_source) g_bp_source(reg, from, sizeof from);
    rt::log("textures: %s %u: %u bytes at %08X are outside MEM1 (BP %02X, written from %s): left out",
              map < 8 ? "texture map" : map == 8 ? "the palette load" : map == 10 ? "the TMEM preload" : "the memory under an EFB copy",
              map < 8 ? map : 0u, size, phys, reg, from);
    return nullptr;
}

using Key = std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint64_t>;  // address, format, w, h, levels, palette
struct Entry {
    int32_t id;
    uint64_t hash;
    uint64_t used;
    PackId pack{};         // its identity, when texture packs are on
    bool waiting = false;  // its replacement is pending or deferred
    size_t bytes = 0;      // decoded (RGBA8, every level)
};
std::map<Key, Entry> g_cache;
struct CopyEntry {
    int32_t id;
    uint32_t width, height;
    uint32_t bits;  // a texel's, in memory (copy_bits)
    uint64_t ram;  // a hash of the memory under it when it was made
    uint64_t used;
};
std::map<uint32_t, CopyEntry> g_copies;

// The answers given since what texture_for reads may last have changed (a cache invalidation, BP
// 0x66; a palette load; an EFB copy; a new frame: each a new epoch), by the map's registers, which
// are all the answer depends on besides: a frame's draws use a few dozen textures, each many times,
// and moving between them (a stage's frame: 300 lookups, a quarter of them new) shouldn't cost a
// lookup in the cache. A table of 256, by a hash of the registers; an entry of an older epoch is empty.
struct Memo {
    uint32_t regs[7];  // mode0, mode1, image0, image3, tlut, image1, image2 (where a preloaded texture is in TMEM)
    int32_t id;
    uint32_t w, h;
    uint64_t epoch;
};
Memo g_memo[256];
uint64_t g_epoch = 1;  // textures_epoch (the table's zeroed entries are of epoch 0)
void forget_memo() { ++g_epoch; }
int32_t g_next_id = 1;
uint64_t g_frame = 0;

// The bits a texel a copy of format `format` (Copy::format) writes to memory: R4 4; R8, RA4,
// A8, I8, G8, B8 8; RA8, RGB565, RGB5A3, RG8, GB8 16; RGBA8 32. 0: none known.
uint32_t copy_bits(uint32_t format) {
    switch (format & 0xFF) {
        case 0: return 4;
        case 1: case 2: case 7: case 8: case 9: case 10: return 8;
        case 3: case 4: case 5: case 11: case 12: return 16;
        case 6: return 32;
        default: return 0;
    }
}
// A texture format's bits a texel.
uint32_t texture_bits(unsigned format) { return texture_bytes(format, 8, 8) / 8; }

// The memory under a copy of `bits` a texel (copy_bits; 0: as 32), all of it: a write anywhere in
// it (the CPU's, a heap's reuse) is seen. Hashed as textures are, so with the page watch not again
// until those pages are written.
uint64_t ram_hash(uint32_t address, uint32_t w, uint32_t h, uint32_t bits) {
    const uint32_t n = texture_bytes(bits == 4 ? 0 : bits == 8 ? 1 : bits == 16 ? 3 : 6, w, h);
    const uint8_t* p = guest(address, n, 9);
    return p ? hash_texture(address, p, n) : 0;  // (no texture is found there either)
}

}  // namespace

// ---- texture packs (texture.hpp)
//
// The game's thread (the recorder's, which decodes) keeps what it knows of the packs in g_packs:
// the load folder's files by identity, what it has dumped, and the replacements read so far. The
// packs' thread (PackWorker) reads the load folder, reads and prepares replacements, and writes
// dumps; the two meet only under the worker's lock, at a decode that needs it and at a frame's end.

namespace {

static_assert(std::endian::native == std::endian::little, "pack_hash reads little-endian words: the names must be the same everywhere");

// The hash pack names are made of: their own, so that the cache's change check (hash_bytes) may change
// without renaming every pack's files. Four lanes of 8 bytes, as hash_bytes, then a full avalanche.
uint64_t pack_hash(const uint8_t* p, size_t n, uint64_t seed) {
    constexpr uint64_t m = 0x9FB21C651E98DF25ull;
    uint64_t a = seed ^ 0x243F6A8885A308D3ull, b = seed + 0x13198A2E03707344ull, c = ~seed ^ 0xA4093822299F31D0ull, d = seed * m + n;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t v[4];
        std::memcpy(v, p + i, 32);
        a = (a ^ v[0]) * m, a ^= a >> 29;
        b = (b ^ v[1]) * m, b ^= b >> 29;
        c = (c ^ v[2]) * m, c ^= c >> 29;
        d = (d ^ v[3]) * m, d ^= d >> 29;
    }
    uint64_t h = a ^ std::rotl(b, 16) ^ std::rotl(c, 32) ^ std::rotl(d, 48) ^ n;
    for (; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    h ^= h >> 33, h *= 0xFF51AFD7ED558CCDull, h ^= h >> 33, h *= 0xC4CEB9FE1A85EC53ull, h ^= h >> 33;  // (MurmurHash3's finaliser)
    return h;
}

constexpr const char* kFormatNames[16] = {"I4", "I8", "IA4", "IA8", "RGB565", "RGB5A3", "RGBA8", nullptr,
                                          "C4", "C8", "C14X2", nullptr, nullptr, nullptr, "CMPR", nullptr};
constexpr bool has_palette(unsigned format) { return format >= 8 && format <= 10; }

struct PackIdHash {
    size_t operator()(const PackId& id) const { return size_t(id.texture ^ std::rotl(id.palette, 21)); }
};
// A file in the load folder, with what tells an edit of it (reading the folder again: packs_end_frame).
struct PackFile {
    std::filesystem::path path;
    std::filesystem::file_time_type time{};
    uintmax_t size = 0;
    bool operator==(const PackFile&) const = default;
};
struct PackFiles : std::unordered_map<PackId, PackFile, PackIdHash> {
    bool foreign = false;  // some have the names of pack_names.hpp: textures are looked for by those too
};

// A replacement made ready: every level, the largest first.
struct Replacement {
    uint32_t width = 0, height = 0, levels = 1;
    int8_t lod_shift = 0;
    std::vector<uint8_t> rgba;
};

std::atomic<uint32_t> g_largest_texture{0};  // (set_largest_texture)

// For an odd extent, an output texel covers up to three input texels
// on each axis. Weigh fractional overlaps so the last row and column count.
void downsample_odd_level(const uint8_t* src, uint8_t* dst, uint32_t w, uint32_t h, uint32_t nw, uint32_t nh) {
    const uint64_t area = uint64_t{w} * h;
    for (uint32_t y = 0; y < nh; ++y) {
        const uint32_t top = y * h, bottom = top + h;
        for (uint32_t x = 0; x < nw; ++x) {
            const uint32_t left = x * w, right = left + w;
            std::array<uint64_t, 4> rgba{};
            for (uint32_t sy = top / nh; sy <= (bottom - 1) / nh; ++sy) {
                const uint32_t height = std::min(bottom, (sy + 1) * nh) - std::max(top, sy * nh);
                for (uint32_t sx = left / nw; sx <= (right - 1) / nw; ++sx) {
                    const uint32_t width = std::min(right, (sx + 1) * nw) - std::max(left, sx * nw);
                    const uint64_t weight = uint64_t{width} * height;
                    const uint8_t* pixel = src + (size_t(sy) * w + sx) * 4;
                    for (size_t channel = 0; channel < rgba.size(); ++channel)
                        rgba[channel] += weight * pixel[channel];
                }
            }
            uint8_t* pixel = dst + (size_t(y) * nw + x) * 4;
            for (size_t channel = 0; channel < rgba.size(); ++channel)
                pixel[channel] = static_cast<uint8_t>((rgba[channel] + area / 2) / area);
        }
    }
}

void downsample_level(const uint8_t* src, uint8_t* dst, uint32_t w, uint32_t h, uint32_t nw, uint32_t nh) {
    if ((w > 1 && w % 2) || (h > 1 && h % 2)) {
        downsample_odd_level(src, dst, w, h, nw, nh);
        return;
    }
    // Two pixels by two (a pack's 4K texture has 22 million of them to go through), four at a time.
    uint32_t together = 0;
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
    if (w > 1 && h > 1) together = nw & ~3u;
    for (uint32_t y = 0; together && y < nh; ++y) {
        const uint8_t* const upper = src + size_t(2 * y) * w * 4;
        const uint8_t* const lower = upper + size_t(w) * 4;
        uint8_t* const to = dst + size_t(y) * nw * 4;
        for (uint32_t x = 0; x < together; x += 4) {
#if defined(__x86_64__) || defined(_M_X64)
            const auto half = [&](size_t at) {  // two pixels' sums, 16 bits a channel
                const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(upper + at)), b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(lower + at));
                const __m128i zero = _mm_setzero_si128();
                const __m128i left = _mm_add_epi16(_mm_unpacklo_epi8(a, zero), _mm_unpacklo_epi8(b, zero));
                const __m128i right = _mm_add_epi16(_mm_unpackhi_epi8(a, zero), _mm_unpackhi_epi8(b, zero));
                const __m128i sum = _mm_add_epi16(_mm_unpacklo_epi64(left, right), _mm_unpackhi_epi64(left, right));
                return _mm_srli_epi16(_mm_add_epi16(sum, _mm_set1_epi16(2)), 2);
            };
            _mm_storeu_si128(reinterpret_cast<__m128i*>(to + 4 * size_t(x)), _mm_packus_epi16(half(8 * size_t(x)), half(8 * size_t(x) + 16)));
#else
            const auto half = [&](size_t at) {
                const uint8x16_t a = vld1q_u8(upper + at), b = vld1q_u8(lower + at);
                const uint16x8_t left = vaddl_u8(vget_low_u8(a), vget_low_u8(b)), right = vaddl_u8(vget_high_u8(a), vget_high_u8(b));
                const uint16x8_t sum = vaddq_u16(vcombine_u16(vget_low_u16(left), vget_low_u16(right)), vcombine_u16(vget_high_u16(left), vget_high_u16(right)));
                return vrshrn_n_u16(sum, 2);
            };
            vst1q_u8(to + 4 * size_t(x), vcombine_u8(half(8 * size_t(x)), half(8 * size_t(x) + 16)));
#endif
        }
    }
#endif
    for (uint32_t y = 0; y < nh; ++y)
        for (uint32_t x = together; x < nw; ++x) {
            const uint32_t x0 = std::min(2 * x, w - 1), x1 = std::min(2 * x + 1, w - 1);
            const uint32_t y0 = std::min(2 * y, h - 1), y1 = std::min(2 * y + 1, h - 1);
            for (unsigned k = 0; k < 4; ++k) {
                const unsigned sum = src[(size_t(y0) * w + x0) * 4 + k] + src[(size_t(y0) * w + x1) * 4 + k] +
                                     src[(size_t(y1) * w + x0) * 4 + k] + src[(size_t(y1) * w + x1) * 4 + k];
                dst[(size_t(y) * nw + x) * 4 + k] = uint8_t((sum + 2) / 4);
            }
        }
}

// Each level is sized as the GPU expects, halving each extent down to one.
bool make_levels(Replacement& r) {
    size_t total = 0;
    for (uint32_t l = 0, w = r.width, h = r.height; l < r.levels; ++l, w = std::max(1u, w / 2), h = std::max(1u, h / 2)) total += size_t(w) * h * 4;
    try {
        r.rgba.resize(total);
    } catch (const std::bad_alloc&) {
        return false;
    }
    size_t from = 0;
    for (uint32_t l = 1, w = r.width, h = r.height; l < r.levels; ++l) {
        const uint32_t nw = std::max(1u, w / 2), nh = std::max(1u, h / 2);
        const uint8_t* src = r.rgba.data() + from;
        uint8_t* dst = r.rgba.data() + from + size_t(w) * h * 4;
        downsample_level(src, dst, w, h, nw, nh);
        from += size_t(w) * h * 4;
        w = nw, h = nh;
    }
    return true;
}

std::string utf8(const std::filesystem::path& p) {
    return qilin::utf8_path(p);
}

// The packs' thread. Never destroyed (a dump still queued at exit is lost; the game's thread may
// be using it as static destructors run).
class PackWorker {
public:
    // What the game's thread takes at a frame's end once the load folder has been read.
    struct Config {
        uint64_t generation = 0;
        uint64_t dump_generation = 0;
        std::shared_ptr<const PackFiles> files;  // null: loading off
        std::filesystem::path load;              // the folder they were read from
        std::filesystem::path dump;              // empty: dumping off
        std::vector<PackId> failed_dumps;
    };
    struct Loaded {
        uint64_t generation;
        PackId id;
        Replacement r;
    };

    void configure(const std::filesystem::path& load, const std::filesystem::path& dump) {
        std::lock_guard l(lock_);
        if (dump != wanted_dump_) {
            ++dump_generation_;
            failed_dumps_.clear();
            for (const Dump& job : dumps_) dump_bytes_ -= job.rgba.capacity();
            dumps_.clear();
        }
        // (With no thread to be had there are no packs until the folder is read again: the game's own
        // textures are drawn. Asked for each time the settings say so.)
        if (!running_) {
            if (load.empty() && dump.empty()) return;
            std::thread worker;
            if (!rt::try_thread(worker, [this] { run(); })) {
                rt::log("texture packs: the system has no thread to read them with: the game's own textures are drawn");
                return;
            }
            worker.detach();
            running_ = true;
        }
        wanted_load_ = load, wanted_dump_ = dump, ++wanted_;
        loads_.clear();
        loaded_.clear();
        cv_.notify_all();
    }
    // The configuration, if it is newer than `have`.
    bool take_config(uint64_t have, Config& out) {
        std::lock_guard l(lock_);
        if (config_.generation == have) return false;
        out = config_;
        if (out.dump_generation == dump_generation_) out.failed_dumps.swap(failed_dumps_);
        return true;
    }
    // A replacement wanted: the original's size and levels. False if it must be retried later.
    bool request(uint64_t generation, const PackId& id, const std::filesystem::path& file, uint32_t width, uint32_t height, uint32_t levels) {
        std::lock_guard l(lock_);
        if (!can_request_locked(generation)) return false;
        loads_.push_back({generation, id, file, width, height, levels});
        cv_.notify_all();
        return true;
    }
    bool can_request(uint64_t generation) {
        std::lock_guard l(lock_);
        return can_request_locked(generation);
    }
    std::vector<Loaded> take_loaded() {
        std::lock_guard l(lock_);
        std::vector<Loaded> out;
        out.swap(loaded_);
        return out;
    }
    // A texture to write (its first level). False if 64 MB are already waiting to be written.
    bool dump(uint64_t generation, const PackId& id, std::filesystem::path file, uint32_t width, uint32_t height, std::vector<uint8_t> rgba) {
        if (!width || !height || rgba.size() % 4 || uint64_t(width) * height != rgba.size() / 4) return false;
        std::lock_guard l(lock_);
        const size_t bytes = rgba.capacity();
        if (generation != dump_generation_ || wanted_dump_.empty() || bytes > kDumpBacklog - dump_bytes_) return false;
        dumps_.push_back({id, std::move(file), width, height, std::move(rgba)});
        dump_bytes_ += bytes;
        cv_.notify_all();
        return true;
    }
    void wait_idle() {
        std::unique_lock l(lock_);
        idle_cv_.wait(l, [&] { return !busy_ && wanted_ == config_.generation && loads_.empty() && dumps_.empty(); });
    }

private:
    static constexpr size_t kDumpBacklog = size_t{64} << 20;
    static constexpr size_t kPendingLoads = 8;
    static constexpr unsigned kLoadsBeforeDump = 4;

    bool can_request_locked(uint64_t generation) const {
        return generation == wanted_ && loads_.size() + loaded_.size() + size_t(loading_) < kPendingLoads;
    }

    struct Load {
        uint64_t generation;
        PackId id;
        std::filesystem::path file;
        uint32_t width, height, levels;
    };
    struct Dump {
        PackId id;
        std::filesystem::path file;
        uint32_t width, height;
        std::vector<uint8_t> rgba;
    };

    void run() {
        set_this_thread_priority(Priority::background);  // (never ahead of a frame)
        unsigned loads_before_dump = 0;
        std::unique_lock l(lock_);
        for (;;) {
            idle_cv_.notify_all();
            cv_.wait(l, [&] { return wanted_ != config_.generation || !loads_.empty() || !dumps_.empty(); });
            busy_ = true;
            if (wanted_ != config_.generation) {  // first: what the rest is for
                const uint64_t generation = wanted_, dump_generation = dump_generation_;
                const std::filesystem::path load = wanted_load_, dump = wanted_dump_;
                l.unlock();
                Config c = scan(load, dump);
                c.generation = generation, c.dump_generation = dump_generation;
                l.lock();
                if (generation == wanted_) {
                    g_pack_files.store(c.files ? c.files->size() : 0, std::memory_order_relaxed);
                    config_ = std::move(c);
                }
            } else if (!loads_.empty() && (dumps_.empty() || loads_before_dump < kLoadsBeforeDump)) {
                if (!dumps_.empty()) ++loads_before_dump;
                const Load job = std::move(loads_.front());
                loads_.pop_front();
                loading_ = true;
                l.unlock();
                Loaded done{job.generation, job.id, prepare(job)};
                l.lock();
                loading_ = false;
                if (job.generation == wanted_) loaded_.push_back(std::move(done));
            } else {
                loads_before_dump = 0;
                Dump job = std::move(dumps_.front());
                dumps_.pop_front();
                const uint64_t generation = dump_generation_;
                l.unlock();
                const bool saved = write(job);
                l.lock();
                if (!saved && generation == dump_generation_) failed_dumps_.push_back(job.id);
                dump_bytes_ -= job.rgba.capacity();
            }
            busy_ = false;
        }
    }

    static Config scan(const std::filesystem::path& load, const std::filesystem::path& dump) {
        Config c;
        std::error_code ec;
        if (!dump.empty()) {
            std::filesystem::create_directories(dump, ec);
            if (ec) {  // (a player's folder: said, and the game goes on without dumping)
                rt::log("texture packs: cannot make the dump folder %s: %s; not dumping", utf8(dump).c_str(), ec.message().c_str());
            } else {
                c.dump = dump;
                rt::log("texture packs: dumping textures to %s", utf8(dump).c_str());
            }
        }
        if (load.empty()) return c;
        auto files = std::make_shared<PackFiles>();
        std::filesystem::create_directories(load, ec);  // (there to be found; nothing in it costs nothing)
        unsigned others = 0;
        const auto options = std::filesystem::directory_options::follow_directory_symlink |
                             std::filesystem::directory_options::skip_permission_denied;
        for (auto it = std::filesystem::recursive_directory_iterator(load, options, ec);
             !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            std::error_code entry_error;
            if (it->is_directory(entry_error)) {
                // Directory links may point outside the pack, but revisiting
                // an ancestor here would recurse into the same tree again.
                auto parent = it->path().parent_path();
                for (int depth = it.depth(); depth >= 0; --depth, parent = parent.parent_path()) {
                    if (std::filesystem::equivalent(it->path(), parent, entry_error)) {
                        it.disable_recursion_pending();
                        break;
                    }
                }
                continue;
            }
            if (!it->is_regular_file(entry_error)) continue;
            PackId id;
            if (const std::string name = utf8(it->path().filename()); parse_foreign_pack_name(name, id)) {
                files->foreign = true;
            } else if (!parse_pack_name(name, id)) {
                ++others;
                continue;
            }
            const auto stamp = it->last_write_time(entry_error);
            if (entry_error) continue;
            const auto size = it->file_size(entry_error);
            if (entry_error) continue;
            PackFile candidate{it->path(), stamp, size};
            const auto [at, added] = files->emplace(id, candidate);
            if (!added) {
                if (candidate.path.lexically_relative(load).generic_string<std::filesystem::path::value_type>() <
                    at->second.path.lexically_relative(load).generic_string<std::filesystem::path::value_type>())
                    std::swap(candidate, at->second);
                rt::log("texture packs: using %s; ignoring duplicate %s", utf8(at->second.path).c_str(), utf8(candidate.path).c_str());
            }
        }
        if (ec) rt::log("texture packs: cannot read all of the folder %s: %s", utf8(load).c_str(), ec.message().c_str());
        if (!files->empty() || others)
            rt::log("texture packs: %zu replacements in %s%s", files->size(), utf8(load).c_str(),
                    others ? (", " + std::to_string(others) + " other files there ignored (not named as a texture's)").c_str() : "");
        c.files = std::move(files), c.load = load;
        return c;
    }

    static Replacement prepare(const Load& job) {
        Replacement r;
        std::string error;
        if (!qilin::host::load_png(job.file, r.width, r.height, r.rgba, error) || r.rgba.empty()) {
            // (No pixels: the game's own texture is drawn; see replace.)
            rt::log("texture packs: cannot read %s: %s; the game's own texture is drawn", utf8(job.file).c_str(), error.c_str());
            return {};
        }
        // Larger than the GPU's textures may be: halved (as its next level would be) until it fits.
        for (const uint32_t most = g_largest_texture.load(std::memory_order_relaxed); most && (r.width > most || r.height > most);) {
            r.levels = 2;
            if (!make_levels(r)) {
                rt::log("texture packs: cannot shrink %s in memory; the game's own texture is drawn", utf8(job.file).c_str());
                return {};
            }
            r.rgba.erase(r.rgba.begin(), r.rgba.begin() + std::ptrdiff_t(size_t(r.width) * r.height * 4));
            r.width = std::max(1u, r.width / 2), r.height = std::max(1u, r.height / 2), r.levels = 1;
        }
        // Its size against the original's in powers of 2 (by area: a replacement of another shape too).
        const double ratio = (double(r.width) * r.height) / (double(job.width) * job.height);
        const int shift = int(std::lround(std::log2(ratio) / 2.0));
        if (job.levels > 1) {
            const int most = int(std::bit_width(std::max(r.width, r.height)));
            r.levels = uint32_t(std::clamp(int(job.levels) + shift, 1, most));
            r.lod_shift = int8_t(std::clamp(shift, -15, 15));
            if (!make_levels(r)) {
                r.levels = 1;
                r.lod_shift = 0;
            }
        }
        return r;
    }

    static bool write(const Dump& job) {
        std::string error;
        const auto result = qilin::host::save_new_png(job.file, job.width, job.height, job.rgba.data(), error);
        if (result == qilin::host::NewPng::kept) {
            g_pack_kept.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        if (result == qilin::host::NewPng::failed) {
            static std::atomic<unsigned> said{0};  // (a full disk would say it for every texture: the first few)
            if (said.fetch_add(1, std::memory_order_relaxed) < 5) rt::log("texture packs: cannot write %s: %s", utf8(job.file).c_str(), error.c_str());
            return false;
        }
        g_pack_dumped.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

public:
    static inline std::atomic<uint64_t> g_pack_files{0}, g_pack_dumped{0}, g_pack_kept{0};

private:
    std::mutex lock_;
    std::condition_variable cv_, idle_cv_;
    uint64_t wanted_ = 0;  // configure's count; config_.generation: the one read
    uint64_t dump_generation_ = 0;
    std::filesystem::path wanted_load_, wanted_dump_;
    Config config_;
    std::deque<Load> loads_;
    std::deque<Dump> dumps_;
    std::vector<PackId> failed_dumps_;
    size_t dump_bytes_ = 0;
    std::vector<Loaded> loaded_;
    bool busy_ = false;
    bool loading_ = false;
    bool running_ = false;  // its thread is there
};

std::atomic<PackWorker*> g_worker{nullptr};
std::mutex& g_worker_lock = *new std::mutex;  // (never destroyed, as the worker)

// The game's thread's side.
struct Packs {
    uint64_t generation = 0, dump_generation = 0;
    std::shared_ptr<const PackFiles> files;
    std::filesystem::path load, dump;
    bool active = false;  // files to replace, or dumping: textures are hashed for their identity
    std::unordered_set<PackId, PackIdHash> dumped, requested;
    bool deferred_loads = false;
    // The replacements read, up to kReady bytes (the oldest let go first, read again if wanted again).
    static constexpr size_t kReady = size_t{256} << 20;
    std::unordered_map<PackId, Replacement, PackIdHash> ready;
    std::deque<PackId> order;
    size_t ready_bytes = 0;
    // Places in memory (address, format, size) a texture was dumped from: when, and how many times
    // running the one before was less than kQuick frames earlier.
    struct Place {
        uint64_t frame;
        uint32_t quick;
    };
    static constexpr uint64_t kQuick = 30;
    static constexpr uint32_t kQuickMost = 3;
    std::unordered_map<uint64_t, Place> places;
};
Packs g_packs;
std::atomic<uint64_t> g_pack_hashed{0}, g_pack_hash_ns{0}, g_pack_replaced{0}, g_pack_skipped{0}, g_pack_dropped{0};

void dump_texture(const Texture& t, const PackId& id, unsigned format, uint32_t address) {
    if (g_packs.dumped.contains(id)) return;
    const uint64_t key = (uint64_t(address) << 32 | uint64_t(format) << 24 | uint64_t(t.width) << 12 | t.height) * 0x9E3779B97F4A7C15ull;
    const auto [it, first] = g_packs.places.try_emplace(key, Packs::Place{g_frame, 0});
    if (!first) {
        Packs::Place& p = it->second;
        p.quick = g_frame - p.frame < Packs::kQuick ? p.quick + 1 : 0;
        p.frame = g_frame;
        if (p.quick >= Packs::kQuickMost) {
            if (g_pack_skipped.fetch_add(1, std::memory_order_relaxed) == 0)
                rt::log("texture packs: the %s %ux%u texture at %08X changes every few frames: not dumped while it does", kFormatNames[format],
                        t.width, t.height, address);
            return;
        }
    }
    std::vector<uint8_t> base(t.rgba.begin(), t.rgba.begin() + ptrdiff_t(size_t(t.width) * t.height * 4));
    if (!g_worker.load(std::memory_order_acquire)->dump(g_packs.dump_generation, id, g_packs.dump / pack_name(id, format, t.width, t.height), t.width, t.height, std::move(base))) {
        g_pack_dropped.fetch_add(1, std::memory_order_relaxed);  // (not marked dumped: the next decode tries again)
        return;
    }
    g_packs.dumped.insert(id);
}

// A texture just decoded (t, from `data`): dumped if dumping, its replacement put in its place if
// one is ready. True if one is pending or deferred: the cache entry is removed when it arrives.
bool pack_texture(Texture& t, PackId& id, unsigned format, uint32_t address, const uint8_t* data, size_t bytes, const uint8_t* palette,
                  size_t palette_bytes, unsigned palette_format) {
    const uint64_t t0 = now_ns();
    id = pack_id(format, t.width, t.height, t.levels, data, bytes, palette, palette_bytes, palette_format);
    g_pack_hashed.fetch_add(1, std::memory_order_relaxed);
    g_pack_hash_ns.fetch_add(now_ns() - t0, std::memory_order_relaxed);
    if (!g_packs.dump.empty() && kFormatNames[format]) dump_texture(t, id, format, address);
    if (!g_packs.files) return false;
    auto file = g_packs.files->find(id);
    if (file == g_packs.files->end() && g_packs.files->foreign) {  // a pack's with the other names (pack_names.hpp)
        const PackId other = foreign_pack_id(format, t.width, t.height, data, texture_bytes(format, t.width, t.height), palette, palette_bytes);
        file = g_packs.files->find(other);
        if (file == g_packs.files->end()) file = g_packs.files->find(foreign_any_palette(other));
        if (file != g_packs.files->end()) id = file->first;
    }
    if (file == g_packs.files->end()) return false;
    if (const auto r = g_packs.ready.find(id); r != g_packs.ready.end()) {
        if (r->second.rgba.empty()) return false;  // (its file couldn't be read: the game's own)
        t.width = r->second.width, t.height = r->second.height, t.levels = r->second.levels, t.lod_shift = r->second.lod_shift;
        t.rgba = r->second.rgba;
        g_pack_replaced.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!g_packs.requested.contains(id)) {
        auto* worker = g_worker.load(std::memory_order_acquire);
        if (worker->request(g_packs.generation, id, file->second.path, t.width, t.height, t.levels))
            g_packs.requested.insert(id);
        else
            g_packs.deferred_loads = true;
    }
    return true;
}

}  // namespace

PackId pack_id(unsigned format, uint32_t width, uint32_t height, uint32_t levels, const uint8_t* data, size_t bytes, const uint8_t* palette,
               size_t palette_bytes, unsigned palette_format) {
    PackId id;
    const uint64_t shape = uint64_t(format) << 56 | uint64_t(levels) << 48 | uint64_t(width) << 24 | height;
    id.texture = pack_hash(data, bytes, shape);
    if (has_palette(format) && palette) id.palette = pack_hash(palette, palette_bytes, 0x50414C00u | palette_format);
    return id;
}

std::string texture_format_name(unsigned format) {
    return format < 16 && kFormatNames[format] ? kFormatNames[format] : "F" + std::to_string(format);
}

std::string pack_name(const PackId& id, unsigned format, uint32_t width, uint32_t height) {
    char name[96];
    if (has_palette(format))
        std::snprintf(name, sizeof name, "%016llx_%s_%ux%u_%016llx.png", static_cast<unsigned long long>(id.texture),
                      texture_format_name(format).c_str(), width, height, static_cast<unsigned long long>(id.palette));
    else
        std::snprintf(name, sizeof name, "%016llx_%s_%ux%u.png", static_cast<unsigned long long>(id.texture), texture_format_name(format).c_str(),
                      width, height);
    return name;
}

bool parse_pack_name(std::string_view name, PackId& id) {
    std::string s(name);
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (!s.ends_with(".png")) return false;
    s.resize(s.size() - 4);
    std::vector<std::string_view> parts;
    for (size_t at = 0;;) {
        const size_t end = s.find('_', at);
        parts.emplace_back(std::string_view(s).substr(at, end == std::string::npos ? std::string::npos : end - at));
        if (end == std::string::npos) break;
        at = end + 1;
    }
    const auto hex = [](std::string_view v, uint64_t& out) {
        if (v.size() != 16) return false;
        out = 0;
        for (char c : v) {
            const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
            if (d < 0) return false;
            out = out << 4 | unsigned(d);
        }
        return true;
    };
    if (parts.size() != 3 && parts.size() != 4) return false;
    unsigned format = 16;
    for (unsigned f = 0; f < 16; ++f)
        if (kFormatNames[f] && texture_format_name(f).size() == parts[1].size() &&
            std::equal(parts[1].begin(), parts[1].end(), kFormatNames[f], [](char a, char b) { return a == std::tolower(static_cast<unsigned char>(b)); }))
            format = f;
    if (format == 16 || (parts.size() == 4) != has_palette(format)) return false;
    const auto dimension = [](std::string_view text) {
        const char* end = text.data() + text.size();
        unsigned value = 0;
        const auto parsed = std::from_chars(text.data(), end, value);
        return parsed.ec == std::errc{} && parsed.ptr == end && value > 0 && value <= 1024;
    };
    const std::string_view size = parts[2];
    const auto x = size.find('x');
    if (x == size.npos || !dimension(size.substr(0, x)) || !dimension(size.substr(x + 1))) return false;
    PackId parsed;
    if (!hex(parts[0], parsed.texture) || (parts.size() == 4 && !hex(parts[3], parsed.palette))) return false;
    id = parsed;
    return true;
}

void set_texture_packs(const std::filesystem::path& load, const std::filesystem::path& dump) {
    std::lock_guard l(g_worker_lock);
    PackWorker* w = g_worker.load(std::memory_order_acquire);
    if (!w) {
        if (load.empty() && dump.empty()) return;  // (nothing yet, nothing wanted)
        w = new PackWorker;
        g_worker.store(w, std::memory_order_release);
    }
    w->configure(load, dump);
}

void set_largest_texture(uint32_t pixels) { g_largest_texture.store(pixels, std::memory_order_relaxed); }

void wait_texture_packs() {
    if (PackWorker* w = g_worker.load(std::memory_order_acquire)) w->wait_idle();
}

PackStats texture_pack_stats() {
    PackStats s;
    s.files = PackWorker::g_pack_files.load(std::memory_order_relaxed);
    s.hashed = g_pack_hashed.load(std::memory_order_relaxed), s.hash_ns = g_pack_hash_ns.load(std::memory_order_relaxed);
    s.replaced = g_pack_replaced.load(std::memory_order_relaxed);
    s.dumped = PackWorker::g_pack_dumped.load(std::memory_order_relaxed), s.kept = PackWorker::g_pack_kept.load(std::memory_order_relaxed);
    s.skipped = g_pack_skipped.load(std::memory_order_relaxed), s.dropped = g_pack_dropped.load(std::memory_order_relaxed);
    return s;
}

namespace {
void packs_take_loaded(PackWorker* w, Frame& frame);

void packs_retry_deferred(PackWorker* w) {
    if (!g_packs.deferred_loads || !g_packs.files || !w->can_request(g_packs.generation)) return;
    g_packs.deferred_loads = false;
    // The original remains cached while the worker is full. Reuse its recorded dimensions and pack ID.
    for (const auto& [key, entry] : g_cache) {
        if (!entry.waiting || g_packs.requested.contains(entry.pack)) continue;
        const auto file = g_packs.files->find(entry.pack);
        if (file == g_packs.files->end()) continue;
        const auto& [address, format, width, height, levels, palette] = key;
        if (!w->request(g_packs.generation, entry.pack, file->second.path, width, height, levels)) {
            g_packs.deferred_loads = true;
            return;
        }
        g_packs.requested.insert(entry.pack);
    }
}

// The same folders read again (the menu's Reload): only the textures whose file is new, edited or
// gone are made again, and those whose replacement was still being read (asked again under the new
// generation); the replacements read and the textures drawn from them stay.
void packs_reread(const PackFiles& now, const std::vector<PackId>& failed_dumps, Frame& frame) {
    std::unordered_set<PackId, PackIdHash> changed;
    size_t gone = 0;
    for (const auto& [id, file] : now)
        if (const auto o = g_packs.files->find(id); o == g_packs.files->end() || !(o->second == file)) changed.insert(id);
    for (const auto& [id, file] : *g_packs.files)
        if (!now.contains(id)) changed.insert(id), ++gone;
    rt::log("texture packs: the folder read again: %zu replacements new or edited, %zu gone", changed.size() - gone, gone);
    for (const PackId& id : g_packs.requested)
        if (!g_packs.ready.contains(id)) changed.insert(id);
    for (const PackId& id : changed) {
        g_packs.requested.erase(id);
        if (const auto r = g_packs.ready.find(id); r != g_packs.ready.end()) {
            g_packs.ready_bytes -= r->second.rgba.size();
            g_packs.ready.erase(r);
        }
    }
    std::erase_if(g_packs.order, [](const PackId& id) { return !g_packs.ready.contains(id); });
    // The next draw decodes failed dumps again. Keep successful dumps and unchanged replacements.
    for (const PackId& id : failed_dumps) {
        g_packs.dumped.erase(id);
        changed.insert(id);
    }
    // (A texture without a replacement is kept under its own identity, not a foreign name's: with such files new,
    // edited or gone, each of those is looked for again.)
    const bool look_again = (now.foreign || g_packs.files->foreign) && !changed.empty();
    for (auto it = g_cache.begin(); it != g_cache.end();)
        if (changed.contains(it->second.pack) || (look_again && !now.contains(it->second.pack))) {
            frame.released.push_back(it->second.id);
            it = g_cache.erase(it);
        } else {
            ++it;
        }
}

// At a frame's end (the game's thread): a new configuration taken (every texture decoded again, to be
// dumped or replaced as it now says; the same folders again, only what changed: packs_reread), and
// replacements that have arrived put in the cache's way.
void packs_end_frame(Frame& frame) {
    PackWorker* w = g_worker.load(std::memory_order_acquire);
    if (!w) return;
    PackWorker::Config c;
    if (w->take_config(g_packs.generation, c)) {
        const bool was = g_packs.active;
        if (was && g_packs.files && c.files && c.load == g_packs.load &&
            c.dump_generation == g_packs.dump_generation && c.dump == g_packs.dump) {
            packs_reread(*c.files, c.failed_dumps, frame);
            g_packs.generation = c.generation, g_packs.files = std::move(c.files);
            g_packs.active = !g_packs.files->empty() || !g_packs.dump.empty();
            if (!g_packs.active) {  // (nothing left to replace: textures are no longer hashed)
                for (const auto& [key, e] : g_cache) frame.released.push_back(e.id);
                g_cache.clear();
            }
            packs_take_loaded(w, frame);
            packs_retry_deferred(w);
            return;
        }
        g_packs.generation = c.generation, g_packs.dump_generation = c.dump_generation;
        g_packs.files = std::move(c.files), g_packs.load = std::move(c.load), g_packs.dump = std::move(c.dump);
        g_packs.active = (g_packs.files && !g_packs.files->empty()) || !g_packs.dump.empty();
        g_packs.dumped.clear(), g_packs.requested.clear(), g_packs.ready.clear(), g_packs.order.clear(), g_packs.places.clear();
        g_packs.ready_bytes = 0;
        g_packs.deferred_loads = false;
        if (was || g_packs.active) {
            for (const auto& [key, e] : g_cache) frame.released.push_back(e.id);
            g_cache.clear();
        }
    }
    packs_take_loaded(w, frame);
    packs_retry_deferred(w);
}

// Replacements that have arrived put in the cache's way (packs_end_frame).
void packs_take_loaded(PackWorker* w, Frame& frame) {
    auto got = w->take_loaded();
    if (got.empty()) return;
    std::unordered_set<PackId, PackIdHash> completed;
    completed.reserve(got.size());
    for (PackWorker::Loaded& d : got) {
        if (d.generation != g_packs.generation) continue;  // (asked for before the folders changed)
        g_packs.ready_bytes += d.r.rgba.size();
        g_packs.order.push_back(d.id);
        g_packs.ready[d.id] = std::move(d.r);
        completed.insert(d.id);
    }
    if (!completed.empty()) {
        for (auto it = g_cache.begin(); it != g_cache.end();)
            if (it->second.waiting && completed.contains(it->second.pack)) {
                frame.released.push_back(it->second.id);
                it = g_cache.erase(it);
            } else {
                ++it;
            }
    }
    while (g_packs.ready_bytes > Packs::kReady && g_packs.order.size() > 1) {
        const PackId oldest = g_packs.order.front();
        g_packs.order.pop_front();
        if (const auto it = g_packs.ready.find(oldest); it != g_packs.ready.end()) {
            g_packs.ready_bytes -= it->second.rgba.size();
            g_packs.ready.erase(it);
        }
        g_packs.requested.erase(oldest);  // (read again if a texture wants it again)
    }
}
}  // namespace

static int32_t texture_lookup(const uint32_t* bp, unsigned map, Frame& frame, uint32_t& w, uint32_t& h, uint32_t mode0,
                              uint32_t mode1, uint32_t image0, uint32_t image3, uint32_t tlut, uint32_t image1, uint32_t image2);

void load_tlut(uint32_t source, uint32_t tmem_address, uint32_t bytes) {
    const uint32_t at = kTlutBase + tmem_address;
    // What runs past TMEM's end isn't kept (the console has nowhere to put it); the rest loads.
    const uint32_t room = at < sizeof g_tmem ? uint32_t(sizeof g_tmem) - at : 0u, kept = std::min(bytes, room);
    if (kept < bytes) {
        static bool said = false;
        if (!said) said = true, rt::log("textures: a palette load runs past TMEM (%u bytes at %X): %u of them kept", bytes, at, kept);
    }
    const uint8_t* src = guest(source, bytes, 8);
    if (!src) return;
    if (kept) std::memcpy(g_tmem + at, src, kept);
    forget_memo();
    if (g_dff_use) [[unlikely]] dff_use_memory(source, bytes);
}

void preload_tmem(uint32_t source, uint32_t even, uint32_t odd, uint32_t lines, unsigned type) {
    constexpr uint32_t kLine = 32, kSize = sizeof g_tmem;
    const bool split = type == 3;
    const uint32_t bytes = lines * kLine * (split ? 2u : 1u);
    const uint8_t* src = guest(source, bytes, 10);
    if (!src) return;
    bool cut = false;
    if (!split) {
        const uint32_t kept = even < kSize ? std::min(bytes, kSize - even) : 0u;
        if (kept) std::memcpy(g_tmem + even, src, kept);
        cut = kept < bytes;
    } else {
        for (uint32_t i = 0; i < lines; ++i, even += kLine, odd += kLine, src += 2 * kLine) {
            if (even + kLine > kSize || odd + kLine > kSize) {
                cut = true;
                break;
            }
            std::memcpy(g_tmem + even, src, kLine);
            std::memcpy(g_tmem + odd, src + kLine, kLine);
        }
    }
    if (cut) {
        static bool said = false;
        if (!said) said = true, rt::log("textures: a TMEM preload runs past TMEM's end (%u lines, type %u): the rest isn't kept", lines, type);
    }
    forget_memo();
    if (g_dff_use) [[unlikely]] dff_use_memory(source, bytes);
}

int32_t texture_for(const uint32_t* bp, unsigned map, Frame& frame, uint32_t& w, uint32_t& h) {
    const unsigned set = map / 4, i = map % 4;
    const uint32_t mode0 = bp[(set ? 0xA0 : 0x80) + i], mode1 = bp[(set ? 0xA4 : 0x84) + i];
    const uint32_t image0 = bp[(set ? 0xA8 : 0x88) + i], image3 = bp[(set ? 0xB4 : 0x94) + i];
    const uint32_t tlut = bp[(set ? 0xB8 : 0x98) + i];
    const uint32_t image1 = bp[(set ? 0xAC : 0x8C) + i], image2 = bp[(set ? 0xB0 : 0x90) + i];
    const uint32_t regs[7] = {mode0, mode1, image0, image3, tlut, image1, image2};
    uint64_t k = 0;
    for (uint32_t v : regs) k = (k ^ v) * 0x9E3779B97F4A7C15ull;
    Memo& memo = g_memo[k >> 56];
    if (memo.epoch == g_epoch && std::memcmp(memo.regs, regs, sizeof regs) == 0) {
        w = memo.w, h = memo.h;
        return memo.id;
    }
    const int32_t id = texture_lookup(bp, map, frame, w, h, mode0, mode1, image0, image3, tlut, image1, image2);
    std::memcpy(memo.regs, regs, sizeof regs);
    memo.id = id, memo.w = w, memo.h = h, memo.epoch = g_epoch;
    return id;
}

static int32_t texture_lookup(const uint32_t*, unsigned map, Frame& frame, uint32_t& w, uint32_t& h, uint32_t mode0, uint32_t mode1,
                       uint32_t image0, uint32_t image3, uint32_t tlut, uint32_t image1, uint32_t image2) {
    // Preloaded (TEXIMAGE1 bit 21: GXLoadTexObjPreLoaded): the texture is in TMEM, at the even bank's
    // place (TEXIMAGE1 bits 0-14) and the odd's (TEXIMAGE2), not in memory.
    const bool preloaded = (image1 >> 21) & 1;
    const uint32_t even = (image1 & 0x7FFFu) << 5, odd = (image2 & 0x7FFFu) << 5;
    const uint32_t address = preloaded ? kPreloadedKey | even : bp_address(image3);
    w = (image0 & 0x3FF) + 1;
    h = ((image0 >> 10) & 0x3FF) + 1;
    const unsigned format = (image0 >> 20) & 15;
    if (address == 0) return -1;

    if (auto c = preloaded ? g_copies.end() : g_copies.find(address); c != g_copies.end()) {  // an EFB copy, if memory still holds what it did
        // Of the same depth too: memory the game reused (a heap's) for a texture of its own
        // (a glyph sheet the CPU draws into) may hash as it did under a copy of the same size.
        if (c->second.width == w && c->second.height == h && c->second.bits == texture_bits(format) &&
            c->second.ram == ram_hash(address, w, h, c->second.bits)) {
            c->second.used = g_frame;
            return c->second.id;
        }
    }
    // Mip levels: as many as the sampler can reach.
    uint32_t levels = 1;
    if (((mode0 >> 5) & 3) != 0) {
        const uint32_t max_lod = (mode1 >> 8) & 0xFF;
        levels = std::min<uint32_t>((max_lod + 15) / 16 + 1, std::bit_width(std::max(w, h)));  // (3.5: blends levels 3 and 4)
    }
    // The levels that lie in memory: a sampler that reaches further than the levels stored (its
    // maximum LOD left high) over a texture at the end of MEM1 reads its last level for them,
    // rather than stopping the game (the first level must be there).
    uint32_t bytes = 0;
    const uint8_t* src;
    thread_local std::vector<uint8_t> staged;  // a preloaded texture's levels, laid out as in memory
    bool cut = false;                          // not all in memory: staged too
    if (preloaded) {
        // From TMEM as GXPreLoadEntireTexture put it: RGBA8's tiles split, their first 32 bytes in the
        // even bank and the rest in the odd, level after level; the other formats' levels by turns in
        // the even bank and the odd, each where the last in that bank ended. A level reaching past TMEM
        // isn't there (the first one's missing part reads as zeros).
        staged.clear();
        uint32_t at[2] = {even, odd};
        constexpr uint32_t kSize = sizeof g_tmem;
        const auto take = [&](uint32_t from, uint32_t n) {
            const uint32_t have = from < kSize ? std::min(n, kSize - from) : 0u;
            staged.insert(staged.end(), g_tmem + from, g_tmem + from + have);
            staged.resize(staged.size() + (n - have), 0);
            return have == n;
        };
        for (uint32_t l = 0, lw = w, lh = h; l < levels; ++l, lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2)) {
            const uint32_t n = texture_bytes(format, lw, lh), before = uint32_t(staged.size());
            bool whole = true;
            if (format == 6) {
                for (uint32_t t = 0; t < n / 64; ++t, at[0] += 32, at[1] += 32) {
                    const bool ar = take(at[0], 32), gb = take(at[1], 32);
                    whole = whole && ar && gb;
                }
            } else {
                whole = take(at[l & 1], n);
                at[l & 1] += n;
            }
            if (!whole && l > 0) {
                staged.resize(before);
                levels = l;
                break;
            }
        }
        src = staged.data(), bytes = uint32_t(staged.size());
    } else {
        for (uint32_t l = 0, lw = w, lh = h; l < levels; ++l, lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2)) {
            const uint32_t more = texture_bytes(format, lw, lh);
            if (l > 0 && !in_memory(address & 0x03FFFFFFu, bytes + more)) {
                levels = l;
                break;
            }
            bytes += more;
        }
        src = guest(address, bytes, map);
        if (!src) [[unlikely]] {
            // What isn't in memory reads as zeros: black, or nothing to see in a format with an alpha. (With no
            // texture at all the draw was plain white.)
            const uint32_t a = address & 0x03FFFFFFu, have = a < kMem1Size ? kMem1Size - a : 0u;
            staged.assign(bytes, 0);
            if (have) std::memcpy(staged.data(), rt::guest_ptr(0x80000000u | a), have);
            src = staged.data(), cut = true;
        } else if (g_dff_use) [[unlikely]] dff_use_memory(address, bytes);
    }
    const uint8_t* palette = nullptr;
    uint32_t palette_bytes = 0;
    uint64_t palette_hash = 0;
    const unsigned tf = (tlut >> 10) & 3;
    if (format >= 8 && format <= 10) {
        const uint32_t from = kTlutBase + ((tlut & 0x3FF) << 9);
        palette = g_tmem + from;
        const uint32_t entries = format == 8 ? 16 : format == 9 ? 256 : 16384;
        if (from + entries * 2 > sizeof g_tmem) {  // (a C14X2 palette high in TMEM: what is past its end reads as zeros)
            thread_local std::vector<uint8_t> padded;
            padded.assign(entries * 2, 0);
            std::memcpy(padded.data(), palette, sizeof g_tmem - from);
            palette = padded.data();
            static bool said = false;
            if (!said) said = true, rt::log("textures: a palette of %u entries at %X runs past TMEM's end: the rest read as zeros", entries, from);
        }
        static bool said = false;  // (format 3 isn't one of GX's: decoded as RGB5A3, as 2)
        if (tf == 3 && !said) said = true, rt::log("textures: a palette in format 3, not one of GX's (IA8, RGB565, RGB5A3): read as RGB5A3");
        palette_bytes = entries * 2;
        palette_hash = hash_bytes(palette, palette_bytes) ^ tf;
    }
    RecorderStats& st = recorder_stats();
    st.texture_lookups.fetch_add(1, std::memory_order_relaxed);
    // (TMEM is no guest memory to watch: a preloaded texture is hashed whole each time it is looked up.)
    const uint64_t hash = preloaded || cut ? hash_bytes(src, bytes) : hash_texture(address, src, bytes);
    const Key key{address, format, w, h, levels, palette_hash};
    auto it = g_cache.find(key);
    if (it != g_cache.end() && it->second.hash == hash) {
        it->second.used = g_frame;
        return it->second.id;
    }
    Texture t;
    t.id = g_next_id++;
    t.width = w;
    t.height = h;
    t.levels = levels;
    size_t total = 0;
    for (uint32_t l = 0, lw = w, lh = h; l < levels; ++l, lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2)) total += size_t(lw) * lh * 4;
    t.rgba.resize(total);
    const uint8_t* const data = src;
    const uint64_t d0 = now_ns();
    size_t at = 0;
    for (uint32_t l = 0, lw = w, lh = h; l < levels; ++l, lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2)) {
        decode_texture(format, src, lw, lh, palette, tf, t.rgba.data() + at);
        src += texture_bytes(format, lw, lh);
        at += size_t(lw) * lh * 4;
    }
    st.decode_ns.fetch_add(now_ns() - d0, std::memory_order_relaxed);
    st.textures_decoded.fetch_add(1, std::memory_order_relaxed);
    st.texture_bytes.fetch_add(bytes, std::memory_order_relaxed);
    PackId pack;
    bool waiting = false;
    if (g_packs.active) [[unlikely]] waiting = pack_texture(t, pack, format, address, data, bytes, palette, palette_bytes, tf);
    if (it != g_cache.end()) frame.released.push_back(it->second.id);
    g_cache[key] = {t.id, hash, g_frame, pack, waiting, total};
    frame.textures.push_back(std::move(t));
    return g_cache[key].id;
}

int32_t texture_from_copy(uint32_t address, uint32_t w, uint32_t h, uint32_t format, Frame& frame) {
    forget_memo();
    auto& e = g_copies[address & 0x03FFFFFFu];
    if (e.id) frame.released.push_back(e.id);
    e = {g_next_id++, w, h, copy_bits(format), ram_hash(address, w, h, copy_bits(format)), g_frame};
    return e.id;
}

uint64_t textures_epoch() { return g_epoch; }
void textures_invalidated() {
    if (!watching()) g_hashed.clear();  // (watching: a hash holds until its pages are written)
    forget_memo();
}

// ---- copies the CPU reads (texture.hpp)
namespace {
constexpr uint32_t cpu_key(uint32_t dest) { return dest & 0x01FFFFFFu; }
struct CpuCopy {
    uint32_t dest;
    uint64_t ticket;
    const uint8_t* rgba;
    uint32_t width, height;
};
// Never destroyed: the guest's threads may wait on them as static destructors run.
std::mutex& g_cpu_lock = *new std::mutex;
std::condition_variable& g_cpu_cv = *new std::condition_variable;
std::unordered_map<uint32_t, uint32_t> g_cpu_outstanding;  // by destination: handed to the renderer, not yet in memory
std::deque<CpuCopy> g_cpu_submitted;                       // in the order submitted
TicketWait g_ticket_wait = nullptr;
void* g_ticket_context = nullptr;
uint64_t g_cpu_waits = 0, g_cpu_wait_ns = 0;
unsigned g_ticket_waits = 0;  // threads in g_ticket_wait now

// As the console writes a copy in RGBA8's layout (Z24X8's too: X, Z high | Z middle, low):
// a 4x4 tile, alpha and red of each pixel, then green and blue. (Under g_cpu_lock.)
void one_less(uint32_t dest) {  // of those outstanding (under g_cpu_lock)
    if (auto it = g_cpu_outstanding.find(cpu_key(dest)); it != g_cpu_outstanding.end() && --it->second == 0) g_cpu_outstanding.erase(it);
}
void write_tile(const CpuCopy& c) {
    if (!in_memory(cpu_key(c.dest), 64)) return one_less(c.dest);
    uint8_t* tile = rt::guest_ptr(0x80000000u | cpu_key(c.dest));
    for (uint32_t y = 0; c.rgba && y < c.height; ++y)  // (null: one the renderer couldn't read back)
        for (uint32_t x = 0; x < c.width; ++x) {
            const uint32_t i = y * 4 + x;
            const uint8_t* px = c.rgba + 4 * i;
            tile[2 * i] = px[3], tile[2 * i + 1] = px[0];
            tile[32 + 2 * i] = px[1], tile[32 + 2 * i + 1] = px[2];
        }
    one_less(c.dest);
}
void reach(uint64_t ticket) {  // (under g_cpu_lock)
    const size_t before = g_cpu_submitted.size();
    std::erase_if(g_cpu_submitted, [&](const CpuCopy& c) {  // (in order: a destination's copies are written oldest first)
        if (c.ticket > ticket) return false;
        write_tile(c);
        return true;
    });
    if (g_cpu_submitted.size() != before) g_cpu_cv.notify_all();
}
}  // namespace

void cpu_copies_queued(const Frame& frame) {
    std::lock_guard l(g_cpu_lock);
    for (const Copy& c : frame.copies)
        if (c.to_memory && !c.to_xfb) ++g_cpu_outstanding[cpu_key(c.dest)];
}
void cpu_copy_submitted(uint32_t dest, uint64_t ticket, const uint8_t* rgba, uint32_t width, uint32_t height) {
    std::lock_guard l(g_cpu_lock);
    g_cpu_submitted.push_back({dest, ticket, rgba, width, height});
    g_cpu_cv.notify_all();
}
void cpu_copies_reached(uint64_t ticket) {
    std::lock_guard l(g_cpu_lock);
    reach(ticket);
}
void frame_dropped(const Frame& frame) {
    std::lock_guard l(g_cpu_lock);
    for (const Copy& c : frame.copies)
        if (c.to_memory && !c.to_xfb) one_less(c.dest);
    g_cpu_cv.notify_all();
}
void set_ticket_wait(TicketWait wait, void* context) {
    std::unique_lock l(g_cpu_lock);
    g_ticket_wait = wait, g_ticket_context = context;
    if (!wait) {  // the renderer is gone: what it never drew won't come
        g_cpu_submitted.clear();
        g_cpu_outstanding.clear();
        g_cpu_cv.notify_all();
        g_cpu_cv.wait(l, [] { return g_ticket_waits == 0; });  // (its semaphore is destroyed next; a wait has an end)
    }
}
bool await_cpu_copy(uint32_t dest, uint64_t timeout_ns) {
    std::unique_lock l(g_cpu_lock);
    const uint32_t key = cpu_key(dest);
    if (!g_cpu_outstanding.contains(key)) return true;
    // (Deterministic runs wait as long as it takes: the memory's old contents would differ from run to run.)
    if (!timeout_ns) timeout_ns = deterministic() ? 30'000'000'000ull : 250'000'000ull;
    const uint64_t t0 = now_ns(), deadline = t0 + timeout_ns;
    const DetHostWait drawing;
    bool ok = true;
    while (g_cpu_outstanding.contains(key)) {
        const uint64_t now = now_ns();
        if (now >= deadline || !g_ticket_wait) {
            ok = false;
            break;
        }
        uint64_t ticket = 0;
        for (const CpuCopy& c : g_cpu_submitted)
            if (cpu_key(c.dest) == key) {
                ticket = c.ticket;
                break;
            }
        if (!ticket) {  // the renderer hasn't reached it yet
            g_cpu_cv.wait_for(l, std::chrono::nanoseconds(deadline - now));
            continue;
        }
        const TicketWait wait = g_ticket_wait;
        void* context = g_ticket_context;
        ++g_ticket_waits;
        l.unlock();
        const bool passed = wait(context, ticket, deadline - now);
        l.lock();
        if (--g_ticket_waits == 0) g_cpu_cv.notify_all();
        if (passed) reach(ticket);
    }
    ++g_cpu_waits, g_cpu_wait_ns += now_ns() - t0;
    if (!ok) {
        static unsigned said = 0;
        if (++said <= 5)
            rt::log("render: a copy the CPU reads (to %08X) wasn't drawn within %llu ms: the game reads what memory held", dest,
                    static_cast<unsigned long long>(timeout_ns / 1'000'000));
    }
    return ok;
}
void cpu_copy_waits(uint64_t& waits, uint64_t& ns) {
    std::lock_guard l(g_cpu_lock);
    waits = g_cpu_waits, ns = g_cpu_wait_ns;
}

// ---- the EFB's depth as the CPU peeks it (texture.hpp)
//
// A frame or two stale, on purpose: the console's game reads the Z the GPU has just drawn (it
// waits on a draw sync token first), but waiting here for the renderer to reach that point
// would stall the game's thread on the drawing thread and the GPU each frame. The flare test
// this serves can't show the difference.
namespace {
std::mutex& g_z_lock = *new std::mutex;  // (never destroyed, as g_cpu_lock)
const uint8_t* g_z = nullptr;            // the frame kept (texture.hpp's z_kept)
bool g_z16 = false;                      // ... of an EFB with sixteen bits of depth
std::atomic<uint64_t> g_last_peek_ns{0};
constexpr uint64_t kPeeksWanted = 2'000'000'000ull;  // keep depth for two seconds after a peek
}  // namespace

bool peek_z(uint32_t x, uint32_t y, uint32_t& z) {
    // (Deterministic runs: far, as with nothing rendering; which frame is kept depends on the host's timing.)
    if (deterministic()) return false;
    g_last_peek_ns.store(now_ns(), std::memory_order_relaxed);
    if (x >= kEfbZWidth || y >= kEfbZHeight) return false;
    std::lock_guard l(g_z_lock);
    if (!g_z) return false;
    const uint8_t* p = g_z + (size_t(y) * kEfbZWidth + x) * 4;
    z = uint32_t(p[0]) << 16 | uint32_t(p[1]) << 8 | p[2];
    if (g_z16) z >>= 8;  // (a Z16 EFB's peek is its sixteen bits)
    return true;
}
bool z_peeks_wanted() {
    const uint64_t last = g_last_peek_ns.load(std::memory_order_relaxed);
    return last != 0 && now_ns() - last < kPeeksWanted;
}
void z_kept(const uint8_t* rgba, bool z16) {
    std::lock_guard l(g_z_lock);
    g_z = rgba, g_z16 = z16;
}

// The cache's bound besides time (kCacheEntries, kCacheBytes): past either, the textures least
// recently drawn go until a quarter of the room is free again, never one the frame just ended drew
// (a scene that draws more than that keeps them all, as before).
void bound_cache(Frame& frame) {
    if (g_cache.size() <= 64) return;  // (64 of GX's largest are under kCacheBytes)
    size_t bytes = 0;
    for (const auto& [key, e] : g_cache) bytes += e.bytes;
    if (g_cache.size() <= kCacheEntries && bytes <= kCacheBytes) return;
    std::vector<std::map<Key, Entry>::iterator> old;
    for (auto it = g_cache.begin(); it != g_cache.end(); ++it)
        if (it->second.used + 1 < g_frame) old.push_back(it);
    std::sort(old.begin(), old.end(), [](const auto& a, const auto& b) { return a->second.used < b->second.used; });
    for (const auto& it : old) {
        if (g_cache.size() <= kCacheEntries / 4 * 3 && bytes <= kCacheBytes / 4 * 3) break;
        bytes -= it->second.bytes;
        frame.released.push_back(it->second.id);
        g_cache.erase(it);
    }
}

namespace {
std::mutex g_make_lock;  // (held while it works)
MakeTextures g_make = nullptr;
void* g_make_context = nullptr;
}  // namespace
void set_make_textures(MakeTextures make, void* context) {
    std::lock_guard l(g_make_lock);
    g_make = make, g_make_context = context;
}

// textures_lost: how often it was asked, and how often the recorder's thread has done it.
namespace {
std::atomic<uint32_t> g_age_asked{0};
uint32_t g_age = 0;
}  // namespace
uint32_t textures_age() { return g_age_asked.load(std::memory_order_acquire); }
void textures_lost() { g_age_asked.fetch_add(1, std::memory_order_release); }

namespace {
std::atomic<bool> g_short_of_memory{false};
}  // namespace
void textures_low_memory() { g_short_of_memory.store(true, std::memory_order_release); }

void textures_end_frame(Frame& frame) {
    frame.textures_age = g_age;
    if (const uint32_t asked = textures_age(); asked != g_age) [[unlikely]] {
        g_age = asked;
        g_cache.clear(), g_copies.clear();
    }
    packs_end_frame(frame);
    {
        std::lock_guard l(g_make_lock);
        if (g_make) g_make(g_make_context, frame);
    }
    ++g_frame;
    if (!watching()) g_hashed.clear();
    else std::erase_if(g_hashed, [](const auto& e) { return g_hash_frame - e.second.frame > 600; });
    ++g_hash_frame;
    forget_memo();
    if (g_short_of_memory.load(std::memory_order_relaxed) && g_short_of_memory.exchange(false, std::memory_order_acquire)) [[unlikely]]
        std::erase_if(g_cache, [&](const auto& e) {  // (all but what the last frames drew: decoded again when drawn again)
            if (e.second.used + 2 >= g_frame) return false;
            frame.released.push_back(e.second.id);
            return true;
        });
    bound_cache(frame);
    constexpr uint64_t kKeep = 600;  // ten seconds unused
    static uint64_t until_sweep = kKeep + 1;
    if (--until_sweep != 0) return;

    // The next possible expiry is set by the oldest surviving entry. A new
    // entry or a cache hit can only move its own deadline later.
    until_sweep = kKeep + 1;
    const auto expire_unused = [&](auto& entries) {
        for (auto it = entries.begin(); it != entries.end();) {
            const uint64_t age = g_frame - it->second.used;
            if (age > kKeep) {
                frame.released.push_back(it->second.id);
                it = entries.erase(it);
            } else {
                until_sweep = std::min(until_sweep, kKeep + 1 - age);
                ++it;
            }
        }
    };
    expire_unused(g_cache);
    // An EFB copy is only on the GPU: its memory never got what the console's copy writes, so once
    // dropped it can't be decoded again (a blank texture, or whatever the memory held before). So,
    // as Dolphin's texture cache, a copy unused that long goes only when its memory no longer holds
    // what it did (the game wrote over it: it can never be found again); otherwise it stays, and is
    // looked at again a sweep later.
    for (auto it = g_copies.begin(); it != g_copies.end();) {
        const uint64_t age = g_frame - it->second.used;
        if (age <= kKeep) {
            until_sweep = std::min(until_sweep, kKeep + 1 - age);
            ++it;
        } else if (it->second.ram != ram_hash(it->first, it->second.width, it->second.height, it->second.bits)) {
            frame.released.push_back(it->second.id);
            it = g_copies.erase(it);
        } else {
            ++it;  // (checked again at the next sweep, at most kKeep + 1 frames on)
        }
    }
}

}  // namespace billy::gx
