#pragma once

// Xcompiler (Halo 4, 2026-11-28, phone): CTX1 and DXT5A -> ASTC 4x4 for GPUs without BC sampling
// (the Mali), instead of the EAC search (etc2_encode.h's EncodeAlphaBlock, ~0.4 us a block on the
// GPU: the stutters on a first visit of an area). These blocks are two endpoints and a weight per
// texel, which ASTC stores as they are, so a block is translated, not searched:
//   - CTX1 (two 8-bit channels, 2-bit selectors) -> single partition, CEM 8 (LDR RGB direct) with
//     endpoints (x, y, 0), 2-bit weights. Reads back (x, y, 0, 1) like EAC RG11 (swizzle RGGG).
//   - DXT5A 8-value blocks (e0 > e1) -> CEM 0 (LDR luminance direct), 3-bit weights.
//   - DXT5A 6-value blocks (e0 <= e1, with the 0 and 255 codes) do not lie on one line: their 16
//     decoded values get the block's minimum and maximum as endpoints and 5-bit weights, each the
//     nearest to its value (the three weights around the ideal one are compared exactly).
//     Reads back (L, L, L, 1); DXT5A is sampled RRRR.
// Same memory as EAC RG11 for CTX1 (16 bytes a block); DXT5A doubles (EAC R11 is 8).
// Endpoints are 8-bit values (QUANT_256: what the remaining bits allow in all three layouts), and a
// weight w of 64 reads back (C0 * (64 - w) + C1 * w + 32) >> 6 of the 16-bit endpoints: within 1-2
// of 255 of DXT's thirds and sevenths. texture_detile_cs.glsl (modes 13 and 14) has the GPU form
// with the same integer arithmetic, so both produce identical bytes (xnative_gpu_detile_validate).
// Layout: Khronos Data Format Specification 1.3, section 23 (ASTC): block mode in bits 0-10,
// partition count - 1 in 11-12, CEM in 13-16, endpoints from bit 17 up, weights from bit 127 down.
// Texels are row-major (index y * 4 + x), as the 4x4 weight grid is.

#include <cstdint>
#include <cstring>

namespace rex::graphics::xnative::astc {

// Block modes of a 4x4 weight grid, single plane: A = 2 (height A + 2), B = 0 (width B + 4),
// R = 4 (QUANT_4), R = 7 (QUANT_8), R = 7 with H (QUANT_32).
inline constexpr uint32_t kBlockMode2Bit = 0x042;
inline constexpr uint32_t kBlockMode3Bit = 0x053;
inline constexpr uint32_t kBlockMode5Bit = 0x253;
inline constexpr uint32_t kCemLuminance = 0;
inline constexpr uint32_t kCemRgb = 8;

inline void PutBits(uint32_t block[4], uint32_t position, uint32_t count, uint32_t value) {
  for (uint32_t bit = 0; bit < count; ++bit) {
    if ((value >> bit) & 1u) {
      const uint32_t p = position + bit;
      block[p >> 5] |= 1u << (p & 31u);
    }
  }
}

// Weight `index` of `bits` bits: the weight stream runs from bit 127 down.
inline void PutWeight(uint32_t block[4], uint32_t index, uint32_t bits, uint32_t value) {
  for (uint32_t bit = 0; bit < bits; ++bit) {
    if ((value >> bit) & 1u) {
      const uint32_t p = 127u - (index * bits + bit);
      block[p >> 5] |= 1u << (p & 31u);
    }
  }
}

// QUANT_32 weight -> 0..64 (bit replication, then +1 above 32).
inline uint32_t Unquantize32(uint32_t q) { return q < 16u ? 2u * q : 2u * q + 2u; }

// The QUANT_32 weight whose 16-bit result is nearest to v (lo < hi, lo <= v <= hi).
inline uint32_t FitWeight32(uint32_t v, uint32_t lo, uint32_t hi) {
  const uint32_t span = hi - lo;
  const uint32_t ideal = ((v - lo) * 64u + span / 2u) / span;
  uint32_t q = ideal <= 32u ? (ideal + 1u) / 2u : (ideal - 1u) / 2u;
  if (ideal <= 32u && q > 15u) q = 15u;
  if (q > 31u) q = 31u;
  const uint32_t target = v * 257u, c0 = lo * 257u, c1 = hi * 257u;
  uint32_t best = q, best_error = 0xFFFFFFFFu;
  const uint32_t candidates[3] = {q, q - 1u, q + 1u};
  for (uint32_t i = 0; i < 3; ++i) {
    const uint32_t c = candidates[i];
    if (c > 31u) continue;  // q - 1 of 0 wraps
    const uint32_t w = Unquantize32(c);
    const uint32_t value = (c0 * (64u - w) + c1 * w + 32u) >> 6;
    const uint32_t error = value > target ? value - target : target - value;
    if (error < best_error) {
      best_error = error;
      best = c;
    }
  }
  return best;
}

inline void StoreBlock(const uint32_t block[4], uint8_t out[16]) {
  for (uint32_t i = 0; i < 16; ++i) out[i] = uint8_t(block[i >> 2] >> ((i & 3u) * 8u));
}

// `bytes`: the swapped CTX1 block (g0, r0, g1, r1, then 2-bit selectors, little-endian).
inline void EncodeCtx1Block(const uint8_t bytes[8], uint8_t out[16]) {
  const uint32_t g0 = bytes[0], r0 = bytes[1], g1 = bytes[2], r1 = bytes[3];
  const uint32_t selectors = uint32_t(bytes[4]) | (uint32_t(bytes[5]) << 8) |
                             (uint32_t(bytes[6]) << 16) | (uint32_t(bytes[7]) << 24);
  // CEM 8 reads endpoint 1 first and blue-contracts when its sum is the smaller: keep it the
  // larger by swapping the endpoints and mirroring the weights.
  const bool swap = r1 + g1 < r0 + g0;
  uint32_t block[4] = {0, 0, 0, 0};
  PutBits(block, 0, 11, kBlockMode2Bit);
  PutBits(block, 13, 4, kCemRgb);
  PutBits(block, 17, 8, swap ? r1 : r0);
  PutBits(block, 25, 8, swap ? r0 : r1);
  PutBits(block, 33, 8, swap ? g1 : g0);
  PutBits(block, 41, 8, swap ? g0 : g1);
  // blue endpoints (bits 49-64) stay 0
  for (uint32_t pixel = 0; pixel < 16; ++pixel) {
    const uint32_t selector = (selectors >> (pixel * 2u)) & 3u;
    // selectors e0, e1, (2 e0 + e1) / 3, (e0 + 2 e1) / 3 -> weights 0, 64, 21, 43
    uint32_t q = selector == 0u ? 0u : selector == 1u ? 3u : selector == 2u ? 1u : 2u;
    if (swap) q = 3u - q;
    PutWeight(block, pixel, 2, q);
  }
  StoreBlock(block, out);
}

inline uint32_t Bc4Selector(const uint8_t bytes[8], uint32_t pixel) {
  uint64_t bits = 0;
  for (uint32_t i = 0; i < 6; ++i) bits |= uint64_t(bytes[2 + i]) << (8 * i);
  return uint32_t(bits >> (pixel * 3u)) & 7u;
}

// `bytes`: the swapped DXT5A (BC4) block (e0, e1, then 3-bit selectors, little-endian).
inline void EncodeDxt5aBlock(const uint8_t bytes[8], uint8_t out[16]) {
  const uint32_t e0 = bytes[0], e1 = bytes[1];
  uint32_t block[4] = {0, 0, 0, 0};
  PutBits(block, 13, 4, kCemLuminance);
  if (e0 > e1) {
    // ((8 - s) e0 + (s - 1) e1) / 7 for s >= 2 -> weight s - 1 of QUANT_8 (0, 9, 18, ... 64)
    PutBits(block, 0, 11, kBlockMode3Bit);
    PutBits(block, 17, 8, e0);
    PutBits(block, 25, 8, e1);
    for (uint32_t pixel = 0; pixel < 16; ++pixel) {
      const uint32_t s = Bc4Selector(bytes, pixel);
      PutWeight(block, pixel, 3, s == 0u ? 0u : s == 1u ? 7u : s - 1u);
    }
  } else {
    uint32_t values[16];
    uint32_t lo = 255, hi = 0;
    for (uint32_t pixel = 0; pixel < 16; ++pixel) {
      const uint32_t s = Bc4Selector(bytes, pixel);
      const uint32_t v = s == 0u   ? e0
                         : s == 1u ? e1
                         : s == 6u ? 0u
                         : s == 7u ? 255u
                                   : ((6u - s) * e0 + (s - 1u) * e1) / 5u;
      values[pixel] = v;
      if (v < lo) lo = v;
      if (v > hi) hi = v;
    }
    PutBits(block, 0, 11, kBlockMode5Bit);
    PutBits(block, 17, 8, lo);
    PutBits(block, 25, 8, hi);
    for (uint32_t pixel = 0; pixel < 16; ++pixel) {
      PutWeight(block, pixel, 5, lo == hi ? 0u : FitWeight32(values[pixel], lo, hi));
    }
  }
  StoreBlock(block, out);
}

// Xcompiler (Halo 4, 2026-11-28): DXT1 -> ASTC 4x4 (texture_detile_cs.glsl mode 15), CEM 8 with the
// two 5:6:5 endpoints expanded to 8 bits (as DecodeBC1 does) and 2-bit weights. The 4-color blocks
// (c0 > c1) translate as CTX1's do. The 3-color ones (c0 <= c1) translate only without their
// transparent code (3) and with their midpoint code (2) only when both endpoints are equal (the
// midpoint 1/2 is not one of QUANT_4's weights): a texture with any other block stays ETC2 RGB8A1
// (Dxt1BlockTranslatable decides, on the CPU, before the texture is described). Twice the memory
// of ETC2 RGB8A1 (16 bytes a block instead of 8). Reads back (r, g, b, 1).
inline void Expand565(uint32_t color, uint32_t rgb[3]) {
  const uint32_t r = (color >> 11) & 31u, g = (color >> 5) & 63u, b = color & 31u;
  rgb[0] = (r << 3) | (r >> 2);
  rgb[1] = (g << 2) | (g >> 4);
  rgb[2] = (b << 3) | (b >> 2);
}

// `bytes`: the swapped DXT1 block (c0, c1 little-endian 16-bit, then 2-bit selectors).
inline bool Dxt1BlockTranslatable(const uint8_t bytes[8]) {
  const uint32_t c0 = uint32_t(bytes[0]) | (uint32_t(bytes[1]) << 8);
  const uint32_t c1 = uint32_t(bytes[2]) | (uint32_t(bytes[3]) << 8);
  if (c0 > c1) return true;
  const uint32_t selectors = uint32_t(bytes[4]) | (uint32_t(bytes[5]) << 8) |
                             (uint32_t(bytes[6]) << 16) | (uint32_t(bytes[7]) << 24);
  for (uint32_t pixel = 0; pixel < 16; ++pixel) {
    const uint32_t selector = (selectors >> (pixel * 2u)) & 3u;
    if (selector == 3u || (selector == 2u && c0 != c1)) return false;
  }
  return true;
}

inline void EncodeDxt1Block(const uint8_t bytes[8], uint8_t out[16]) {
  const uint32_t c0 = uint32_t(bytes[0]) | (uint32_t(bytes[1]) << 8);
  const uint32_t c1 = uint32_t(bytes[2]) | (uint32_t(bytes[3]) << 8);
  const uint32_t selectors = uint32_t(bytes[4]) | (uint32_t(bytes[5]) << 8) |
                             (uint32_t(bytes[6]) << 16) | (uint32_t(bytes[7]) << 24);
  uint32_t p0[3], p1[3];
  Expand565(c0, p0);
  Expand565(c1, p1);
  const bool swap = p1[0] + p1[1] + p1[2] < p0[0] + p0[1] + p0[2];
  const uint32_t* e0 = swap ? p1 : p0;
  const uint32_t* e1 = swap ? p0 : p1;
  const bool four_colors = c0 > c1;
  uint32_t block[4] = {0, 0, 0, 0};
  PutBits(block, 0, 11, kBlockMode2Bit);
  PutBits(block, 13, 4, kCemRgb);
  for (uint32_t channel = 0; channel < 3; ++channel) {
    PutBits(block, 17 + 16 * channel, 8, e0[channel]);
    PutBits(block, 25 + 16 * channel, 8, e1[channel]);
  }
  for (uint32_t pixel = 0; pixel < 16; ++pixel) {
    const uint32_t selector = (selectors >> (pixel * 2u)) & 3u;
    // 4-color: p0, p1, (2 p0 + p1) / 3, (p0 + 2 p1) / 3 -> weights 0, 64, 21, 43. 3-color blocks
    // get here with codes 0 and 1 (and 2 only when p0 == p1): any other code reads as p0.
    uint32_t q = selector == 0u ? 0u
                 : selector == 1u ? 3u
                 : four_colors    ? (selector == 2u ? 1u : 2u)
                                  : 0u;
    if (swap) q = 3u - q;
    PutWeight(block, pixel, 2, q);
  }
  StoreBlock(block, out);
}

}  // namespace rex::graphics::xnative::astc
