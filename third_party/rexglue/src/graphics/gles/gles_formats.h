#pragma once

// Xenos formats and enums as OpenGL ES 3.2 sees them (rex_gles). The texture side follows the
// Vulkan renderer's ConvertTextureFormat / GetNativeHostFormatSwizzle (graphics_system.cpp); the
// vertex side its ConvertVertexElementFormat / GetCompatibleVertexFormat.

#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>

#include <cstdint>

#include <rex/graphics/pipeline/texture/info.h>
#include <rex/graphics/xenos.h>

namespace rex::graphics::gles {

// ---------- textures ----------

// How a guest texture format is stored on the host. block_decode: the guest blocks are decoded on
// the CPU to the host format (DXT without S3TC, CTX1, DXN, DXT5A). compressed: uploaded as blocks.
struct GlesTextureFormat {
  GLenum internal_format = 0;  // 0: not supported
  GLenum format = 0;
  GLenum type = 0;
  bool compressed = false;
  bool depth = false;
  // The host texel's components as the guest format's (XE_GPU_TEXTURE_SWIZZLE, 3 bits each),
  // composed with the fetch constant's swizzle into GL_TEXTURE_SWIZZLE_*.
  uint32_t host_swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA;
  // The guest format whose block layout the payload has (for the conversion loop).
  xenos::TextureFormat payload_format = xenos::TextureFormat::k_8_8_8_8;
};

enum class GlesDxtPath : uint8_t {
  kDecode,      // to RGBA8 on the CPU
  kCompressed,  // GL_EXT_texture_compression_s3tc
};

// Bytes per 4x4 block of the compressed formats GetTextureFormat returns.
inline uint32_t CompressedBlockBytes(GLenum internal_format) {
  switch (internal_format) {
    case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
    case GL_COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2:
    case GL_COMPRESSED_R11_EAC:
      return 8;
    default:
      return 16;
  }
}

// The ETC2 / EAC formats the block formats are transcoded to without S3TC (core in ES 3.0).
inline bool IsTranscodedFormat(GLenum internal_format) {
  return internal_format == GL_COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2 ||
         internal_format == GL_COMPRESSED_RGBA8_ETC2_EAC ||
         internal_format == GL_COMPRESSED_RG11_EAC || internal_format == GL_COMPRESSED_R11_EAC;
}

// etc2: the block formats GL cannot sample as they are (DXT without S3TC, DXN, CTX1, DXT5A) are
// transcoded to ETC2 / EAC instead of decoded (graphics_system.cpp g_transcode_dxt_to_etc2 and
// g_transcode_to_eac): DXT1 -> ETC2 RGB8A1, DXT2/3, DXT4/5 and DXT3A -> ETC2 RGBA8, DXN and CTX1
// -> EAC RG11, DXT5A -> EAC R11. Not for 3D textures (ES has no compressed 3D ETC2).
inline GlesTextureFormat GetTextureFormat(xenos::TextureFormat guest_format, bool s3tc,
                                          bool etc2 = false) {
  using F = xenos::TextureFormat;
  GlesTextureFormat result;
  const F base = GetBaseFormat(guest_format);
  if (etc2) {
    switch (base) {
      case F::k_DXT1:
        if (s3tc) break;
        result = {GL_COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2, 0, 0, true};
        result.payload_format = F::k_DXT1;  // 8 bytes per 4x4 block
        return result;
      case F::k_DXT2_3:
      case F::k_DXT4_5:
        if (s3tc) break;
        result = {GL_COMPRESSED_RGBA8_ETC2_EAC, 0, 0, true};
        result.payload_format = F::k_DXT4_5;  // 16 bytes per 4x4 block
        return result;
      case F::k_DXT3A:
        result = {GL_COMPRESSED_RGBA8_ETC2_EAC, 0, 0, true};
        result.payload_format = F::k_DXT4_5;
        result.host_swizzle = XE_GPU_MAKE_TEXTURE_SWIZZLE(A, A, A, A);
        return result;
      case F::k_DXN:
      case F::k_CTX1:
        result = {GL_COMPRESSED_RG11_EAC, 0, 0, true};
        result.payload_format = F::k_DXN;  // 16 bytes per 4x4 block
        result.host_swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RGGG;
        return result;
      case F::k_DXT5A:
        result = {GL_COMPRESSED_R11_EAC, 0, 0, true};
        result.payload_format = F::k_DXT5A;  // 8 bytes per 4x4 block
        result.host_swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR;
        return result;
      default:
        break;
    }
  }
  switch (base) {
    case F::k_8:
      result = {GL_R8, GL_RED, GL_UNSIGNED_BYTE};
      result.host_swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR;
      result.payload_format = F::k_8;
      break;
    case F::k_8_8:
      result = {GL_RG8, GL_RG, GL_UNSIGNED_BYTE};
      result.host_swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RGGG;
      result.payload_format = F::k_8_8;
      break;
    case F::k_8_8_8_8:
    case F::k_8_8_8_8_A:
      result = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE};
      result.payload_format = F::k_8_8_8_8;
      break;
    case F::k_2_10_10_10:
      result = {GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV};
      result.payload_format = F::k_2_10_10_10;
      break;
    case F::k_4_4_4_4:
      // After the capture's nibble rotation (as the Vulkan renderer's B4G4R4A4): GL's RGBA4 has
      // R and B the other way round.
      result = {GL_RGBA4, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4};
      result.host_swizzle = XE_GPU_MAKE_TEXTURE_SWIZZLE(B, G, R, A);
      result.payload_format = F::k_4_4_4_4;
      break;
    case F::k_16_16_16_16_FLOAT:
      result = {GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT};
      result.payload_format = base;
      break;
    // 16-bit fixed point: converted to half floats by the capture (gles_capture.cpp).
    case F::k_16_16_16_16:
    case F::k_16_16_16_16_EXPAND:
      result = {GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT};
      result.payload_format = F::k_16_16_16_16_FLOAT;
      break;
    case F::k_16_16:
    case F::k_16_16_EXPAND:
      result = {GL_RG16F, GL_RG, GL_HALF_FLOAT};
      result.host_swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RGGG;
      result.payload_format = F::k_16_16_FLOAT;
      break;
    case F::k_16:
    case F::k_16_EXPAND:
      result = {GL_R16F, GL_RED, GL_HALF_FLOAT};
      result.host_swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR;
      result.payload_format = F::k_16_FLOAT;
      break;
    case F::k_16_16_FLOAT:
      result = {GL_RG16F, GL_RG, GL_HALF_FLOAT};
      result.host_swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RGGG;
      result.payload_format = F::k_16_16_FLOAT;
      break;
    case F::k_32_FLOAT:
      result = {GL_R32F, GL_RED, GL_FLOAT};
      result.host_swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR;
      result.payload_format = F::k_32_FLOAT;
      break;
    case F::k_32_32_FLOAT:
      result = {GL_RG32F, GL_RG, GL_FLOAT};
      result.host_swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RGGG;
      result.payload_format = F::k_32_32_FLOAT;
      break;
    case F::k_32_32_32_32_FLOAT:
      result = {GL_RGBA32F, GL_RGBA, GL_FLOAT};
      result.payload_format = F::k_32_32_32_32_FLOAT;
      break;
    case F::k_DXT1:
      if (s3tc) {
        result = {GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, 0, 0, true};
        result.payload_format = F::k_DXT1;
      } else {
        result = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE};
        result.payload_format = F::k_8_8_8_8;
      }
      break;
    case F::k_DXT2_3:
    case F::k_DXT3A:
      if (s3tc && base == F::k_DXT2_3) {
        result = {GL_COMPRESSED_RGBA_S3TC_DXT3_EXT, 0, 0, true};
        result.payload_format = F::k_DXT2_3;
      } else {
        result = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE};
        result.payload_format = F::k_8_8_8_8;
      }
      if (base == F::k_DXT3A) result.host_swizzle = XE_GPU_MAKE_TEXTURE_SWIZZLE(A, A, A, A);
      break;
    case F::k_DXT4_5:
      if (s3tc) {
        result = {GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, 0, 0, true};
        result.payload_format = F::k_DXT4_5;
      } else {
        result = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE};
        result.payload_format = F::k_8_8_8_8;
      }
      break;
    case F::k_DXN:
    case F::k_CTX1:
      result = {GL_RG8, GL_RG, GL_UNSIGNED_BYTE};
      result.host_swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RGGG;
      result.payload_format = F::k_8_8;
      break;
    case F::k_DXT5A:
      result = {GL_R8, GL_RED, GL_UNSIGNED_BYTE};
      result.host_swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR;
      result.payload_format = F::k_8;
      break;
    case F::k_24_8:
    case F::k_24_8_FLOAT:
      // Only as resolve destinations (GPU-written): the depth surface's own format.
      result = {GL_DEPTH32F_STENCIL8, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV};
      result.depth = true;
      result.host_swizzle = xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR;
      result.payload_format = base;
      break;
    default:
      break;
  }
  return result;
}

// The guest fetch swizzle composed with the host format's (graphics_system.cpp
// GuestToNativeHostSwizzle): per component, the host component or 0/1.
inline uint32_t ComposeSwizzle(uint32_t guest_swizzle, uint32_t host_format_swizzle) {
  uint32_t host = 0;
  for (uint32_t i = 0; i < 4; ++i) {
    const uint32_t guest_component = (guest_swizzle >> (3 * i)) & 0b111;
    const uint32_t component = guest_component >= xenos::XE_GPU_TEXTURE_SWIZZLE_0
                                   ? guest_component & 0b101
                                   : (host_format_swizzle >> (3 * guest_component)) & 0b111;
    host |= component << (3 * i);
  }
  return host;
}

inline GLint SwizzleComponentToGl(uint32_t component) {
  switch (component & 7u) {
    case 0: return GL_RED;
    case 1: return GL_GREEN;
    case 2: return GL_BLUE;
    case 3: return GL_ALPHA;
    case 4: return GL_ZERO;
    default: return GL_ONE;
  }
}

// ---------- render targets ----------

struct GlesSurfaceFormat {
  GLenum internal_format = 0;  // 0: not supported
  GLenum format = 0;
  GLenum type = 0;
  bool depth = false;
  bool is_float = false;
  // The texture format a resolve of this surface produces (and its sampled views use).
  xenos::TextureFormat texture_format = xenos::TextureFormat::k_8_8_8_8;
};

inline constexpr uint32_t kD3dFmtA8R8G8B8 = 0x18280186;
inline constexpr uint32_t kD3dFmtA16B16G16R16F2 = 0x1A2201BF;
inline constexpr uint32_t kD3dFmtD24FS8 = 0x1A220197;
inline constexpr uint32_t kD3dFmtR32F = 0x2DA2ABA4;
inline constexpr uint32_t kD3dFmtG16R16F = 0x2D22AB9F;
inline constexpr uint32_t kD3dFmtG16R16F2 = 0x2D20AB8D;

// graphics_system.cpp ConvertSurfaceFormat: the D3DFORMAT, and for colour the EDRAM format in
// RB_COLOR_INFO (the surface's +28) bits 16-19: the 7e3 floats need a float target.
inline GlesSurfaceFormat GetSurfaceFormat(const xnative::SurfaceDescriptor& surface, bool depth,
                                          bool float_targets) {
  using F = xenos::TextureFormat;
  GlesSurfaceFormat result;
  if (depth) {
    const uint32_t texture_format = surface.format & 0x3F;
    if (surface.format == kD3dFmtD24FS8 || texture_format == 22 || texture_format == 23) {
      // Both depths in the float one (graphics_system.cpp does the same with D32_SFLOAT_S8).
      result = {GL_DEPTH32F_STENCIL8, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, true};
      result.texture_format = texture_format == 23 || surface.format == kD3dFmtD24FS8
                                  ? F::k_24_8_FLOAT
                                  : F::k_24_8;
    }
    return result;
  }
  const auto rgba16f = [&] {
    GlesSurfaceFormat f{GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, false, true};
    f.texture_format = F::k_16_16_16_16_FLOAT;
    return float_targets ? f : GlesSurfaceFormat{GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE};
  };
  const auto edram_format = xenos::ColorRenderTargetFormat((surface.address >> 16) & 0xF);
  if (edram_format == xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT ||
      edram_format == xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16 ||
      edram_format == xenos::ColorRenderTargetFormat::k_16_16_16_16 ||
      edram_format == xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT) {
    // 7e3 floats (up to 31.875) and 64-bit 16:16:16:16 (fixed -32..32 or FP16: Halo 4 0x1A20AB55):
    // backed by RGBA16F, matching Vulkan ConvertSurfaceFormat.
    return rgba16f();
  }
  if (edram_format == xenos::ColorRenderTargetFormat::k_16_16 ||
      edram_format == xenos::ColorRenderTargetFormat::k_16_16_FLOAT) {
    result = {GL_RG16F, GL_RG, GL_HALF_FLOAT, false, true};
    result.texture_format = F::k_16_16_FLOAT;
    return float_targets ? result : GlesSurfaceFormat{};
  }
  if (edram_format == xenos::ColorRenderTargetFormat::k_32_FLOAT) {
    result = {GL_R32F, GL_RED, GL_FLOAT, false, true};
    result.texture_format = F::k_32_FLOAT;
    return float_targets ? result : GlesSurfaceFormat{};
  }
  if (edram_format == xenos::ColorRenderTargetFormat::k_32_32_FLOAT) {
    result = {GL_RG32F, GL_RG, GL_FLOAT, false, true};
    result.texture_format = F::k_32_32_FLOAT;
    return float_targets ? result : GlesSurfaceFormat{};
  }
  if (edram_format == xenos::ColorRenderTargetFormat::k_2_10_10_10 ||
      edram_format == xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10) {
    // The unorm view of those bits (Halo 3 and Gears of War 3, as graphics_system.cpp): the real
    // bits, which a resolve from the float view encodes (IsSurface7e3Float / IsSurface7e3Raw).
    result = {GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV};
    result.texture_format = F::k_2_10_10_10;
    return result;
  }
  switch (surface.format) {
    case kD3dFmtA8R8G8B8:
      result = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE};
      return result;
    case kD3dFmtA16B16G16R16F2:
      return rgba16f();
    case kD3dFmtR32F:
      result = {GL_R32F, GL_RED, GL_FLOAT, false, true};
      result.texture_format = F::k_32_FLOAT;
      return float_targets ? result : GlesSurfaceFormat{};
    case kD3dFmtG16R16F:
    case kD3dFmtG16R16F2:
      result = {GL_RG16F, GL_RG, GL_HALF_FLOAT, false, true};
      result.texture_format = F::k_16_16_FLOAT;
      return float_targets ? result : GlesSurfaceFormat{};
    default:
      break;
  }
  switch (surface.format & 0x3F) {
    case 6:  // k_8_8_8_8
      result = {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE};
      return result;
    case 7:
    case 54:
      return rgba16f();
    case 13:  // k_16_16_EDRAM
    case 25:  // k_16_16
    case 28:  // k_16_16_EXPAND
    case 31:  // k_16_16_FLOAT
      result = {GL_RG16F, GL_RG, GL_HALF_FLOAT, false, true};
      result.texture_format = F::k_16_16_FLOAT;
      return float_targets ? result : GlesSurfaceFormat{};
    case 21:  // k_16_16_16_16_EDRAM (0x1A20AB55)
    case 26:  // k_16_16_16_16
    case 29:  // k_16_16_16_16_EXPAND
    case 32:  // k_16_16_16_16_FLOAT
      return rgba16f();
    case 36:  // k_32_FLOAT
      result = {GL_R32F, GL_RED, GL_FLOAT, false, true};
      result.texture_format = F::k_32_FLOAT;
      return float_targets ? result : GlesSurfaceFormat{};
    case 37:  // k_32_32_FLOAT
      result = {GL_RG32F, GL_RG, GL_FLOAT, false, true};
      result.texture_format = F::k_32_32_FLOAT;
      return float_targets ? result : GlesSurfaceFormat{};
    default:
      return {};
  }
}

// The EDRAM's 7e3 views (graphics_system.cpp Native7e3Conversion): the float one (formats 3, 12)
// and the unorm "raw bits" one (2, 10) of the same bits.
inline bool IsSurface7e3Float(const xnative::SurfaceDescriptor& surface) {
  const uint32_t format = (surface.address >> 16) & 0xFu;
  return format == 3u || format == 12u;
}
inline bool IsSurface7e3Raw(const xnative::SurfaceDescriptor& surface) {
  const uint32_t format = (surface.address >> 16) & 0xFu;
  return format == 2u || format == 10u;
}

// ---------- vertices ----------

enum class GlesNumeric : uint8_t { kFloat, kSigned, kUnsigned };

struct GlesVertexFormat {
  GLint size = 0;  // 0: not supported
  GLenum type = 0;
  GLboolean normalized = GL_FALSE;
  bool integer = false;  // glVertexAttribIFormat
  // Conversions of the converted (word-swapped) payload, per element (ConvertGuestVertexPayload).
  bool swap_16 = false;      // 16-bit components swapped back
  bool swap_r_b = false;     // D3DCOLOR's B, R to R, B
  bool dec3n_w = false;      // DEC3N: w = 1 in the high bits
  uint8_t packed_10_11 = 0;  // 1 HEND3N, 2 DHEN3N: to 10:10:10:2 signed; 3 UHEND3N: unsigned
  bool float4_to_uint = false;
};

// The declaration type (D3DDECLTYPE as the Xenos format word) read by an input of this numeric
// type. GL has the scaled reads Vulkan needs SSCALED for: a non-normalized integer read as float.
inline GlesVertexFormat GetVertexFormat(uint32_t type, GlesNumeric input) {
  GlesVertexFormat f;
  const bool float_input = input == GlesNumeric::kFloat;
  const auto integer = [&](GLint size, GLenum gl_type) {
    f.size = size;
    f.type = gl_type;
    f.integer = !float_input;
    f.normalized = GL_FALSE;
  };
  switch (type) {
    case 0x2C83A4: f.size = 1; f.type = GL_FLOAT; break;
    case 0x2C23A5: f.size = 2; f.type = GL_FLOAT; break;
    case 0x2A23B9: f.size = 3; f.type = GL_FLOAT; break;
    case 0x1A23A6:
      if (input == GlesNumeric::kUnsigned) {
        f.size = 4;
        f.type = GL_UNSIGNED_INT;
        f.integer = true;
        f.float4_to_uint = true;
      } else {
        f.size = 4;
        f.type = GL_FLOAT;
      }
      break;
    case 0x182886:  // D3DCOLOR (B8G8R8A8)
      f.size = 4;
      f.type = GL_UNSIGNED_BYTE;
      f.swap_r_b = true;
      if (float_input) {
        f.normalized = GL_TRUE;
      } else {
        f.integer = true;
      }
      break;
    case 0x1A2286:  // UBYTE4
      integer(4, GL_UNSIGNED_BYTE);
      break;
    case 0x1A2386:
      integer(4, float_input ? GL_BYTE : GL_UNSIGNED_BYTE);
      break;
    case 0x1A2086:  // UBYTE4N
      f.size = 4;
      f.type = GL_UNSIGNED_BYTE;
      if (float_input) f.normalized = GL_TRUE; else f.integer = true;
      break;
    case 0x1A2186:
      f.size = 4;
      f.type = float_input ? GL_BYTE : GL_UNSIGNED_BYTE;
      if (float_input) f.normalized = GL_TRUE; else f.integer = true;
      break;
    case 0x2C2359: integer(2, GL_SHORT); f.swap_16 = true; break;
    case 0x1A235A: integer(4, GL_SHORT); f.swap_16 = true; break;
    case 0x2C2259: integer(2, GL_UNSIGNED_SHORT); f.swap_16 = true; break;
    case 0x1A225A: integer(4, GL_UNSIGNED_SHORT); f.swap_16 = true; break;
    case 0x2C2159:
      f.size = 2; f.type = GL_SHORT; f.swap_16 = true;
      if (float_input) f.normalized = GL_TRUE; else f.integer = true;
      break;
    case 0x1A215A:
      f.size = 4; f.type = GL_SHORT; f.swap_16 = true;
      if (float_input) f.normalized = GL_TRUE; else f.integer = true;
      break;
    case 0x2C2059:
      f.size = 2; f.type = GL_UNSIGNED_SHORT; f.swap_16 = true;
      if (float_input) f.normalized = GL_TRUE; else f.integer = true;
      break;
    case 0x1A205A:
      f.size = 4; f.type = GL_UNSIGNED_SHORT; f.swap_16 = true;
      if (float_input) f.normalized = GL_TRUE; else f.integer = true;
      break;
    case 0x2C235F: f.size = 2; f.type = GL_HALF_FLOAT; f.swap_16 = true; break;
    case 0x1A2360: f.size = 4; f.type = GL_HALF_FLOAT; f.swap_16 = true; break;
    case 0x1A2187:  // DEC3N, 4 components with w = 1
      if (float_input) {
        f.size = 4; f.type = GL_INT_2_10_10_10_REV; f.normalized = GL_TRUE; f.dec3n_w = true;
      } else {
        integer(1, GL_UNSIGNED_INT);
      }
      break;
    case 0x2A2187:  // DEC3N as R32_UINT, a float input reads it 10:10:10 signed
    case 0x2A2190:  // HEND3N
    case 0x2A2191:  // DHEN3N
      if (float_input) {
        f.size = 4;
        f.type = GL_INT_2_10_10_10_REV;
        f.normalized = GL_TRUE;
        f.dec3n_w = type == 0x2A2187;
        f.packed_10_11 = type == 0x2A2190 ? 1 : type == 0x2A2191 ? 2 : 0;
      } else {
        integer(1, GL_UNSIGNED_INT);
      }
      break;
    // Xcompiler (Halo 4, 2026-11-25): its packed positions, as in Vulkan (graphics_system.cpp
    // ConvertVertexElementFormat): UDEC4N (k_2_10_10_10 unsigned normalized) as it is, UHEND3N
    // (k_10_11_11 unsigned normalized) converted to 10:10:10:2 with w = 1.
    case 0x1A2087:
    case 0x2A2090:
      if (float_input) {
        f.size = 4;
        f.type = GL_UNSIGNED_INT_2_10_10_10_REV;
        f.normalized = GL_TRUE;
        f.packed_10_11 = type == 0x2A2090 ? 3 : 0;
      } else {
        integer(1, GL_UNSIGNED_INT);
      }
      break;
    case 0x2C82A1:
    case 0x2A2287:
    case 0x2A2390:
      integer(1, GL_UNSIGNED_INT);
      break;
    default:
      break;
  }
  return f;
}

// D3D usage and index to the shaders' input location (graphics_system.cpp
// ConvertVertexUsageToLocation, XenosRecomp's table).
inline uint32_t VertexUsageLocation(uint8_t usage, uint8_t usage_index) {
  struct UsageLocation {
    uint8_t usage, usage_index;
    uint32_t location;
  };
  static constexpr UsageLocation kUsageLocations[] = {
      {0, 0, 0},   {9, 0, 0},   {0, 1, 1},   {0, 2, 2},   {0, 3, 3},   {3, 0, 4},   {3, 1, 5},
      {3, 2, 6},   {3, 3, 7},   {6, 0, 8},   {6, 1, 9},   {6, 2, 10},  {6, 3, 11},  {7, 0, 12},
      {5, 0, 13},  {5, 1, 14},  {5, 2, 15},  {5, 3, 16},  {10, 0, 17}, {2, 0, 18},  {1, 0, 19},
      {5, 4, 20},  {5, 5, 21},  {5, 6, 22},  {5, 7, 23},  {5, 8, 24},  {5, 9, 25},  {5, 10, 26},
      {5, 11, 27}, {5, 12, 28}, {5, 13, 29}, {5, 14, 30}, {5, 15, 31}, {10, 1, 32}, {3, 4, 33},
      {3, 5, 34},  {6, 4, 35},  {6, 5, 36},  {7, 1, 37},  {7, 2, 38},  {7, 3, 39},  {1, 1, 40},
      {1, 2, 41},  {1, 3, 42},  {2, 1, 43},  {2, 2, 44},  {2, 3, 45},  {0, 4, 46},  {0, 5, 47},
      {0, 6, 48},  {0, 7, 49},  {10, 2, 50}, {10, 3, 51},
  };
  for (const UsageLocation& candidate : kUsageLocations) {
    if (candidate.usage == usage && candidate.usage_index == usage_index) {
      return candidate.location;
    }
  }
  return UINT32_MAX;
}

// ---------- fixed function ----------

// Xenos CompareFunction (never, less, equal, lequal, greater, notequal, gequal, always): GL's order.
inline GLenum CompareFunctionToGl(uint32_t function) { return GL_NEVER + (function & 7u); }

inline GLenum StencilOpToGl(uint32_t op) {
  static constexpr GLenum kOps[] = {GL_KEEP, GL_ZERO,   GL_REPLACE,   GL_INCR,
                                    GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP};
  return kOps[op & 7u];
}

inline GLenum BlendFactorToGl(uint32_t factor) {
  switch (factor) {
    case 0: return GL_ZERO;
    case 1: return GL_ONE;
    case 4: return GL_SRC_COLOR;
    case 5: return GL_ONE_MINUS_SRC_COLOR;
    case 6: return GL_SRC_ALPHA;
    case 7: return GL_ONE_MINUS_SRC_ALPHA;
    case 8: return GL_DST_COLOR;
    case 9: return GL_ONE_MINUS_DST_COLOR;
    case 10: return GL_DST_ALPHA;
    case 11: return GL_ONE_MINUS_DST_ALPHA;
    case 12: return GL_CONSTANT_COLOR;
    case 13: return GL_ONE_MINUS_CONSTANT_COLOR;
    case 14: return GL_CONSTANT_ALPHA;
    case 15: return GL_ONE_MINUS_CONSTANT_ALPHA;
    case 16: return GL_SRC_ALPHA_SATURATE;
    default: return GL_ONE;
  }
}

inline GLenum BlendOpToGl(uint32_t op) {
  switch (op) {
    case 1: return GL_FUNC_SUBTRACT;
    case 2: return GL_MIN;
    case 3: return GL_MAX;
    case 4: return GL_FUNC_REVERSE_SUBTRACT;
    default: return GL_FUNC_ADD;
  }
}

inline GLenum ClampModeToGl(xenos::ClampMode mode) {
  switch (mode) {
    case xenos::ClampMode::kRepeat: return GL_REPEAT;
    case xenos::ClampMode::kMirroredRepeat:
    case xenos::ClampMode::kMirrorClampToEdge:
    case xenos::ClampMode::kMirrorClampToHalfway:
    case xenos::ClampMode::kMirrorClampToBorder: return GL_MIRRORED_REPEAT;
    case xenos::ClampMode::kClampToBorder: return GL_CLAMP_TO_BORDER;
    default: return GL_CLAMP_TO_EDGE;
  }
}

}  // namespace rex::graphics::gles
