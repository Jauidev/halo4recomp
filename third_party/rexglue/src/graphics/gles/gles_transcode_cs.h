#pragma once

// DXT1-5 / DXT3A -> ETC2 and DXN / CTX1 / DXT5A -> EAC on the GPU (GLES compute): the ES form of
// xnative/texture_detile_cs.glsl's TranscodeBlock / TranscodeEacBlock (same integer arithmetic
// and loop order as xnative/etc2_encode.h, so the bytes match GlesTranscodeBlock's), with its
// detiling and endian swap (texture_util::GetTiledOffset2D, CopySwapBlock). The source is the
// texture's guest bytes (GlesTextureData gpu_transcode); blocks of 2 (8-byte) or 4 (16-byte)
// words. The output is tightly packed rows of `columns` blocks, ready for glCompressedTexSubImage
// from a GL_PIXEL_UNPACK_BUFFER. One invocation per 4x4 block; a block outside the source is
// written as zeros.
//
// u_job: x mode (6 DXT1 -> ETC2 RGB8A1, 7 DXT2/3, 8 DXT4/5, 9 DXT3A -> ETC2 RGBA8, 10 DXN -> EAC
// RG11, 11 CTX1 -> EAC RG11, 12 DXT5A -> EAC R11), y columns, z rows, w flags (bit 0 tiled,
// bits 4-5 xenos::Endian).
// u_source: x the level's first byte, y pitch (blocks), z packed x, w packed y (blocks).
// u_offsets: x first destination word, y source size in words.

namespace rex::graphics::gles {

inline constexpr char kTranscodeComputeShader[] = R"(#version 320 es
precision highp float;
precision highp int;
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(std430, binding = 0) readonly buffer SourceWords { uint source_words[]; };
layout(std430, binding = 1) writeonly buffer DestinationWords { uint destination_words[]; };

uniform uvec4 u_job;
uniform uvec4 u_source;
uniform uvec2 u_offsets;

uint g_endian;

// texture_util::GetTiledOffset2D.
int TiledOffset2D(int x, int y, uint pitch, int log2_bytes) {
  int p = int((pitch + 31u) & ~31u);
  int macro_bits = ((x >> 5) + (y >> 5) * (p >> 5)) << (log2_bytes + 7);
  int micro = ((x & 7) + ((y & 0xE) << 2)) << log2_bytes;
  int offset = macro_bits + ((micro & ~0xF) << 1) + (micro & 0xF) + ((y & 1) << 4);
  return ((offset & ~0x1FF) << 3) + ((y & 16) << 7) + ((offset & 0x1C0) << 2) +
         (((((y & 8) >> 2) + (x >> 3)) & 3) << 6) + (offset & 0x3F);
}

// A source word as CopySwapBlock leaves it (xenos::Endian on a little-endian 32-bit load).
uint Load(uint index) {
  uint word = source_words[index];
  if (g_endian == 1u) return ((word & 0x00FF00FFu) << 8) | ((word >> 8) & 0x00FF00FFu);
  if (g_endian == 2u) {
    return (word << 24) | ((word & 0xFF00u) << 8) | ((word >> 8) & 0xFF00u) | (word >> 24);
  }
  if (g_endian == 3u) return (word << 16) | (word >> 16);
  return word;
}

uvec4 Expand565(uint color) {
  uint r = (color >> 11) & 31u, g = (color >> 5) & 63u, b = color & 31u;
  return uvec4((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2), 255u);
}

uvec4 DecodeBC1(uint c, uint s, bool three_color_mode_allowed, uint pixel) {
  uint c0 = c & 0xFFFFu, c1 = c >> 16;
  uvec4 p0 = Expand565(c0), p1 = Expand565(c1);
  uint selector = (s >> (pixel * 2u)) & 3u;
  if (selector == 0u) return p0;
  if (selector == 1u) return p1;
  if (c0 > c1 || !three_color_mode_allowed) {
    return selector == 2u ? uvec4((2u * p0.rgb + p1.rgb + 1u) / 3u, 255u)
                          : uvec4((p0.rgb + 2u * p1.rgb + 1u) / 3u, 255u);
  }
  return selector == 2u ? uvec4((p0.rgb + p1.rgb) / 2u, 255u) : uvec4(0u);
}

uint DecodeBC4(uint a0, uint a1, uint pixel) {
  uint e0 = a0 & 0xFFu, e1 = (a0 >> 8) & 0xFFu;
  uint lo = (a0 >> 16) | (a1 << 16), hi = a1 >> 16;
  uint bit = pixel * 3u;
  uint selector;
  if (bit + 3u <= 32u) {
    selector = (lo >> bit) & 7u;
  } else if (bit >= 32u) {
    selector = (hi >> (bit - 32u)) & 7u;
  } else {
    selector = ((lo >> bit) | (hi << (32u - bit))) & 7u;
  }
  if (selector == 0u) return e0;
  if (selector == 1u) return e1;
  if (e0 > e1) return ((8u - selector) * e0 + (selector - 1u) * e1) / 7u;
  if (selector == 6u) return 0u;
  if (selector == 7u) return 255u;
  return ((6u - selector) * e0 + (selector - 1u) * e1) / 5u;
}

uint PackRGBA8(uvec4 c) { return c.r | (c.g << 8) | (c.b << 16) | (c.a << 24); }

const int kColorModifiers[16] = int[16](2, 8, 5, 17, 9, 29, 13, 42, 18, 60, 24, 80, 33, 106,
                                        47, 183);
const int kAlphaModifiers[128] = int[128](
    -3, -6, -9, -15, 2, 5, 8, 14, -3, -7, -10, -13, 2, 6, 9, 12,
    -2, -5, -8, -13, 1, 4, 7, 12, -2, -4, -6, -13, 1, 3, 5, 12,
    -3, -6, -8, -12, 2, 5, 7, 11, -3, -7, -9, -11, 2, 6, 8, 10,
    -4, -7, -8, -11, 3, 6, 7, 10, -3, -5, -8, -11, 2, 4, 7, 10,
    -2, -6, -8, -10, 1, 5, 7, 9, -2, -5, -8, -10, 1, 4, 7, 9,
    -2, -4, -8, -10, 1, 3, 7, 9, -2, -5, -7, -10, 1, 4, 6, 9,
    -3, -4, -7, -10, 2, 3, 6, 9, -1, -2, -3, -10, 0, 1, 2, 9,
    -4, -6, -8, -9, 3, 5, 7, 8, -3, -5, -7, -9, 2, 4, 6, 8);

uint g_texels[16];

int Clamp255(int value) { return clamp(value, 0, 255); }

int ColorError(int r, int g, int b, uint texel) {
  int dr = r - int(texel & 0xFFu), dg = g - int((texel >> 8) & 0xFFu),
      db = b - int((texel >> 16) & 0xFFu);
  return 3 * dr * dr + 6 * dg * dg + db * db;
}

bool Transparent(uint texel) { return (texel >> 24) < 128u; }

uint SubblockTexel(uint flip, uint sub, uint i) {
  uint x = flip != 0u ? (i & 3u) : sub * 2u + (i >> 2);
  uint y = flip != 0u ? sub * 2u + (i >> 2) : (i & 3u);
  return y * 4u + x;
}

int FitSubblock(uint flip, uint sub, int r, int g, int b, bool punchthrough,
                bool transparent_block, out uint table, out uint chosen) {
  int best = 0x7FFFFFFF;
  table = 0u;
  chosen = 0u;
  for (uint t = 0u; t < 8u; ++t) {
    int inner = kColorModifiers[t * 2u], outer = kColorModifiers[t * 2u + 1u];
    int modifiers[4] = int[4](transparent_block ? 0 : inner, outer, -inner, -outer);
    int error = 0;
    uint trial = 0u;
    for (uint i = 0u; i < 8u; ++i) {
      uint texel = g_texels[SubblockTexel(flip, sub, i)];
      if (punchthrough && Transparent(texel)) {
        trial |= 2u << (i * 2u);
        continue;
      }
      int texel_best = 0x7FFFFFFF;
      uint texel_index = 0u;
      for (uint k = 0u; k < 4u; ++k) {
        if (transparent_block && k == 2u) continue;
        int m = modifiers[k];
        int e = ColorError(Clamp255(r + m), Clamp255(g + m), Clamp255(b + m), texel);
        if (e < texel_best) {
          texel_best = e;
          texel_index = k;
        }
      }
      trial |= texel_index << (i * 2u);
      error += texel_best;
    }
    if (error < best) {
      best = error;
      table = t;
      chosen = trial;
    }
  }
  return best;
}

int Expand4(int c) { return c * 17; }
int Expand5(int c) { return (c << 3) | (c >> 2); }

uvec2 EncodeColorBlock(bool punchthrough) {
  bool transparent_block = false;
  if (punchthrough) {
    for (uint i = 0u; i < 16u; ++i) transparent_block = transparent_block || Transparent(g_texels[i]);
  }
  int best_error = 0x7FFFFFFF;
  uvec2 best_block = uvec2(0u);
  for (uint flip = 0u; flip < 2u; ++flip) {
    ivec3 average[2];
    for (uint sub = 0u; sub < 2u; ++sub) {
      ivec3 sum = ivec3(0);
      int count = 0;
      for (uint i = 0u; i < 8u; ++i) {
        uint texel = g_texels[SubblockTexel(flip, sub, i)];
        if (punchthrough && Transparent(texel)) continue;
        sum += ivec3(int(texel & 0xFFu), int((texel >> 8) & 0xFFu), int((texel >> 16) & 0xFFu));
        ++count;
      }
      average[sub] = count != 0 ? (sum + count / 2) / count : ivec3(0);
    }
    ivec3 delta_q = (average[1] * 31 + 127) / 255 - (average[0] * 31 + 127) / 255;
    bool delta_fits =
        all(greaterThanEqual(delta_q, ivec3(-4))) && all(lessThanEqual(delta_q, ivec3(3)));
    for (uint mode = 0u; mode < (punchthrough || delta_fits ? 1u : 2u); ++mode) {
      int levels = mode == 0u ? 31 : 15;
      int error = 0;
      ivec3 base[2] = ivec3[2](ivec3(0), ivec3(0));
      uint tables[2] = uint[2](0u, 0u);
      uint chosen[2] = uint[2](0u, 0u);
      for (uint sub = 0u; sub < 2u; ++sub) {
        bool tied = mode == 0u && sub == 1u;
        ivec3 low = tied ? max(base[0] - 4, ivec3(0)) : ivec3(0);
        ivec3 high = tied ? min(base[0] + 3, ivec3(31)) : ivec3(levels);
        ivec3 quantized = (average[sub] * levels + 127) / 255;
        if (tied) quantized = clamp(quantized, low, high);
        ivec3 expanded = mode == 0u
            ? ivec3(Expand5(quantized.x), Expand5(quantized.y), Expand5(quantized.z))
            : ivec3(Expand4(quantized.x), Expand4(quantized.y), Expand4(quantized.z));
        uint table, trial;
        error += FitSubblock(flip, sub, expanded.x, expanded.y, expanded.z, punchthrough,
                             transparent_block, table, trial);
        tables[sub] = table;
        chosen[sub] = trial;
        base[sub] = quantized;
      }
      if (error >= best_error) continue;
      best_error = error;
      uint high_word;
      if (mode == 0u) {
        // The 3-bit two's complement deltas (base[1] - base[0] is within -4..3; + 8 keeps the
        // conversion to unsigned non-negative).
        uvec3 delta = uvec3(base[1] - base[0] + 8) & 7u;
        high_word = (uint(base[0].x) << 27) | (delta.x << 24) | (uint(base[0].y) << 19) |
                    (delta.y << 16) | (uint(base[0].z) << 11) | (delta.z << 8);
        high_word |= punchthrough ? (transparent_block ? 0u : 2u) : 2u;
      } else {
        high_word = (uint(base[0].x) << 28) | (uint(base[1].x) << 24) |
                    (uint(base[0].y) << 20) | (uint(base[1].y) << 16) |
                    (uint(base[0].z) << 12) | (uint(base[1].z) << 8);
      }
      high_word |= (tables[0] << 5) | (tables[1] << 2) | flip;
      uint low_word = 0u;
      for (uint sub = 0u; sub < 2u; ++sub) {
        for (uint i = 0u; i < 8u; ++i) {
          uint texel = SubblockTexel(flip, sub, i);
          uint j = (texel & 3u) * 4u + (texel >> 2);
          uint index = (chosen[sub] >> (i * 2u)) & 3u;
          low_word |= ((index >> 1) << (j + 16u)) | ((index & 1u) << j);
        }
      }
      best_block = uvec2(high_word, low_word);
    }
  }
  return best_block;
}

uvec2 EncodeAlphaBlock() {
  int low = 255, high = 0;
  for (uint i = 0u; i < 16u; ++i) {
    int a = int(g_texels[i] >> 24);
    low = min(low, a);
    high = max(high, a);
  }
  int best_error = 0x7FFFFFFF;
  uint best_base = uint(low), best_multiplier = 1u, best_table = 13u;
  uint best_indices_high = 0x9249u, best_indices_low = 0x24924924u;
  if (low != high) {
    for (uint t = 0u; t < 16u; ++t) {
      int table_low = kAlphaModifiers[t * 8u + 3u], table_high = kAlphaModifiers[t * 8u + 7u];
      int span = table_high - table_low;
      int m = clamp((high - low + span / 2) / span, 1, 15);
      int base = Clamp255(((low + high) - (table_low + table_high) * m + 1) >> 1);
      int error = 0;
      uint indices_high = 0u, indices_low = 0u;
      for (uint i = 0u; i < 16u; ++i) {
        int a = int(g_texels[i] >> 24);
        int texel_best = 0x7FFFFFFF;
        uint chosen = 0u;
        for (uint k = 0u; k < 8u; ++k) {
          int d = Clamp255(base + kAlphaModifiers[t * 8u + k] * m) - a;
          if (d * d < texel_best) {
            texel_best = d * d;
            chosen = k;
          }
        }
        error += texel_best;
        uint j = (i & 3u) * 4u + (i >> 2);
        uint shift = 45u - 3u * j;
        if (shift >= 32u) {
          indices_high |= chosen << (shift - 32u);
        } else {
          indices_low |= chosen << shift;
          if (shift > 29u) indices_high |= chosen >> (32u - shift);
        }
      }
      if (error < best_error) {
        best_error = error;
        best_base = uint(base);
        best_multiplier = uint(m);
        best_table = t;
        best_indices_high = indices_high;
        best_indices_low = indices_low;
      }
    }
  }
  return uvec2((best_base << 24) | (best_multiplier << 20) | (best_table << 16) |
                   (best_indices_high & 0xFFFFu),
               best_indices_low);
}

uint ByteSwap(uint word) {
  return (word << 24) | ((word & 0xFF00u) << 8) | ((word >> 8) & 0xFF00u) | (word >> 24);
}

void TranscodeEacBlock(uint mode, uint s, uint d) {
  uint w0 = Load(s), w1 = Load(s + 1u);
  uint w2 = 0u, w3 = 0u;
  if (mode == 10u) {
    w2 = Load(s + 2u);
    w3 = Load(s + 3u);
  }
  uint channels = mode == 12u ? 1u : 2u;
  for (uint channel = 0u; channel < channels; ++channel) {
    for (uint pixel = 0u; pixel < 16u; ++pixel) {
      uint value;
      if (mode == 11u) {
        uint e0 = channel == 0u ? (w0 >> 8) & 0xFFu : w0 & 0xFFu;
        uint e1 = channel == 0u ? w0 >> 24 : (w0 >> 16) & 0xFFu;
        uint selector = (w1 >> (pixel * 2u)) & 3u;
        value = selector == 0u   ? e0
                : selector == 1u ? e1
                : selector == 2u ? (2u * e0 + e1) / 3u
                                 : (e0 + 2u * e1) / 3u;
      } else {
        value = channel == 0u ? DecodeBC4(w0, w1, pixel) : DecodeBC4(w2, w3, pixel);
      }
      g_texels[pixel] = value << 24;
    }
    uvec2 eac = EncodeAlphaBlock();
    destination_words[d + channel * 2u] = ByteSwap(eac.x);
    destination_words[d + channel * 2u + 1u] = ByteSwap(eac.y);
  }
}

void TranscodeBlock(uint mode, uint s, uint d) {
  uint w0 = Load(s), w1 = Load(s + 1u);
  uint w2 = 0u, w3 = 0u;
  if (mode == 7u || mode == 8u) {
    w2 = Load(s + 2u);
    w3 = Load(s + 3u);
  }
  for (uint pixel = 0u; pixel < 16u; ++pixel) {
    uvec4 c;
    if (mode == 6u) {
      c = DecodeBC1(w0, w1, true, pixel);
    } else if (mode == 7u) {
      c = DecodeBC1(w2, w3, false, pixel);
      uint nibble = pixel < 8u ? (w0 >> (pixel * 4u)) : (w1 >> ((pixel - 8u) * 4u));
      c.a = (nibble & 15u) * 17u;
    } else if (mode == 8u) {
      c = DecodeBC1(w2, w3, false, pixel);
      c.a = DecodeBC4(w0, w1, pixel);
    } else {
      uint nibble = pixel < 8u ? (w0 >> (pixel * 4u)) : (w1 >> ((pixel - 8u) * 4u));
      c = uvec4(0u, 0u, 0u, (nibble & 15u) * 17u);
    }
    g_texels[pixel] = PackRGBA8(c);
  }
  if (mode == 6u) {
    uvec2 color = EncodeColorBlock(true);
    destination_words[d] = ByteSwap(color.x);
    destination_words[d + 1u] = ByteSwap(color.y);
    return;
  }
  uvec2 alpha = EncodeAlphaBlock();
  uvec2 color = EncodeColorBlock(false);
  destination_words[d] = ByteSwap(alpha.x);
  destination_words[d + 1u] = ByteSwap(alpha.y);
  destination_words[d + 2u] = ByteSwap(color.x);
  destination_words[d + 3u] = ByteSwap(color.y);
}

void main() {
  uvec2 id = gl_GlobalInvocationID.xy;
  uint mode = u_job.x;
  if (id.x >= u_job.y || id.y >= u_job.z) return;
  uint source_block_words = (mode == 6u || mode == 9u || mode == 11u || mode == 12u) ? 2u : 4u;
  uint destination_block_words = (mode == 6u || mode == 12u) ? 2u : 4u;
  uint d = u_offsets.x + (id.y * u_job.y + id.x) * destination_block_words;
  int log2_bytes = source_block_words == 2u ? 3 : 4;
  uint sx = u_source.z + id.x, sy = u_source.w + id.y;
  uint offset = (u_job.w & 1u) != 0u
                    ? uint(TiledOffset2D(int(sx), int(sy), u_source.y, log2_bytes))
                    : (sy * u_source.y + sx) << uint(log2_bytes);
  uint s = (u_source.x + offset) >> 2;
  if (s + source_block_words > u_offsets.y) {
    for (uint i = 0u; i < destination_block_words; ++i) destination_words[d + i] = 0u;
    return;
  }
  g_endian = (u_job.w >> 4) & 3u;
  if (mode >= 10u) {
    TranscodeEacBlock(mode, s, d);
  } else {
    TranscodeBlock(mode, s, d);
  }
}
)";

}  // namespace rex::graphics::gles
