#include "gles_renderer.h"

#include <EGL/egl.h>
#include <GLES2/gl2ext.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <filesystem>

#include <xxhash.h>

#include <rex/graphics/pipeline/texture/conversion.h>
#include <rex/graphics/pipeline/texture/util.h>
#include <rex/graphics/xnative/shader_translator.h>
#include <rex/graphics/xnative/surface_view.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/system/xmemory.h>

#include "../xnative/native_color_output.h"
#include "../xnative/native_fixed_function_policy.h"
#include "../xnative/native_texture_image_identity.h"
#include "../xnative/native_shader_booleans.h"
#include "gles_context.h"
#include "gles_transcode_cs.h"

#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

// runtime/gpu/command_processor.cpp: the ramp the game writes to DC_LUT, every 17th of its 256
// entries, once it has been written whole (32 half-float knots, two to a dword).
extern uint32_t g_xportGammaRamp[16];
extern std::atomic<bool> g_xportGammaRampSet;

namespace rex::graphics::gles {

using namespace rex::graphics::xnative;

namespace {

PFNGLBUFFERSTORAGEEXTPROC g_buffer_storage = nullptr;

constexpr uint32_t kLegacySharedTextureStageCount = 26;
constexpr uint32_t kExtraSharedTextureStageCount =
    kTextureStageCount - kLegacySharedTextureStageCount;
static_assert(kTextureStageCount >= kLegacySharedTextureStageCount);

// The shaders' shared constants (graphics_system.cpp NativeSharedConstants: the same offsets, which
// XenosRecomp's generated code reads).
struct SharedConstants {
  uint32_t texture_2d_indices[kLegacySharedTextureStageCount]{};
  uint32_t texture_2d_array_indices[kLegacySharedTextureStageCount]{};
  uint32_t texture_3d_indices[kLegacySharedTextureStageCount]{};
  uint32_t texture_cube_indices[kLegacySharedTextureStageCount]{};
  uint32_t sampler_indices[kLegacySharedTextureStageCount]{};
  uint32_t descriptor_padding[2]{};
  uint32_t booleans = 0;
  uint32_t swapped_texcoords = 0;
  uint32_t swapped_normals = 0;
  uint32_t swapped_binormals = 0;
  uint32_t swapped_tangents = 0;
  uint32_t swapped_blend_weights = 0;
  float half_pixel_offset_x = 0.0f;
  float half_pixel_offset_y = 0.0f;
  float clip_plane[4]{};
  uint8_t clip_plane_enabled = 0;
  uint8_t clip_plane_padding[3]{};
  float alpha_threshold = 0.0f;
  uint32_t conditional_survey_index = 0;
  uint32_t conditional_rendering_index = 0;
  float motion_blur_time_scale = 1.0f;
  float reserved_postfx = 0.0f;
  float motion_blur_padding[2]{};
  float fog_parameters[4]{};
  float camera_position[4]{};
  float view_inverse_matrix[16]{};
  float projection_scale[4]{};
  uint32_t extended_booleans[4]{};
  uint32_t alpha_to_mask = 0;
  uint32_t alpha_to_mask_sample_count = 1;
  float fragment_coordinate_scale_x = 1.0f;
  float fragment_coordinate_scale_y = 1.0f;
  float sampler_lod_bias[kLegacySharedTextureStageCount]{};
  float sampler_lod_bias_padding[2]{};
  uint8_t color_output[0x420 - 0x360]{};
  uint32_t loop_constants[32]{};
  uint32_t vertex_fetch_table[2]{};  // heap offset, 0 (the shader's 64-bit address)
  uint32_t clip_plane_mask = 0;
  uint32_t clip_plane_mask_padding = 0;
  float point_diameter_min = 0.0f;
  float point_diameter_max = 0.0f;
  float point_constant_diameter = 1.0f;
  float point_host_scale = 1.0f;
  uint32_t memexport_table[2]{};
  uint8_t reserved_effects[8]{};
  float clip_planes_1_5[20]{};
  float texture_info[kLegacySharedTextureStageCount][4]{};
  uint32_t texture_2d_indices_hi[kExtraSharedTextureStageCount]{};
  uint32_t texture_2d_array_indices_hi[kExtraSharedTextureStageCount]{};
  uint32_t texture_3d_indices_hi[kExtraSharedTextureStageCount]{};
  uint32_t texture_cube_indices_hi[kExtraSharedTextureStageCount]{};
  uint32_t sampler_indices_hi[kExtraSharedTextureStageCount]{};
  float sampler_lod_bias_hi[kExtraSharedTextureStageCount]{};
  float texture_info_hi[kExtraSharedTextureStageCount][4]{};
};
static_assert(offsetof(SharedConstants, booleans) == 0x210);
static_assert(offsetof(SharedConstants, clip_plane) == 0x230);
static_assert(offsetof(SharedConstants, alpha_threshold) == 0x244);
static_assert(offsetof(SharedConstants, extended_booleans) == 0x2D0);
static_assert(offsetof(SharedConstants, alpha_to_mask) == 0x2E0);
static_assert(offsetof(SharedConstants, sampler_lod_bias) == 0x2F0);
static_assert(offsetof(SharedConstants, color_output) == 0x360);
static_assert(offsetof(SharedConstants, loop_constants) == 0x420);
static_assert(offsetof(SharedConstants, vertex_fetch_table) == 0x4A0);
static_assert(offsetof(SharedConstants, clip_plane_mask) == 0x4A8);
static_assert(offsetof(SharedConstants, point_diameter_min) == 0x4B0);
static_assert(offsetof(SharedConstants, memexport_table) == 0x4C0);
static_assert(offsetof(SharedConstants, clip_planes_1_5) == 0x4D0);
static_assert(offsetof(SharedConstants, texture_info) == 0x520);
static_assert(offsetof(SharedConstants, texture_2d_indices_hi) == 0x6C0);
static_assert(offsetof(SharedConstants, sampler_indices_hi) == 0x720);
static_assert(offsetof(SharedConstants, sampler_lod_bias_hi) == 0x738);
static_assert(offsetof(SharedConstants, texture_info_hi) == 0x750);
static_assert(sizeof(SharedConstants) == 0x7B0);

// The push constants block (xenos_shader_common.h PushConstants after the XC_GLES rewrite).
struct PushConstants {
  uint32_t vertex_constants;
  uint32_t pixel_constants;
  uint32_t shared_constants;
  uint32_t padding;
};

// XenosRecomp's spec constant bits (shader_common.h, shader_recompiler.cpp).
constexpr uint32_t kSpecAlphaTest = 1u << 1;
constexpr uint32_t kSpecAlphaTestCapability = 0x702;
constexpr uint32_t kSpecPointSprite = 1u << 12;
constexpr uint32_t kSpecMemExport = 1u << 13;
constexpr uint32_t kSpecTessellation = 1u << 14;
constexpr uint32_t kSpecClipEmulation = 1u << 15;

uint64_t Hash(const void* data, size_t size, uint64_t seed = 0) {
  return XXH3_64bits_withSeed(data, size, seed);
}

void CopyGuestWordsToHost(uint8_t* destination, const uint8_t* source, size_t size) {
  size_t offset = 0;
  for (; size - offset >= 4; offset += 4) {
    uint32_t word;
    std::memcpy(&word, source + offset, 4);
    word = __builtin_bswap32(word);
    std::memcpy(destination + offset, &word, 4);
  }
  if (offset != size) std::memcpy(destination + offset, source + offset, size - offset);
}

// HEND3N / DHEN3N to 10:10:10:2 signed, w = 1 (graphics_system.cpp).
// UHEND3N (x 11 bits from bit 0, y 11 from 11, z 10 from 22, unsigned) to UNORM 10:10:10:2, w = 1;
// x and y keep their 10 high bits (graphics_system.cpp ConvertGuestVertexPayload).
uint32_t ConvertUnsignedPacked1011(uint32_t value) {
  const uint32_t x = (value & 0x7FFu) >> 1;
  const uint32_t y = ((value >> 11) & 0x7FFu) >> 1;
  const uint32_t z = (value >> 22) & 0x3FFu;
  return x | y << 10 | z << 20 | 3u << 30;
}

uint32_t ConvertPacked1011(uint32_t value, bool dhen3n) {
  const auto field = [value](uint32_t shift, uint32_t bits) {
    return int32_t(value << (32 - shift - bits)) >> (32 - bits);
  };
  const auto to_10_bits = [](int32_t value_11) {
    const int32_t clamped = std::max(value_11, -1023);
    const int32_t rounded = (clamped * 511 + (clamped >= 0 ? 511 : -511)) / 1023;
    return uint32_t(rounded) & 0x3FF;
  };
  if (dhen3n) {
    const uint32_t x = uint32_t(std::max(field(0, 10), -511)) & 0x3FF;
    return x | to_10_bits(field(10, 11)) << 10 | to_10_bits(field(21, 11)) << 20 | 1u << 30;
  }
  const uint32_t z = uint32_t(std::max(field(22, 10), -511)) & 0x3FF;
  return to_10_bits(field(0, 11)) | to_10_bits(field(11, 11)) << 10 | z << 20 | 1u << 30;
}

const GlesVertexInput* FindInput(const GlesProgram& program, uint32_t location) {
  for (const GlesVertexInput& input : program.vertex_inputs) {
    if (input.location == location) return &input;
  }
  return nullptr;
}

// The per-stream conversion of a word-swapped vertex payload (ConvertGuestVertexPayload).
void ConvertVertexElements(uint8_t* destination, const uint8_t* source, size_t size,
                           const std::vector<VertexElement>& elements, uint32_t stream,
                           uint32_t stream_offset, uint32_t stride, const GlesProgram& program) {
  if (!stride || stream_offset >= size) return;
  for (const VertexElement& element : elements) {
    if (element.stream != stream || element.offset >= stride) continue;
    const GlesVertexInput* input =
        FindInput(program, VertexUsageLocation(element.usage, element.usage_index));
    if (!input) continue;
    const GlesVertexFormat format = GetVertexFormat(element.type, GlesNumeric(input->numeric));
    if (!format.size) continue;
    const uint32_t component_16_count =
        format.swap_16 ? (format.size == 2 ? 2u : 4u) : 0u;
    const size_t element_size = format.float4_to_uint ? 16
                                : component_16_count  ? component_16_count * 2
                                                      : 4;
    for (size_t at = size_t(stream_offset) + element.offset; at + element_size <= size;
         at += stride) {
      if (format.float4_to_uint) {
        for (uint32_t component = 0; component < 4; ++component) {
          float value;
          std::memcpy(&value, destination + at + component * 4, 4);
          const uint32_t index = value > 0.0f ? uint32_t(std::min(value, 65535.0f) + 0.5f) : 0;
          std::memcpy(destination + at + component * 4, &index, 4);
        }
      } else if (component_16_count) {
        for (uint32_t component = 0; component < component_16_count; ++component) {
          uint16_t value;
          std::memcpy(&value, source + at + component * 2, 2);
          value = __builtin_bswap16(value);
          std::memcpy(destination + at + component * 2, &value, 2);
        }
      } else if (format.swap_r_b) {
        std::swap(destination[at], destination[at + 2]);
      } else if (format.packed_10_11 || format.dec3n_w) {
        uint32_t value;
        std::memcpy(&value, destination + at, 4);
        value = format.packed_10_11 == 3 ? ConvertUnsignedPacked1011(value)
                : format.packed_10_11    ? ConvertPacked1011(value, format.packed_10_11 == 2)
                                         : (value & 0x3FFFFFFFu) | 0x40000000u;
        std::memcpy(destination + at, &value, 4);
      }
    }
  }
}

// Halo 3's tessellated water (rexglue_glue/xd3d/d3d_hooks.cpp sub_825A6DE0): 0x40 + N, a triangle
// list of N x N sub-triangles per patch (native_pipeline_policy.h kNativeTessellatedPrimitiveBase).
constexpr uint32_t kTessellatedPrimitiveBase = 0x40;
constexpr uint32_t kMaxTessellationSegments = 16;
uint32_t TessellationSegments(uint32_t primitive_type) {
  return primitive_type > kTessellatedPrimitiveBase &&
                 primitive_type <= kTessellatedPrimitiveBase + kMaxTessellationSegments
             ? primitive_type - kTessellatedPrimitiveBase
             : 0;
}

// A texture image's identity with physical addresses (gles_capture.cpp ImageHash).
std::array<uint32_t, 6> PhysicalImageKey(xenos::xe_gpu_texture_fetch_t fetch) {
  fetch.base_address &= 0x1FFFFu;
  fetch.mip_address &= 0x1FFFFu;
  return NativeTextureImageFetchKey(fetch);
}

// No GL mode (GL_POINTS is 0, the same value as GL_NONE).
constexpr GLenum kNoPrimitiveMode = 0xFFFFFFFFu;

GLenum PrimitiveMode(uint32_t primitive_type) {
  if (TessellationSegments(primitive_type)) return GL_TRIANGLES;
  switch (primitive_type) {
    case 1: return GL_POINTS;
    case 2: return GL_LINES;
    case 3: return GL_LINE_STRIP;
    case 4: return GL_TRIANGLES;
    case 5: return GL_TRIANGLE_FAN;
    case 6: return GL_TRIANGLE_STRIP;
    case 8: return GL_TRIANGLES;   // rectangle lists, expanded (DrawPrimitiveUp only)
    case 12: return GL_LINE_LOOP;
    case 13: return GL_TRIANGLES;  // quad lists, through generated indices
    default: return kNoPrimitiveMode;
  }
}

GLenum TextureTarget(TextureDimension dimension) {
  switch (dimension) {
    case TextureDimension::k2DArray: return GL_TEXTURE_2D_ARRAY;
    case TextureDimension::k3D: return GL_TEXTURE_3D;
    case TextureDimension::kCube: return GL_TEXTURE_CUBE_MAP;
    default: return GL_TEXTURE_2D;
  }
}

std::array<GLint, 4> SwizzleToGl(uint32_t swizzle) {
  return {SwizzleComponentToGl(swizzle), SwizzleComponentToGl(swizzle >> 3),
          SwizzleComponentToGl(swizzle >> 6), SwizzleComponentToGl(swizzle >> 9)};
}

bool IsFilterable(GLenum internal_format) {
  switch (internal_format) {
    case GL_R32F:
    case GL_RG32F:
    case GL_RGBA32F:
    case GL_DEPTH32F_STENCIL8:
    case GL_DEPTH24_STENCIL8:
      return false;
    default:
      return true;
  }
}

// A warning logged the first `limit` times only.
#define GLES_LOG_LIMITED(counter, limit, ...)                                do {                                                                        if ((counter).fetch_add(1, std::memory_order_relaxed) < (limit)) {          REXLOG_WARN(__VA_ARGS__);                                               }                                                                       } while (0)

}  // namespace

// ---------- GlesStreamBuffer ----------

bool GlesStreamBuffer::Initialize(GLenum target, size_t segment_size, bool persistent,
                                  size_t persistent_size) {
  target_ = target;
  segment_size_ = segment_size;
  persistent_size_ = persistent_size;
  // The first bytes stay zero (offset 0 is "no table" to the shaders), then the persistent area,
  // then the ring.
  ring_base_ = kReservedBytes + persistent_size_;
  glGenBuffers(1, &buffer_);
  glBindBuffer(target_, buffer_);
  const GLsizeiptr total = GLsizeiptr(size());
  if (persistent && g_buffer_storage) {
    // Dynamic storage too: the persistent area takes ordered glBufferSubData updates.
    g_buffer_storage(target_, total, nullptr,
                     GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT_EXT | GL_MAP_COHERENT_BIT_EXT |
                         GL_DYNAMIC_STORAGE_BIT_EXT);
    mapping_ = static_cast<uint8_t*>(glMapBufferRange(
        target_, 0, total,
        GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT_EXT | GL_MAP_COHERENT_BIT_EXT));
  }
  if (!mapping_) {
    glBufferData(target_, total, nullptr, GL_DYNAMIC_DRAW);
  }
  const std::vector<uint8_t> zero(kReservedBytes, 0);
  glBufferSubData(target_, 0, GLsizeiptr(kReservedBytes), zero.data());
  cursor_ = 0;
  return glGetError() == GL_NO_ERROR;
}

void GlesStreamBuffer::Shutdown() {
  for (GLsync& fence : fences_) {
    if (fence) glDeleteSync(fence);
    fence = nullptr;
  }
  if (buffer_) {
    if (mapping_) {
      glBindBuffer(target_, buffer_);
      glUnmapBuffer(target_);
    }
    glDeleteBuffers(1, &buffer_);
  }
  buffer_ = 0;
  mapping_ = nullptr;
}

size_t GlesStreamBuffer::Write(const void* data, size_t size, size_t alignment) {
  if (size > segment_size_) return SIZE_MAX;
  size_t offset = (cursor_ + alignment - 1) / alignment * alignment;
  if (offset + size > segment_size_) {
    ++full_rotations;
    Rotate();
    offset = 0;
  }
  bytes_written += size;
  const size_t absolute = ring_base_ + size_t(segment_) * segment_size_ + offset;
  if (mapping_) {
    std::memcpy(mapping_ + absolute, data, size);
  } else {
    glBindBuffer(target_, buffer_);
    glBufferSubData(target_, GLintptr(absolute), GLsizeiptr(size), data);
  }
  cursor_ = offset + size;
  return absolute;
}

void GlesStreamBuffer::EndFrame() { Rotate(); }

void GlesStreamBuffer::Rotate() {
  ++generation_;
  if (fences_[segment_]) glDeleteSync(fences_[segment_]);
  fences_[segment_] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
  segment_ = (segment_ + 1) % kSegments;
  if (GLsync fence = fences_[segment_]) {
    // The frame that used this segment two frames ago: done on the GPU before it is written.
    const auto start = std::chrono::steady_clock::now();
    glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
    wait_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - start)
                            .count());
    glDeleteSync(fence);
    fences_[segment_] = nullptr;
  }
  cursor_ = 0;
}

// ---------- GlesRenderer ----------

GlesRenderer::GlesRenderer(GlesContext& context, GlesShaderCache& shaders, memory::Memory* memory,
                           std::shared_ptr<GlesMemExportRanges> memexport_ranges)
    : context_(context),
      shaders_(shaders),
      memory_(memory),
      memexport_ranges_(std::move(memexport_ranges)) {}

GlesRenderer::~GlesRenderer() { Shutdown(); }

std::string GlesRenderer::DumpTexture(GLuint texture, uint32_t width, uint32_t height,
                                      GLenum internal_format, const std::string& name) {
  if (dump_folder_.empty() || !texture || !width || !height) return "null";
  const bool float_format = internal_format == GL_RGBA16F || internal_format == GL_RGBA32F ||
                            internal_format == GL_R11F_G11F_B10F || internal_format == GL_R32F ||
                            internal_format == GL_RG16F || internal_format == GL_R16F ||
                            internal_format == GL_RG32F;
  glBindFramebuffer(GL_READ_FRAMEBUFFER, read_framebuffer_);
  glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
  glReadBuffer(GL_COLOR_ATTACHMENT0);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  const size_t pixels = size_t(width) * height;
  std::vector<uint8_t> rgba(pixels * 4);
  float low = 1e30f, high = -1e30f;
  double sum = 0;
  if (float_format) {
    std::vector<float> values(pixels * 4);
    glReadPixels(0, 0, GLsizei(width), GLsizei(height), GL_RGBA, GL_FLOAT, values.data());
    for (size_t i = 0; i < pixels * 4; ++i) {
      const float value = values[i];
      if ((i & 3) != 3) {
        low = std::min(low, value);
        high = std::max(high, value);
        sum += value;
      }
      rgba[i] = uint8_t(std::clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f);
    }
  } else {
    glReadPixels(0, 0, GLsizei(width), GLsizei(height), GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    for (size_t i = 0; i < pixels * 4; ++i) {
      if ((i & 3) == 3) continue;
      const float value = rgba[i] / 255.0f;
      low = std::min(low, value);
      high = std::max(high, value);
      sum += value;
    }
  }
  const GLenum error = glGetError();
  glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
  // Alpha kept apart (shown opaque in the image, its range in the description).
  float alpha_low = 1e30f, alpha_high = -1e30f;
  for (size_t i = 3; i < rgba.size(); i += 4) {
    alpha_low = std::min(alpha_low, rgba[i] / 255.0f);
    alpha_high = std::max(alpha_high, rgba[i] / 255.0f);
    rgba[i] = 255;
  }
  char file[64];
  std::snprintf(file, sizeof(file), "%03u_f%u_%s.png", dump_index_++, frame_, name.c_str());
  stbi_write_png((dump_folder_ + "/" + file).c_str(), int(width), int(height), 4, rgba.data(),
                 int(width) * 4);
  const double mean = sum / double(pixels * 3);
  REXLOG_INFO("gles: dump {} {}x{} {:#x}: rgb min {:.4f} max {:.4f} mean {:.4f}{}", file, width,
              height, internal_format, low, high, mean,
              error != GL_NO_ERROR ? fmt::format(" (GL error {:#x})", error) : std::string());
  const auto number = [](double value) {
    return std::isfinite(value) ? fmt::format("{:.5g}", value) : std::string("null");
  };
  return fmt::format(
      "{{\"file\":\"{}\",\"w\":{},\"h\":{},\"format\":\"{:#x}\",\"min\":{},\"max\":{},"
      "\"mean\":{},\"alpha_min\":{},\"alpha_max\":{},\"gl_error\":{}}}",
      file, width, height, internal_format, number(low), number(high), number(mean),
      number(alpha_low), number(alpha_high), uint32_t(error));
}

void GlesRenderer::CaptureEvent(const std::string& json) {
  capture_log_ += json;
  capture_log_ += '\n';
}

std::string GlesRenderer::DescribeSurface(const SurfaceDescriptor& surface, bool depth) {
  if (!surface.handle) return "null";
  const GlesSurfaceFormat format = GetSurfaceFormat(surface, depth, float_targets_);
  return fmt::format(
      "{{\"handle\":\"{:08X}\",\"edram_base\":{},\"edram_format\":{},\"d3d_format\":\"{:08X}\","
      "\"w\":{},\"h\":{},\"samples\":{},\"gl\":\"{:#x}\"}}",
      surface.handle, surface.address & 0xFFFu, (surface.address >> 16) & 0xFu, surface.format,
      surface.width, surface.height, DecodeSurfaceSampleType(surface.base),
      format.internal_format);
}

void GlesRenderer::CaptureDraw(const GlesDrawPacket& packet, const GlesProgram* program,
                               const char* skipped) {
  std::string targets;
  for (uint32_t i = 0; i < kRenderTargetCount; ++i) {
    targets += (i ? "," : "") + DescribeSurface(packet.render_targets[i], false);
  }
  std::string textures;
  for (const std::string& texture : capture_textures_) {
    textures += (textures.empty() ? "" : ",") + texture;
  }
  const GlesFixedState& fixed = packet.fixed;
  // Pixel constants c224-c255 (Halo 3's final composite: colour matrix and exposure, c229-c232).
  // And c0-c15 (small shaders' parameters: the movie's YCrCb matrix, c3-c6).
  std::string high_constants, low_constants;
  const auto list = [&](uint32_t first, uint32_t end) {
    std::string out;
    for (uint32_t i = first * 4; i < end * 4; ++i) {
      float value;
      std::memcpy(&value, packet.pixel_constants->data() + i * 4, 4);
      out += fmt::format("{}{}", i == first * 4 ? "" : ",",
                         std::isfinite(value) ? fmt::format("{:.6g}", value) : "null");
    }
    return out;
  };
  // And c108-c109 (Halo 3's predicated tile origin and inverse height, sub_8216CEC0).
  std::string tile_constants;
  if (packet.pixel_constants && packet.pixel_constants->size() >= 256 * 16) {
    high_constants = list(224, 256);
    low_constants = list(0, 16);
    tile_constants = list(108, 110);
  }
  CaptureEvent(fmt::format(
      "{{\"event\":\"draw\",\"frame\":{},\"draw\":{},\"pass\":{},\"vs\":\"{:016X}\","
      "\"ps\":\"{:016X}\",\"primitive\":{},\"count\":{},\"index_count\":{},\"skipped\":{},"
      "\"targets\":[{}],\"depth\":{},\"textures\":[{}],\"color_mask\":\"{:04X}\","
      "\"blend_controls\":[\"{:08X}\",\"{:08X}\",\"{:08X}\",\"{:08X}\"],\"depth_test\":{},"
      "\"depth_write\":{},\"depth_function\":{},\"stencil\":{},\"alpha_test\":{},"
      "\"alpha_function\":{},\"cull\":{},\"vs_spec\":\"{:08X}\",\"ps_spec\":\"{:08X}\","
      "\"program\":{},\"ps_c224\":[{}],\"ps_c0\":[{}],\"ps_c108\":[{}]}}",
      frame_, capture_draw_++, capture_pass_, packet.vertex_shader_hash, packet.pixel_shader_hash,
      packet.primitive_type, packet.vertex_count, packet.index_count,
      skipped ? fmt::format("\"{}\"", skipped) : std::string("null"), targets,
      DescribeSurface(packet.depth_stencil, true), textures, fixed.color_write_mask,
      fixed.blend_controls[0], fixed.blend_controls[1], fixed.blend_controls[2],
      fixed.blend_controls[3], fixed.depth_enable, fixed.depth_write_enable,
      fixed.depth_function, fixed.stencil_enable, fixed.alpha_test_enable, fixed.alpha_function,
      fixed.cull_mode, packet.vertex_spec_mask, packet.pixel_spec_mask,
      program ? "true" : "false", high_constants, low_constants, tile_constants));
  capture_textures_.clear();
}

void GlesRenderer::CaptureTrackPass(const std::array<SurfaceDescriptor, kRenderTargetCount>& rts,
                                    const SurfaceDescriptor& depth) {
  std::vector<uint64_t> keys;
  for (const SurfaceDescriptor& rt : rts) {
    if (Surface* surface = GetSurface(rt, false)) keys.push_back(surface->key);
  }
  if (Surface* surface = GetSurface(depth, true)) keys.push_back(surface->key);
  if (keys == capture_pass_targets_) return;
  CaptureEndPass("targets changed");
  capture_pass_targets_ = std::move(keys);
}

void GlesRenderer::CaptureEndPass(const char* why) {
  if (capture_pass_targets_.empty()) return;
  std::string images;
  for (size_t i = 0; i < capture_pass_targets_.size(); ++i) {
    const auto found = surfaces_.find(capture_pass_targets_[i]);
    if (found == surfaces_.end() || found->second.depth) continue;
    const Surface& surface = found->second;
    std::string image;
    if (surface.samples > 1) {
      image = "{\"multisample\":true}";
    } else {
      image = DumpTexture(surface.texture, surface.width, surface.height, surface.internal_format,
                          fmt::format("pass{}_rt{}", capture_pass_, i));
    }
    images += (images.empty() ? "" : ",") + image;
  }
  CaptureEvent(fmt::format(
      "{{\"event\":\"pass_end\",\"frame\":{},\"pass\":{},\"draws\":{},\"why\":\"{}\","
      "\"images\":[{}]}}",
      frame_, capture_pass_, capture_pass_draws_, why, images));
  capture_pass_targets_.clear();
  capture_pass_draws_ = 0;
  ++capture_pass_;
}

bool GlesRenderer::Initialize() {
  const GlesLimits& limits = context_.limits();
  if (const char* msaa = std::getenv("XPORT_GLES_MSAA"); msaa && *msaa == '1') guest_msaa_ = true;
  if (const char* copy = std::getenv("XPORT_GLES_RESOLVE_COPY");
      copy && std::string_view(copy) == "shader") {
    resolve_by_shader_ = true;
    REXLOG_INFO("gles: colour resolves copied by a shader (XPORT_GLES_RESOLVE_COPY=shader)");
  }
  const char* dump = std::getenv("XPORT_GLES_CAPTURE");
  if (!dump || !*dump) dump = std::getenv("XPORT_GLES_DUMP");
  if (dump && *dump) {
    char* end = nullptr;
    dump_frame_ = uint32_t(std::strtoul(dump, &end, 10));
    dump_count_ = end && *end == ':' ? std::max(1u, uint32_t(std::strtoul(end + 1, nullptr, 10))) : 1u;
    const char* save_dir = std::getenv("XPORT_SAVE_DIR");
    const std::filesystem::path folder =
        (save_dir && *save_dir ? std::filesystem::path(save_dir).parent_path()
                               : std::filesystem::path(".")) /
        "gles-dump";
    std::error_code error;
    std::filesystem::remove_all(folder, error);
    std::filesystem::create_directories(folder, error);
    dump_folder_ = folder.string();
    REXLOG_INFO("gles: frame {} will be dumped to {}", dump_frame_, dump_folder_);
  }
  // OpenGL ES 3.2 makes the 16- and 32-bit float formats colour-renderable.
  float_targets_ = true;
  s3tc_ = limits.texture_compression_s3tc;
  if (limits.buffer_storage) {
    g_buffer_storage =
        reinterpret_cast<PFNGLBUFFERSTORAGEEXTPROC>(eglGetProcAddress("glBufferStorageEXT"));
  }
  const bool persistent = g_buffer_storage != nullptr;
  // The heap: 32 MiB of memory export regions, then three 16 MiB frame segments. The shaders see
  // the whole buffer as one storage block, so it stays within the device's block size.
  size_t region_area = 32u << 20;
  size_t heap_segment = 16u << 20;
  if (limits.max_storage_block_size > 0) {
    const size_t limit = size_t(uint32_t(limits.max_storage_block_size)) - 4096;
    if (region_area + heap_segment * 3 > limit) {
      // Multiples of 4 KiB: the ring's segments start at uniform-buffer-aligned offsets.
      region_area = (limit / 5 * 2) & ~size_t(0xFFF);
      heap_segment = (limit / 5) & ~size_t(0xFFF);
    }
  }
  if (!heap_.Initialize(GL_SHADER_STORAGE_BUFFER, heap_segment, persistent, region_area) ||
      !uniforms_.Initialize(GL_UNIFORM_BUFFER, 2u << 20, persistent) ||
      !vertices_.Initialize(GL_ARRAY_BUFFER, 16u << 20, persistent)) {
    REXLOG_ERROR("gles: the stream buffers could not be created");
    return false;
  }
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, kHeapBinding, heap_.buffer());
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, kExportHeapBinding, heap_.buffer());
  if (limits.max_vertex_storage_blocks < 1) {
    // No storage buffers in vertex shaders (Mali): theirs read the whole heap as a texture buffer
    // (xenos_shader_common.h XC_GLES_VERTEX_TEXEL), which must hold it.
    const size_t texels = heap_.size() / 16;
    if (texels > size_t(uint32_t(std::max(limits.max_texture_buffer_size, 0)))) {
      REXLOG_ERROR("gles: the heap ({} texels) does not fit a texture buffer ({} texels)", texels,
                   limits.max_texture_buffer_size);
      return false;
    }
    glGenTextures(1, &heap_texels_);
    glBindTexture(GL_TEXTURE_BUFFER, heap_texels_);
    glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA32UI, heap_.buffer());
    glBindTexture(GL_TEXTURE_BUFFER, 0);
    REXLOG_INFO("gles: vertex shaders read the heap as a texture buffer ({} texels)", texels);
  }
  glGenVertexArrays(1, &vertex_array_);
  glBindVertexArray(vertex_array_);
  glGenFramebuffers(1, &read_framebuffer_);
  glGenFramebuffers(1, &draw_framebuffer_);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX);
  if (const char* timing = std::getenv("XPORT_GLES_GPU_TIMING"); timing && *timing == '1') {
    if (limits.disjoint_timer_query) {
      gpu_queries_.resize(256);
      glGenQueries(GLsizei(gpu_queries_.size()), gpu_queries_.data());
      gpu_timing_ = true;
      REXLOG_INFO("gles: GPU timing on: every 30th frame, by pass");
    } else {
      gpu_timing_ = true;
      gpu_finish_timing_ = true;
      REXLOG_INFO("gles: GPU timing on: every 30th frame, by pass, with glFinish per pass (no "
                  "GL_EXT_disjoint_timer_query): that frame runs serialized");
    }
  }
  REXLOG_INFO("gles: renderer ready (heap {} MiB per frame, {} mapping, S3TC {})",
              heap_segment >> 20, persistent ? "persistent" : "no", s3tc_);
  return true;
}

void GlesRenderer::Shutdown() {
  for (auto& [texture, framebuffer] : attachment_framebuffers_) {
    glDeleteFramebuffers(1, &framebuffer);
  }
  attachment_framebuffers_.clear();
  for (auto& [key, surface] : surfaces_) glDeleteTextures(1, &surface.texture);
  for (auto& [key, framebuffer] : framebuffers_) glDeleteFramebuffers(1, &framebuffer);
  for (auto& [key, texture] : guest_textures_) glDeleteTextures(1, &texture.texture);
  for (auto& [key, texture] : resolved_textures_) glDeleteTextures(1, &texture.texture);
  for (auto& [key, sampler] : samplers_) glDeleteSamplers(1, &sampler);
  for (auto& [key, view] : packed_depth_views_) glDeleteTextures(1, &view.texture);
  packed_depth_views_.clear();
  for (TinyReadback& pending : tiny_readbacks_) {
    glDeleteSync(pending.fence);
    glDeleteBuffers(1, &pending.buffer);
  }
  tiny_readbacks_.clear();
  for (GLuint buffer : free_readback_buffers_) glDeleteBuffers(1, &buffer);
  free_readback_buffers_.clear();
  if (pack_depth_program_) glDeleteProgram(pack_depth_program_);
  if (pack_stencil_program_) glDeleteProgram(pack_stencil_program_);
  if (transcode_program_) glDeleteProgram(transcode_program_);
  transcode_program_ = 0;
  if (transcode_source_) glDeleteBuffers(1, &transcode_source_);
  if (transcode_destination_) glDeleteBuffers(1, &transcode_destination_);
  transcode_source_ = transcode_destination_ = 0;
  if (convert_program_) glDeleteProgram(convert_program_);
  if (present_program_) glDeleteProgram(present_program_);
  if (resolve_ms_program_) glDeleteProgram(resolve_ms_program_);
  if (resolve_depth_ms_program_) glDeleteProgram(resolve_depth_ms_program_);
  if (convert_ms_program_) glDeleteProgram(convert_ms_program_);
  pack_depth_program_ = pack_stencil_program_ = convert_program_ = present_program_ = 0;
  resolve_ms_program_ = resolve_depth_ms_program_ = convert_ms_program_ = 0;
  placement_owners_.clear();
  for (auto& [key, buffer] : vertex_buffers_) glDeleteBuffers(1, &buffer.buffer);
  for (auto& [key, buffer] : index_buffers_) glDeleteBuffers(1, &buffer.buffer);
  for (GLuint& texture : null_textures_) {
    if (texture) glDeleteTextures(1, &texture);
    texture = 0;
  }
  surfaces_.clear();
  framebuffers_.clear();
  guest_textures_.clear();
  resolved_textures_.clear();
  samplers_.clear();
  vertex_buffers_.clear();
  index_buffers_.clear();
  if (vertex_array_) glDeleteVertexArrays(1, &vertex_array_);
  if (read_framebuffer_) glDeleteFramebuffers(1, &read_framebuffer_);
  if (draw_framebuffer_) glDeleteFramebuffers(1, &draw_framebuffer_);
  if (empty_framebuffer_) glDeleteFramebuffers(1, &empty_framebuffer_);
  if (heap_texels_) glDeleteTextures(1, &heap_texels_);
  heap_texels_ = 0;
  if (!gpu_queries_.empty()) {
    GpuSectionEnd();
    glDeleteQueries(GLsizei(gpu_queries_.size()), gpu_queries_.data());
    gpu_queries_.clear();
  }
  vertex_array_ = read_framebuffer_ = draw_framebuffer_ = empty_framebuffer_ = 0;
  constant_offsets_.clear();
  constant_holders_.clear();
  color_output_offsets_.clear();
  regions_.clear();
  heap_.Shutdown();
  uniforms_.Shutdown();
  vertices_.Shutdown();
}

// ---------- surfaces ----------

GlesRenderer::Surface* GlesRenderer::GetSurface(const SurfaceDescriptor& descriptor, bool depth) {
  if (!descriptor.handle || !descriptor.width || !descriptor.height) return nullptr;
  const GlesSurfaceFormat format = GetSurfaceFormat(descriptor, depth, float_targets_);
  if (!format.internal_format) {
    static std::atomic<uint32_t> reports{0};
    GLES_LOG_LIMITED(reports, 16, "gles: surface {:08X} format {:08X} ({}) not supported",
               descriptor.handle, descriptor.format, depth ? "depth" : "color");
    return nullptr;
  }
  // The guest's MSAA (RB_SURFACE_INFO bits 16-17: 1x, 2x, 4x), within what the device's multisample
  // textures take for this kind of target (else fewer samples, down to 1x).
  const uint32_t sample_type = DecodeSurfaceSampleType(descriptor.base);
  // Only with XPORT_GLES_MSAA=1: Halo 3 draws its scene multisampled and reads the same EDRAM
  // through single-sampled views, which separate images would not share (the Vulkan renderer
  // also draws the scene at one sample: AAPolicy scene-samples=1).
  uint32_t samples = !guest_msaa_ ? 1u : sample_type >= 2u ? 4u : sample_type == 1u ? 2u : 1u;
  const GlesLimits& limits = context_.limits();
  const uint32_t sample_limit = uint32_t(std::max(
      1, depth ? limits.max_depth_texture_samples : limits.max_color_texture_samples));
  while (samples > sample_limit) samples >>= 1;
  // One surface per EDRAM placement (RB_*_INFO bits 0-11), size, samples and format: surfaces the
  // guest places at the same EDRAM tiles with the same shape share their content, as on the
  // console.
  const uint64_t key = uint64_t(descriptor.address & 0xFFFu) | uint64_t(depth) << 12 |
                       uint64_t(descriptor.width) << 13 | uint64_t(descriptor.height) << 27 |
                       uint64_t(format.internal_format & 0xFFFFu) << 42 |
                       uint64_t(std::countr_zero(samples)) << 58;
  Surface& surface = surfaces_[key];
  if (!surface.texture) {
    InvalidateTextureBindings();  // bound on whatever unit is active
    glGenTextures(1, &surface.texture);
    surface.samples = samples;
    surface.target = samples > 1 ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_2D;
    glBindTexture(surface.target, surface.texture);
    if (samples > 1) {
      glTexStorage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, GLsizei(samples), format.internal_format,
                                GLsizei(descriptor.width), GLsizei(descriptor.height), GL_TRUE);
    } else {
      glTexStorage2D(GL_TEXTURE_2D, 1, format.internal_format, GLsizei(descriptor.width),
                     GLsizei(descriptor.height));
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    surface.width = descriptor.width;
    surface.height = descriptor.height;
    surface.internal_format = format.internal_format;
    surface.depth = depth;
    surface.texture_format = format.texture_format;
    surface.key = key;
    surface.placement = key & ~(uint64_t(0xFFFF) << 42);
    surface.view_7e3 = depth                                ? 0
                       : IsSurface7e3Float(descriptor)      ? 1
                       : IsSurface7e3Raw(descriptor)        ? 2
                                                            : 0;
  }
  if (!depth) {
    const int32_t exp_bias = NativeColorExponent(descriptor.address);
    if (exp_bias != 0) surface.exp_bias_scale = NativePowerOfTwo(exp_bias);
  }
  surface.last_used_frame = frame_;
  return &surface;
}

void GlesRenderer::PrepareSurface(Surface& surface) {
  if (!surface.view_7e3) return;
  const auto owner = placement_owners_.find(surface.placement);
  if (owner == placement_owners_.end() || owner->second == surface.key) return;
  const auto from_entry = surfaces_.find(owner->second);
  if (from_entry == surfaces_.end()) return;
  Surface& from = from_entry->second;
  if (!from.view_7e3 || from.view_7e3 == surface.view_7e3 || from.written <= surface.synced) return;
  // The other view of the same bits was written last: its content, in this view's form.
  // Pixel shaders already apply NativeColorOutput (exp_bias scale + format clamp) on write, so
  // the float view already stores true 7e3 linear floats and view conversion uses scale = 1.
  const int32_t width = int32_t(std::min(from.width, surface.width));
  const int32_t height = int32_t(std::min(from.height, surface.height));
  const uint32_t mode = surface.view_7e3 == 2 ? 1u : 2u;
  const float scale = 1.0f;
  if (from.samples > 1 || surface.samples > 1) {
    if (from.samples != surface.samples) return;  // one image per sample count: nothing shared
    ConvertCopyMultisample(from, surface, width, height, mode, scale);
  } else {
    ConvertCopy(from.texture, 0, 0, surface.texture, 0, 0, width, height, mode, scale);
  }
  surface.synced = from.written;
}

void GlesRenderer::MarkSurfaceWritten(Surface& surface) {
  surface.written = surface.synced = ++write_clock_;
  placement_owners_[surface.placement] = surface.key;
}

GLuint GlesRenderer::GetFramebuffer(const std::array<GLuint, kRenderTargetCount>& colors,
                                    GLuint depth, uint32_t multisample) {
  const uint64_t key =
      Hash(colors.data(), sizeof(colors), uint64_t(depth) | uint64_t(multisample) << 32);
  if (const auto found = framebuffers_.find(key); found != framebuffers_.end()) {
    return found->second;
  }
  GLuint framebuffer = 0;
  glGenFramebuffers(1, &framebuffer);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
  std::array<GLenum, kRenderTargetCount> buffers{};
  for (uint32_t i = 0; i < kRenderTargetCount; ++i) {
    if (colors[i]) {
      glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i,
                             (multisample & (1u << i)) ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_2D,
                             colors[i], 0);
      buffers[i] = GL_COLOR_ATTACHMENT0 + i;
    } else {
      buffers[i] = GL_NONE;
    }
  }
  glDrawBuffers(GLsizei(kRenderTargetCount), buffers.data());
  if (depth) {
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
                           (multisample & 0x10u) ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_2D,
                           depth, 0);
  }
  const GLenum status = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER);
  if (status != GL_FRAMEBUFFER_COMPLETE) {
    static std::atomic<uint32_t> reports{0};
    GLES_LOG_LIMITED(reports, 16, "gles: framebuffer incomplete ({:#x})", status);
  }
  framebuffers_.emplace(key, framebuffer);
  return framebuffer;
}

bool GlesRenderer::BindTargets(const std::array<SurfaceDescriptor, kRenderTargetCount>& rts,
                               const SurfaceDescriptor& depth_descriptor, uint32_t& width,
                               uint32_t& height, uint32_t& color_mask, uint32_t* samples_out) {
  std::array<GLuint, kRenderTargetCount> colors{};
  width = UINT32_MAX;
  height = UINT32_MAX;
  color_mask = 0;
  uint32_t multisample = 0;
  uint32_t samples = 0;
  Surface* depth_surface = GetSurface(depth_descriptor, true);
  for (uint32_t i = 0; i < kRenderTargetCount; ++i) {
    Surface* surface = GetSurface(rts[i], false);
    if (!surface) continue;
    // One surface bound again as a later target (Halo 3's dynamic lights: the light in oC0 and
    // light / 128 in oC1, ONE/ONE, into the scene target): two attachments of one texture are
    // undefined, and on a tiler the dimmer one wins. Left unattached, as graphics_system.cpp does
    // (Xenos blends both in turn, within 1% of oC0 alone).
    if (std::find(colors.begin(), colors.begin() + i, surface->texture) != colors.begin() + i) {
      continue;
    }
    // Every attachment of a framebuffer has one sample count: a target that differs from the
    // first (the depth's, else the first colour's) is left out.
    const uint32_t wanted = samples ? samples : depth_surface ? depth_surface->samples : 0;
    if (wanted && surface->samples != wanted) continue;
    samples = surface->samples;
    // The bits another view of this placement left, then this draw's writes on top.
    PrepareSurface(*surface);
    MarkSurfaceWritten(*surface);
    colors[i] = surface->texture;
    color_mask |= 1u << i;
    if (surface->samples > 1) multisample |= 1u << i;
    width = std::min(width, surface->width);
    height = std::min(height, surface->height);
  }
  GLuint depth = 0;
  if (depth_surface && (!samples || depth_surface->samples == samples)) {
    depth = depth_surface->texture;
    samples = depth_surface->samples;
    if (depth_surface->samples > 1) multisample |= 0x10u;
    width = std::min(width, depth_surface->width);
    height = std::min(height, depth_surface->height);
  }
  if (!color_mask && !depth) return false;
  if (samples_out) *samples_out = std::max(samples, 1u);
  bound_draw_framebuffer_ = GetFramebuffer(colors, depth, multisample);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, bound_draw_framebuffer_);
  return true;
}

// ---------- textures ----------

// ---------- copy framebuffers ----------

GLuint GlesRenderer::GetAttachmentFramebuffer(GLuint texture, GLenum target, bool depth) {
  if (const auto found = attachment_framebuffers_.find(texture);
      found != attachment_framebuffers_.end()) {
    return found->second;
  }
  GLuint framebuffer = 0;
  glGenFramebuffers(1, &framebuffer);
  GLint previous_draw = 0;
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
  glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER,
                         depth ? GL_DEPTH_STENCIL_ATTACHMENT : GL_COLOR_ATTACHMENT0, target, texture,
                         0);
  // Its draw and read buffer, once: the colour attachment, or none for a depth one.
  const GLenum buffer = depth ? GL_NONE : GL_COLOR_ATTACHMENT0;
  glDrawBuffers(1, &buffer);
  GLint previous_read = 0;
  glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
  glReadBuffer(buffer);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, GLuint(previous_read));
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(previous_draw));
  attachment_framebuffers_.emplace(texture, framebuffer);
  return framebuffer;
}

void GlesRenderer::ForgetTextureFramebuffers(GLuint texture) {
  const auto found = attachment_framebuffers_.find(texture);
  if (found == attachment_framebuffers_.end()) return;
  glDeleteFramebuffers(1, &found->second);
  attachment_framebuffers_.erase(found);
}

// ---------- binding caches ----------

namespace {
uint32_t CachedTargetIndex(GLenum target) {
  switch (target) {
    case GL_TEXTURE_2D: return 0;
    case GL_TEXTURE_2D_ARRAY: return 1;
    case GL_TEXTURE_3D: return 2;
    case GL_TEXTURE_CUBE_MAP: return 3;
    case GL_TEXTURE_BUFFER: return 4;
    default: return 5;
  }
}
}  // namespace

void GlesRenderer::InvalidateBindings() {
  bound_program_ = kUnknownBinding;
  InvalidateTextureBindings();
  for (UboRange& range : bound_ubos_) range = {};
}

void GlesRenderer::InvalidateTextureBindings() {
  active_unit_ = -1;
  for (auto& unit : bound_textures_) unit.fill(kUnknownBinding);
  bound_samplers_.fill(kUnknownBinding);
}

void GlesRenderer::UseProgramCached(GLuint program) {
  if (bound_program_ == program) return;
  glUseProgram(program);
  bound_program_ = program;
}

void GlesRenderer::ActiveUnitCached(GLuint unit) {
  if (active_unit_ == int32_t(unit)) return;
  glActiveTexture(GL_TEXTURE0 + unit);
  active_unit_ = int32_t(unit);
}

void GlesRenderer::BindTextureCached(GLuint unit, GLenum target, GLuint texture) {
  if (unit >= kCachedUnits) {
    ActiveUnitCached(unit);
    glBindTexture(target, texture);
    return;
  }
  GLuint& bound = bound_textures_[unit][CachedTargetIndex(target)];
  if (bound == texture) return;
  ActiveUnitCached(unit);
  glBindTexture(target, texture);
  bound = texture;
}

void GlesRenderer::BindSamplerCached(GLuint unit, GLuint sampler) {
  if (unit < kCachedUnits) {
    if (bound_samplers_[unit] == sampler) return;
    bound_samplers_[unit] = sampler;
  }
  glBindSampler(unit, sampler);
}

void GlesRenderer::BindUboCached(GLuint binding, GLuint buffer, GLintptr offset,
                                 GLsizeiptr size) {
  if (binding < bound_ubos_.size()) {
    UboRange& range = bound_ubos_[binding];
    if (range.buffer == buffer && range.offset == offset && range.size == size) return;
    range = {buffer, offset, size};
  }
  glBindBufferRange(GL_UNIFORM_BUFFER, binding, buffer, offset, size);
}

void GlesRenderer::BindElementBufferCached(GLuint buffer) {
  if (bound_element_buffer_ == buffer) return;
  glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffer);
  bound_element_buffer_ = buffer;
}

GLuint GlesRenderer::GetNullTexture(TextureDimension dimension) {
  GLuint& texture = null_textures_[size_t(dimension)];
  if (texture) return texture;
  const GLenum target = TextureTarget(dimension);
  glGenTextures(1, &texture);
  InvalidateTextureBindings();  // bound on whatever unit is active
  glBindTexture(target, texture);
  // Complete without mips (its draws bind no sampler).
  glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  // White, as graphics_system.cpp's null image (a stage with nothing bound reads 1).
  uint8_t zero[4 * 6];
  std::memset(zero, 0xFF, sizeof(zero));
  switch (dimension) {
    case TextureDimension::k2DArray:
    case TextureDimension::k3D:
      glTexStorage3D(target, 1, GL_RGBA8, 1, 1, 1);
      glTexSubImage3D(target, 0, 0, 0, 0, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, zero);
      break;
    case TextureDimension::kCube:
      glTexStorage2D(target, 1, GL_RGBA8, 1, 1);
      for (GLenum face = 0; face < 6; ++face) {
        glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, 0, 0, 0, 1, 1, GL_RGBA,
                        GL_UNSIGNED_BYTE, zero);
      }
      break;
    default:
      glTexStorage2D(target, 1, GL_RGBA8, 1, 1);
      glTexSubImage2D(target, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, zero);
      break;
  }
  return texture;
}

namespace {
bool TranscodedBlocks(const GlesTextureData& data, const GlesTextureData::Mip& mip,
                      GLsizei levels, uint32_t& columns, uint32_t& rows);
}  // namespace

GlesRenderer::GuestTexture* GlesRenderer::GetGuestTexture(const GlesTextureData& data) {
  GuestTexture& texture = guest_textures_[data.handle];
  texture.last_used_frame = frame_;
  if (texture.texture && texture.generation == data.generation) return &texture;
  // Converted on a capture thread: waited for here (usually done by now). Failed: no texture.
  if (!data.Wait()) return nullptr;
  // The old one deleted (its name may come back) and the new one bound on the active unit.
  InvalidateTextureBindings();
  if (texture.texture) glDeleteTextures(1, &texture.texture);
  texture = {};
  texture.generation = data.generation;
  texture.target = data.target;
  texture.last_used_frame = frame_;
  glGenTextures(1, &texture.texture);
  glBindTexture(data.target, texture.texture);
  // Up to the guest's last level, never more than the size allows (glTexStorage refuses that).
  const uint32_t largest = std::max({data.width, data.height,
                                     data.target == GL_TEXTURE_3D ? data.depth : 1u});
  const GLsizei levels = GLsizei(std::min(data.last_level + 1, uint32_t(std::bit_width(largest))));
  const GlesTextureFormat& format = data.format;
  if (data.target == GL_TEXTURE_2D_ARRAY || data.target == GL_TEXTURE_3D) {
    glTexStorage3D(data.target, levels, format.internal_format, GLsizei(data.width),
                   GLsizei(data.height), GLsizei(data.depth));
  } else {
    glTexStorage2D(data.target, levels, format.internal_format, GLsizei(data.width),
                   GLsizei(data.height));
  }
  glTexParameteri(data.target, GL_TEXTURE_BASE_LEVEL,
                  GLint(std::min(data.first_level, uint32_t(levels - 1))));
  glTexParameteri(data.target, GL_TEXTURE_MAX_LEVEL, GLint(levels - 1));
  // Guest blocks still to be transcoded: on the GPU (the levels then come from
  // transcode_destination_, bound as the unpack buffer), else here.
  std::vector<size_t> transcoded;
  bool from_unpack_buffer = false;
  if (data.gpu_transcode) {
    from_unpack_buffer = TranscodeOnGpu(data, levels, transcoded);
    if (!from_unpack_buffer) {
      TranscodeOnCpu(data, levels, transcoded);
    } else {
      // XPORT_GLES_GPU_TEXTURES=verify: the first textures' GPU bytes compared with the CPU's.
      static const bool verify = [] {
        const char* value = std::getenv("XPORT_GLES_GPU_TEXTURES");
        return value && std::strcmp(value, "verify") == 0;
      }();
      static uint32_t verified = 0, mismatched = 0;
      if (verify && verified < 64) {
        std::vector<size_t> cpu_offsets;
        TranscodeOnCpu(data, levels, cpu_offsets);
        const void* mapped = transcode_cpu_.empty()
                                 ? nullptr
                                 : glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0,
                                                    GLsizeiptr(transcode_cpu_.size()),
                                                    GL_MAP_READ_BIT);
        size_t different = 0;
        if (mapped) {
          const uint8_t* gpu = static_cast<const uint8_t*>(mapped);
          // Only the levels' blocks (the 16-byte padding between them is never written).
          const uint32_t block_bytes = CompressedBlockBytes(format.internal_format);
          for (size_t m = 0; m < data.mips.size(); ++m) {
            uint32_t columns = 0, rows = 0;
            if (cpu_offsets[m] == SIZE_MAX ||
                !TranscodedBlocks(data, data.mips[m], levels, columns, rows)) {
              continue;
            }
            const size_t end = cpu_offsets[m] + size_t(columns) * rows * block_bytes;
            for (size_t i = cpu_offsets[m]; i < end; ++i) different += gpu[i] != transcode_cpu_[i];
          }
          glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
        }
        ++verified;
        if (!mapped || different) ++mismatched;
        REXLOG_INFO("gles: GPU transcode check {:08X} format {} {}x{}: {} ({} of {} bytes differ); "
                    "{} of {} textures differ so far",
                    data.handle, uint32_t(data.info.format), data.width, data.height,
                    !mapped ? "not mapped" : different ? "DIFFERENT" : "identical", different,
                    transcode_cpu_.size(), mismatched, verified);
      }
    }
  }
  for (size_t mip_index = 0; mip_index < data.mips.size(); ++mip_index) {
    const GlesTextureData::Mip& mip = data.mips[mip_index];
    if (GLsizei(mip.level) >= levels) continue;
    // GL's own size of the level; the guest's (rounded) one may be larger.
    const GLsizei width = GLsizei(std::min(std::max(data.width >> mip.level, 1u), mip.width));
    const GLsizei height = GLsizei(std::min(std::max(data.height >> mip.level, 1u), mip.height));
    const GLsizei depth = GLsizei(data.target == GL_TEXTURE_3D
                                      ? std::min(std::max(data.depth >> mip.level, 1u), mip.depth)
                                      : 1u);
    const uint8_t* pixels = data.payload.data() + mip.offset;
    const GLint level = GLint(mip.level);
    if (format.compressed) {
      // GL takes exactly the level's blocks: the payload's rows (the guest's mip size, which may
      // be larger) cut to them.
      const uint32_t block_bytes = CompressedBlockBytes(format.internal_format);
      const uint32_t columns = (uint32_t(width) + 3) / 4, rows = (uint32_t(height) + 3) / 4;
      const uint32_t source_columns = mip.row_length / 4, source_rows = mip.image_height / 4;
      if (columns > source_columns || rows > source_rows) continue;
      const size_t size = size_t(columns) * rows * block_bytes * size_t(depth);
      if (data.gpu_transcode) {
        // Already GL's blocks (TranscodeOnGpu / TranscodeOnCpu): an unpack-buffer offset, or the
        // CPU copy.
        if (mip_index >= transcoded.size() || transcoded[mip_index] == SIZE_MAX) continue;
        pixels = from_unpack_buffer
                     ? reinterpret_cast<const uint8_t*>(uintptr_t(transcoded[mip_index]))
                     : transcode_cpu_.data() + transcoded[mip_index];
      } else if (columns != source_columns || (rows != source_rows && depth > 1)) {
        compressed_staging_.resize(size);
        for (GLsizei z = 0; z < depth; ++z) {
          for (uint32_t row = 0; row < rows; ++row) {
            std::memcpy(compressed_staging_.data() +
                            ((size_t(z) * rows + row) * columns) * block_bytes,
                        pixels + ((size_t(z) * source_rows + row) * source_columns) * block_bytes,
                        size_t(columns) * block_bytes);
          }
        }
        pixels = compressed_staging_.data();
      }
      if (data.target == GL_TEXTURE_2D_ARRAY || data.target == GL_TEXTURE_3D) {
        glCompressedTexSubImage3D(data.target, level, 0, 0,
                                  data.target == GL_TEXTURE_3D ? 0 : GLint(mip.layer), width,
                                  height, depth, format.internal_format, GLsizei(size), pixels);
      } else {
        const GLenum face = data.target == GL_TEXTURE_CUBE_MAP
                                ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + mip.layer
                                : GL_TEXTURE_2D;
        glCompressedTexSubImage2D(face, level, 0, 0, width, height, format.internal_format,
                                  GLsizei(size), pixels);
      }
      continue;
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, GLint(mip.row_length));
    glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, GLint(mip.image_height));
    if (data.target == GL_TEXTURE_2D_ARRAY || data.target == GL_TEXTURE_3D) {
      glTexSubImage3D(data.target, level, 0, 0,
                      data.target == GL_TEXTURE_3D ? 0 : GLint(mip.layer), width, height, depth,
                      format.format, format.type, pixels);
    } else {
      const GLenum face = data.target == GL_TEXTURE_CUBE_MAP
                              ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + mip.layer
                              : GL_TEXTURE_2D;
      glTexSubImage2D(face, level, 0, 0, width, height, format.format, format.type, pixels);
    }
  }
  if (from_unpack_buffer) glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, 0);
  return &texture;
}

namespace {

// gles_transcode_cs.h's mode for a transcoded guest format (0: none).
uint32_t TranscodeMode(xenos::TextureFormat base) {
  using F = xenos::TextureFormat;
  switch (base) {
    case F::k_DXT1: return 6;
    case F::k_DXT2_3: return 7;
    case F::k_DXT4_5: return 8;
    case F::k_DXT3A: return 9;
    case F::k_DXN: return 10;
    case F::k_CTX1: return 11;
    case F::k_DXT5A: return 12;
    default: return 0;
  }
}

// Guest bytes per block of a transcoded format.
uint32_t TranscodeSourceBlockBytes(uint32_t mode) {
  return mode == 6 || mode == 9 || mode == 11 || mode == 12 ? 8 : 16;
}

// The blocks GL takes for a transcoded level (GetGuestTexture's cut), false when the level is
// not uploaded.
bool TranscodedBlocks(const GlesTextureData& data, const GlesTextureData::Mip& mip,
                      GLsizei levels, uint32_t& columns, uint32_t& rows) {
  if (GLsizei(mip.level) >= levels) return false;
  const uint32_t width = std::min(std::max(data.width >> mip.level, 1u), mip.width);
  const uint32_t height = std::min(std::max(data.height >> mip.level, 1u), mip.height);
  columns = (width + 3) / 4;
  rows = (height + 3) / 4;
  return columns && rows && columns <= mip.row_length / 4 && rows <= mip.image_height / 4;
}

// Where block (x, y) of a transcoded level starts in the payload (as gles_transcode_cs.h finds it).
size_t TranscodedSourceOffset(const GlesTextureData::Mip& mip, uint32_t x, uint32_t y,
                              uint32_t log2_bytes) {
  const uint32_t sx = mip.packed_x + x, sy = mip.packed_y + y;
  if (mip.tiled) {
    return mip.offset + uint32_t(texture_util::GetTiledOffset2D(int32_t(sx), int32_t(sy),
                                                                mip.source_pitch, log2_bytes));
  }
  return mip.offset + ((size_t(sy) * mip.source_pitch + sx) << log2_bytes);
}

// Where each level's transcoded blocks go in one tightly packed area; its size.
size_t PlanTranscodedLevels(const GlesTextureData& data, GLsizei levels, uint32_t block_bytes,
                            std::vector<size_t>& offsets) {
  offsets.assign(data.mips.size(), SIZE_MAX);
  size_t total = 0;
  for (size_t i = 0; i < data.mips.size(); ++i) {
    const GlesTextureData::Mip& mip = data.mips[i];
    uint32_t columns = 0, rows = 0;
    // (Blocks outside the payload are transcoded as zeros: TranscodedSourceOffset.)
    if (!TranscodedBlocks(data, mip, levels, columns, rows) || mip.offset % 4) continue;
    offsets[i] = total;
    total += rex::round_up(size_t(columns) * rows * block_bytes, size_t(16), false);
  }
  return total;
}

}  // namespace

bool GlesRenderer::InitializeTranscodeProgram() {
  if (transcode_program_) return true;
  if (transcode_program_failed_) return false;
  transcode_program_failed_ = true;  // until it links
  const GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
  const char* source = kTranscodeComputeShader;
  glShaderSource(shader, 1, &source, nullptr);
  glCompileShader(shader);
  GLint ok = GL_FALSE;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[1024] = {};
    glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
    REXLOG_ERROR("gles: texture transcode compute shader failed (CPU transcode instead): {}", log);
    glDeleteShader(shader);
    return false;
  }
  const GLuint program = glCreateProgram();
  glAttachShader(program, shader);
  glLinkProgram(program);
  glDeleteShader(shader);
  glGetProgramiv(program, GL_LINK_STATUS, &ok);
  if (!ok) {
    REXLOG_ERROR("gles: texture transcode program did not link (CPU transcode instead)");
    glDeleteProgram(program);
    return false;
  }
  transcode_program_ = program;
  transcode_job_location_ = glGetUniformLocation(program, "u_job");
  transcode_source_location_ = glGetUniformLocation(program, "u_source");
  transcode_offsets_location_ = glGetUniformLocation(program, "u_offsets");
  glGenBuffers(1, &transcode_source_);
  glGenBuffers(1, &transcode_destination_);
  transcode_program_failed_ = false;
  REXLOG_INFO("gles: block formats transcoded to ETC2/EAC by a compute shader");
  return true;
}

bool GlesRenderer::TranscodeOnGpu(const GlesTextureData& data, GLsizei levels,
                                  std::vector<size_t>& offsets) {
  const uint32_t mode = TranscodeMode(GetBaseFormat(data.info.format));
  if (!mode || data.payload.empty() || !InitializeTranscodeProgram()) return false;
  const uint32_t block_bytes = CompressedBlockBytes(data.format.internal_format);
  const size_t total = PlanTranscodedLevels(data, levels, block_bytes, offsets);
  if (!total) return false;
  // The draw's program (BindTextures runs with it bound) and the heap's storage bindings are
  // put back after the dispatches.
  GLint previous_program = 0;
  glGetIntegerv(GL_CURRENT_PROGRAM, &previous_program);
  // Both orphaned: a texture made earlier this frame may still be transcoding from them.
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, transcode_source_);
  glBufferData(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(data.payload.size()), data.payload.data(),
               GL_STREAM_DRAW);
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, transcode_destination_);
  glBufferData(GL_SHADER_STORAGE_BUFFER, GLsizeiptr(total), nullptr, GL_STREAM_COPY);
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, transcode_source_);
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, transcode_destination_);
  glUseProgram(transcode_program_);
  for (size_t i = 0; i < data.mips.size(); ++i) {
    if (offsets[i] == SIZE_MAX) continue;
    const GlesTextureData::Mip& mip = data.mips[i];
    uint32_t columns = 0, rows = 0;
    TranscodedBlocks(data, mip, levels, columns, rows);
    glUniform4ui(transcode_job_location_, mode, columns, rows,
                 (mip.tiled ? 1u : 0u) | (uint32_t(data.source_endian) << 4));
    glUniform4ui(transcode_source_location_, GLuint(mip.offset), mip.source_pitch, mip.packed_x,
                 mip.packed_y);
    glUniform2ui(transcode_offsets_location_, GLuint(offsets[i] / 4),
                 GLuint(data.payload.size() / 4));
    glDispatchCompute((columns + 7) / 8, (rows + 7) / 8, 1);
  }
  glMemoryBarrier(GL_PIXEL_BUFFER_BARRIER_BIT);
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, kHeapBinding, heap_.buffer());
  glBindBufferBase(GL_SHADER_STORAGE_BUFFER, kExportHeapBinding, heap_.buffer());
  glUseProgram(GLuint(previous_program));
  bound_program_ = GLuint(previous_program);
  glBindBuffer(GL_PIXEL_UNPACK_BUFFER, transcode_destination_);
  ++gpu_transcoded_textures_;
  return true;
}

void GlesRenderer::TranscodeOnCpu(const GlesTextureData& data, GLsizei levels,
                                  std::vector<size_t>& offsets) {
  const xenos::TextureFormat base = GetBaseFormat(data.info.format);
  const uint32_t mode = TranscodeMode(base);
  if (!mode) {
    offsets.assign(data.mips.size(), SIZE_MAX);
    return;
  }
  const uint32_t block_bytes = CompressedBlockBytes(data.format.internal_format);
  const uint32_t source_block_bytes = TranscodeSourceBlockBytes(mode);
  const uint32_t log2_bytes = source_block_bytes == 8 ? 3 : 4;
  transcode_cpu_.resize(PlanTranscodedLevels(data, levels, block_bytes, offsets));
  for (size_t i = 0; i < data.mips.size(); ++i) {
    if (offsets[i] == SIZE_MAX) continue;
    const GlesTextureData::Mip& mip = data.mips[i];
    uint32_t columns = 0, rows = 0;
    TranscodedBlocks(data, mip, levels, columns, rows);
    for (uint32_t y = 0; y < rows; ++y) {
      for (uint32_t x = 0; x < columns; ++x) {
        uint8_t* out =
            transcode_cpu_.data() + offsets[i] + (size_t(y) * columns + x) * block_bytes;
        const size_t source = TranscodedSourceOffset(mip, x, y, log2_bytes);
        if (source + source_block_bytes > data.payload.size()) {
          std::memset(out, 0, block_bytes);
          continue;
        }
        uint8_t block[16];
        texture_conversion::CopySwapBlock(data.source_endian, block, data.payload.data() + source,
                                          source_block_bytes);
        GlesTranscodeBlock(base, block, out);
      }
    }
  }
}

void GlesRenderer::SetSwizzle(GLuint texture, GLenum target, std::array<GLint, 4>& current,
                              const std::array<GLint, 4>& wanted) {
  (void)texture;
  if (current == wanted) return;
  glTexParameteri(target, GL_TEXTURE_SWIZZLE_R, wanted[0]);
  glTexParameteri(target, GL_TEXTURE_SWIZZLE_G, wanted[1]);
  glTexParameteri(target, GL_TEXTURE_SWIZZLE_B, wanted[2]);
  glTexParameteri(target, GL_TEXTURE_SWIZZLE_A, wanted[3]);
  current = wanted;
}

GLuint GlesRenderer::GetSampler(const xenos::xe_gpu_texture_fetch_t& fetch,
                                uint32_t forced_filters, bool filterable) {
  // Filters the shader forces (Halo 3, shader_translator.h ShaderFetchFilters): mag bits 0-1,
  // min 2-3, mip 4-5 (3: the fetch constant's).
  uint32_t mag = uint32_t(fetch.mag_filter), min = uint32_t(fetch.min_filter),
           mip = uint32_t(fetch.mip_filter);
  if (forced_filters) {
    if ((forced_filters & 3u) != 3u) mag = forced_filters & 3u;
    if (((forced_filters >> 2) & 3u) != 3u) min = (forced_filters >> 2) & 3u;
    if (((forced_filters >> 4) & 3u) != 3u) mip = (forced_filters >> 4) & 3u;
  }
  // Anisotropy: the fetch constant's (kMax_1_1 to kMax_16_1: 1 to 16), or the shader's (bits 6-8,
  // 7: the constant's), up to the device's limit.
  uint32_t aniso = uint32_t(fetch.aniso_filter);
  if (forced_filters && ((forced_filters >> 6) & 7u) != 7u) aniso = (forced_filters >> 6) & 7u;
  uint32_t anisotropy = aniso >= 1u && aniso <= 5u ? 1u << (aniso - 1u) : 1u;
  anisotropy = uint32_t(std::min(float(anisotropy), context_.limits().max_anisotropy));
  if (!filterable) {
    mag = min = mip = 0;
    anisotropy = 1;
  }
  struct Key {
    uint32_t clamp_x, clamp_y, clamp_z, mag, min, mip, border, anisotropy;
  } key{uint32_t(fetch.clamp_x), uint32_t(fetch.clamp_y), uint32_t(fetch.clamp_z), mag, min, mip,
        uint32_t(fetch.border_color), anisotropy};
  const uint64_t hash = Hash(&key, sizeof(key));
  if (const auto found = samplers_.find(hash); found != samplers_.end()) return found->second;
  GLuint sampler = 0;
  glGenSamplers(1, &sampler);
  const bool linear_mag = mag == uint32_t(xenos::TextureFilter::kLinear);
  const bool linear_min = min == uint32_t(xenos::TextureFilter::kLinear);
  GLenum min_filter;
  if (mip == uint32_t(xenos::TextureFilter::kBaseMap)) {
    min_filter = linear_min ? GL_LINEAR : GL_NEAREST;
  } else if (mip == uint32_t(xenos::TextureFilter::kLinear)) {
    min_filter = linear_min ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
  } else {
    min_filter = linear_min ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
  }
  glSamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, linear_mag ? GL_LINEAR : GL_NEAREST);
  glSamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, GLint(min_filter));
  glSamplerParameteri(sampler, GL_TEXTURE_WRAP_S, GLint(ClampModeToGl(fetch.clamp_x)));
  glSamplerParameteri(sampler, GL_TEXTURE_WRAP_T, GLint(ClampModeToGl(fetch.clamp_y)));
  glSamplerParameteri(sampler, GL_TEXTURE_WRAP_R, GLint(ClampModeToGl(fetch.clamp_z)));
  const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  const float black[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  glSamplerParameterfv(sampler, GL_TEXTURE_BORDER_COLOR,
                       fetch.border_color == xenos::BorderColor::k_ABGR_White ? white : black);
  if (anisotropy > 1) {
    glSamplerParameterf(sampler, GL_TEXTURE_MAX_ANISOTROPY_EXT, float(anisotropy));
  }
  samplers_.emplace(hash, sampler);
  return sampler;
}

bool GlesRenderer::BindTextures(const GlesDrawPacket& packet, const GlesProgram& program) {
#if ((XPORT_TITLE_ID == 0x4D5307E6 || XPORT_TITLE_ID == 0x4D530919))
  ShaderFetchFilters vertex_filters, pixel_filters;
  const bool vertex_forced = FindShaderFetchFilters(packet.vertex_shader_hash, vertex_filters);
  const bool pixel_forced =
      packet.pixel_shader_hash && FindShaderFetchFilters(packet.pixel_shader_hash, pixel_filters);
#endif
  // The guest textures made (or made again) first: making one binds it on the active unit, which
  // is one this loop already bound. Halo 3's movie planes are new every frame: the A plane (white)
  // took the Cr plane's unit, and the intro movie came out pink.
  for (const GlesProgramTexture& unit : program.textures) {
    const GlesTextureBinding& binding = packet.textures[unit.slot];
    if (binding.data && binding.data->target == TextureTarget(unit.dimension)) {
      GetGuestTexture(*binding.data);
    }
  }
  for (const GlesProgramTexture& unit : program.textures) {
    const GlesTextureBinding& binding = packet.textures[unit.slot];
    const GLenum target = TextureTarget(unit.dimension);
    const GLuint gl_unit = GLuint(unit.unit);
    // The texture bound on the unit (skipped when it already is), then its swizzle (a parameter
    // of the texture bound on the active unit: that unit made active only when it changes).
    const auto bind = [&](GLuint bound, std::array<GLint, 4>& current,
                          const std::array<GLint, 4>& wanted) {
      BindTextureCached(gl_unit, target, bound);
      if (current != wanted) {
        ActiveUnitCached(gl_unit);
        SetSwizzle(bound, target, current, wanted);
      }
    };
    GLuint texture = 0;
    bool filterable = true;
    bool has_texture = false;
    GuestTexture* guest = binding.data && binding.data->target == target
                              ? GetGuestTexture(*binding.data)
                              : nullptr;
    if (guest) {
      texture = guest->texture;
      bind(texture, guest->swizzle,
           SwizzleToGl(ComposeSwizzle(binding.fetch.swizzle, binding.data->format.host_swizzle)));
      filterable = IsFilterable(binding.data->format.internal_format);
      has_texture = true;
    } else if (binding.data) {
      // Not converted (or another dimension): the null texture below.
    } else if (binding.packed_depth_source && target == GL_TEXTURE_2D) {
      if (PackedDepthView* view = GetPackedDepthView(binding.packed_depth_source)) {
        texture = view->texture;
        bind(texture, view->swizzle,
             SwizzleToGl(ComposeSwizzle(binding.fetch.swizzle, xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA)));
        has_texture = true;
      }
    } else if (binding.resolved_handle && target == GL_TEXTURE_2D) {
      const auto resolved = resolved_textures_.find(binding.resolved_handle);
      if (resolved != resolved_textures_.end()) {
        ResolvedTexture& image = resolved->second;
        texture = image.texture;
        // Resolved textures already store logical RGBA (or Depth in .r), never guest BGRA bytes.
        // Preserve only constant 0/1 overrides from fetch.swizzle, matching graphics_system.cpp.
        uint32_t swizzle = image.depth ? xenos::XE_GPU_TEXTURE_SWIZZLE_RRRR
                                       : xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA;
        for (uint32_t component = 0; component < 4; ++component) {
          const uint32_t guest_component = (binding.fetch.swizzle >> (component * 3)) & 7u;
          if (guest_component >= xenos::XE_GPU_TEXTURE_SWIZZLE_0) {
            swizzle = (swizzle & ~(7u << (component * 3))) | (guest_component << (component * 3));
          }
        }
        bind(texture, image.swizzle, SwizzleToGl(swizzle));
        filterable = IsFilterable(image.internal_format);
        has_texture = true;
      }
    }
    if (Dumping()) {
      // Where the texture came from, and why there is none when the null one is bound.
      const char* source = !has_texture                ? "null"
                           : binding.data             ? "cpu"
                           : binding.packed_depth_source ? "packed_depth"
                                                         : "resolved";
      const char* why = "";
      if (!has_texture) {
        why = !binding.valid()                               ? "nothing captured for the slot"
              : binding.data && binding.data->target != target ? "captured with another dimension"
              : binding.resolved_handle && target != GL_TEXTURE_2D ? "resolved, not 2D"
              : binding.resolved_handle                       ? "resolve destination gone"
              : binding.packed_depth_source                   ? "packed depth view failed"
                                                              : "unknown";
      }
      GLenum internal_format = 0;
      uint32_t handle = 0;
      if (binding.data) {
        internal_format = binding.data->format.internal_format;
        handle = binding.data->handle;
      } else if (binding.resolved_handle) {
        handle = binding.resolved_handle;
        if (const auto r = resolved_textures_.find(handle); r != resolved_textures_.end()) {
          internal_format = r->second.internal_format;
        }
      } else if (binding.packed_depth_source) {
        handle = binding.packed_depth_source;
      }
      capture_textures_.push_back(fmt::format(
          "{{\"unit\":{},\"slot\":{},\"stage\":\"{}\",\"dimension\":{},\"source\":\"{}\","
          "\"why\":\"{}\",\"handle\":\"{:08X}\",\"fetch_format\":{},\"fetch_w\":{},\"fetch_h\":{},"
          "\"base\":\"{:05X}000\",\"swizzle\":\"{:03o}\",\"sign\":[{},{},{},{}],\"gl\":\"{:#x}\","
          "\"sampler_flags\":\"{:08X}\"}}",
          unit.unit, unit.slot, unit.vertex ? "vertex" : "pixel", uint32_t(unit.dimension), source,
          why, handle, uint32_t(binding.fetch.format), uint32_t(binding.fetch.size_2d.width) + 1,
          uint32_t(binding.fetch.size_2d.height) + 1, uint32_t(binding.fetch.base_address),
          uint32_t(binding.fetch.swizzle), uint32_t(binding.fetch.sign_x),
          uint32_t(binding.fetch.sign_y), uint32_t(binding.fetch.sign_z),
          uint32_t(binding.fetch.sign_w), internal_format, binding.sampler_flags));
    }
    if (!has_texture) {
      const GLuint null_texture = GetNullTexture(unit.dimension);  // may create (and bind) it
      BindTextureCached(gl_unit, target, null_texture);
      BindSamplerCached(gl_unit, 0);
      continue;
    }
    uint32_t forced = 0;
#if ((XPORT_TITLE_ID == 0x4D5307E6 || XPORT_TITLE_ID == 0x4D530919))
    if (unit.vertex ? vertex_forced : pixel_forced) {
      const ShaderFetchFilters& filters = unit.vertex ? vertex_filters : pixel_filters;
      if (filters.mask & (1u << unit.slot)) forced = filters.filters[unit.slot];
    }
#endif
    BindSamplerCached(gl_unit, GetSampler(binding.fetch, forced, filterable));
  }
  return true;
}

// ---------- vertices ----------

GLuint GlesRenderer::GetVertexBuffer(const GlesBufferData& buffer, uint32_t stream,
                                     const GlesDrawPacket& packet, const GlesProgram& program) {
  const GlesStreamBinding& binding = packet.streams[stream];
  // The conversion depends on the stream's elements and the inputs that read them.
  uint64_t key = Hash(&buffer.generation, sizeof(buffer.generation), stream);
  key = Hash(&binding.offset, sizeof(binding.offset), key);
  key = Hash(&binding.stride, sizeof(binding.stride), key);
  for (const VertexElement& element : *packet.declaration) {
    if (element.stream != stream) continue;
    const GlesVertexInput* input =
        FindInput(program, VertexUsageLocation(element.usage, element.usage_index));
    const uint64_t words[2] = {uint64_t(element.type) | uint64_t(element.offset) << 32,
                               input ? input->numeric + 1u : 0u};
    key = Hash(words, sizeof(words), key);
  }
  VertexBuffer& entry = vertex_buffers_[key];
  entry.last_used_frame = frame_;
  if (entry.buffer) return entry.buffer;
  std::vector<uint8_t> converted(buffer.payload.size());
  CopyGuestWordsToHost(converted.data(), buffer.payload.data(), converted.size());
  ConvertVertexElements(converted.data(), buffer.payload.data(), converted.size(),
                        *packet.declaration, stream, binding.offset, binding.stride, program);
  glGenBuffers(1, &entry.buffer);
  glBindBuffer(GL_ARRAY_BUFFER, entry.buffer);
  glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(converted.size()), converted.data(), GL_STATIC_DRAW);
  return entry.buffer;
}

GLuint GlesRenderer::GetIndexBuffer(const GlesBufferData& buffer, bool index32) {
  const uint64_t key = buffer.generation * 2 + (index32 ? 1 : 0);
  VertexBuffer& entry = index_buffers_[key];
  entry.last_used_frame = frame_;
  if (entry.buffer) return entry.buffer;
  std::vector<uint8_t> converted(buffer.payload.size());
  const uint8_t* source = buffer.payload.data();
  if (index32) {
    for (size_t i = 0; i + 4 <= converted.size(); i += 4) {
      uint32_t value;
      std::memcpy(&value, source + i, 4);
      value = __builtin_bswap32(value);
      // Xenos indices are 24 bits; the restart index stays the fixed one GL knows.
      if (value != 0xFFFFFFFFu) value &= xenos::kVertexIndexMask;
      std::memcpy(converted.data() + i, &value, 4);
    }
  } else {
    for (size_t i = 0; i + 2 <= converted.size(); i += 2) {
      uint16_t value;
      std::memcpy(&value, source + i, 2);
      value = __builtin_bswap16(value);
      std::memcpy(converted.data() + i, &value, 2);
    }
  }
  glGenBuffers(1, &entry.buffer);
  glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, entry.buffer);
  bound_element_buffer_ = entry.buffer;
  glBufferData(GL_ELEMENT_ARRAY_BUFFER, GLsizeiptr(converted.size()), converted.data(),
               GL_STATIC_DRAW);
  return entry.buffer;
}

bool GlesRenderer::BindVertexInputs(const GlesDrawPacket& packet, const GlesProgram& program,
                                    size_t up_offset, uint32_t up_stride) {
  uint32_t enabled = 0;
  // Each stream's converted buffer, looked up once per draw (its key hashes the stream's
  // elements: the same for every input reading it).
  std::array<GLuint, kVertexStreamCount> stream_buffers{};
  for (const GlesVertexInput& input : program.vertex_inputs) {
    const GLuint attribute = input.attribute;
    if (attribute >= 32) continue;
    const VertexElement* element = nullptr;
    if (packet.declaration) {
      for (const VertexElement& candidate : *packet.declaration) {
        if (VertexUsageLocation(candidate.usage, candidate.usage_index) == input.location) {
          element = &candidate;
          break;
        }
      }
    }
    GlesVertexFormat format{};
    GLuint buffer = 0;
    GLintptr offset = 0;
    GLsizei stride = 0;
    if (element) {
      format = GetVertexFormat(element->type, GlesNumeric(input.numeric));
      if (up_offset != SIZE_MAX && element->stream == 0) {
        buffer = vertices_.buffer();
        offset = GLintptr(up_offset);
        stride = GLsizei(up_stride);
      } else if (packet.type != CommandType::kDrawPrimitiveUp &&
                 element->stream < kVertexStreamCount) {
        const GlesStreamBinding& stream = packet.streams[element->stream];
        if (stream.buffer && stream.stride && stream.offset < stream.buffer->payload.size()) {
          GLuint& converted = stream_buffers[element->stream];
          if (!converted) {
            converted = GetVertexBuffer(*stream.buffer, element->stream, packet, program);
          }
          buffer = converted;
          offset = GLintptr(stream.offset);
          stride = GLsizei(stream.stride);
        }
      }
    }
    // Each call only when the attribute's state changes (attributes_: what was last set).
    AttributeState& state = attributes_[attribute];
    if (!buffer || !format.size) {
      // No data: the input reads (0, 0, 0, 1), as an unbound Vulkan input does here.
      if (state.enabled) {
        glDisableVertexAttribArray(attribute);
        state.enabled = false;
      }
      if (state.constant != int8_t(input.numeric)) {
        if (input.numeric == 1) {
          glVertexAttribI4i(attribute, 0, 0, 0, 1);
        } else if (input.numeric == 2) {
          glVertexAttribI4ui(attribute, 0, 0, 0, 1);
        } else {
          glVertexAttrib4f(attribute, 0.0f, 0.0f, 0.0f, 1.0f);
        }
        state.constant = int8_t(input.numeric);
      }
      continue;
    }
    if (state.buffer != buffer || state.offset != offset || state.stride != stride) {
      glBindVertexBuffer(attribute, buffer, offset, stride);
      state.buffer = buffer;
      state.offset = offset;
      state.stride = stride;
    }
    const GLuint relative_offset = element->offset;
    const bool normalized = format.normalized != GL_FALSE;
    if (state.size != format.size || state.type != format.type ||
        state.normalized != normalized || state.integer != format.integer ||
        state.relative_offset != relative_offset) {
      if (format.integer) {
        glVertexAttribIFormat(attribute, format.size, format.type, relative_offset);
      } else {
        glVertexAttribFormat(attribute, format.size, format.type, format.normalized,
                             relative_offset);
      }
      state.size = format.size;
      state.type = format.type;
      state.normalized = normalized;
      state.integer = format.integer;
      state.relative_offset = relative_offset;
    }
    if (!state.binding_set) {
      glVertexAttribBinding(attribute, attribute);
      state.binding_set = true;
    }
    if (!state.enabled) {
      glEnableVertexAttribArray(attribute);
      state.enabled = true;
    }
    enabled |= 1u << attribute;
  }
  // Attributes a previous program used and this one does not read.
  for (uint32_t stale = enabled_attributes_ & ~enabled; stale; stale &= stale - 1) {
    const uint32_t attribute = uint32_t(std::countr_zero(stale));
    if (attributes_[attribute].enabled) {
      glDisableVertexAttribArray(GLuint(attribute));
      attributes_[attribute].enabled = false;
    }
  }
  enabled_attributes_ = enabled;
  return true;
}

// ---------- constants ----------

bool GlesRenderer::WriteConstants(const GlesDrawPacket& packet, uint32_t width, uint32_t height,
                                  uint32_t& vertex_offset, uint32_t& pixel_offset,
                                  uint32_t& shared_offset) {
  // Offsets remembered from another segment may be overwritten once the ring comes round.
  if (constant_offsets_generation_ != heap_.generation()) {
    constant_offsets_.clear();
    constant_holders_.clear();
    constant_offsets_generation_ = heap_.generation();
  }
  fetch_table_offset_ = 0;  // set below when the draw has a fetch table
  // Banks and the shared block are also bound as uniform buffer ranges (bindings 2-4): at the
  // device's uniform buffer offset alignment.
  const size_t ubo_alignment =
      std::max<size_t>(64, size_t(std::max(context_.limits().uniform_buffer_alignment, 1)));
  const auto bank = [this, ubo_alignment](const std::shared_ptr<const std::vector<uint8_t>>& data,
                                          uint32_t& offset) {
    if (!data) {
      offset = 0;
      return true;
    }
    if (const auto found = constant_offsets_.find(data.get()); found != constant_offsets_.end()) {
      offset = found->second;
      return true;
    }
    const size_t written = heap_.Write(data->data(), data->size(), ubo_alignment);
    if (written == SIZE_MAX) return false;
    offset = uint32_t(written);
    constant_offsets_.emplace(data.get(), offset);
    constant_holders_.push_back(data);
    return true;
  };
  if (!bank(packet.vertex_constants, vertex_offset) || !bank(packet.pixel_constants, pixel_offset)) {
    return false;
  }

  SharedConstants shared{};
  // The computed-fetch table (XenosRecomp's XcFetchVertex): 128 slots {offset, 0, size, endian},
  // 64 declaration elements, then the resolved elements, then the patch records entry (zero).
  if (packet.computed_fetch) {
    constexpr uint32_t kSlotCount = 128, kStreamSlotBase = 96, kLocationCount = 64;
    constexpr uint32_t kResolvedBase = kSlotCount + kLocationCount;
    constexpr uint32_t kEntries = kResolvedBase + 2 * kLocationCount + 1;
    // Reused (no allocation per draw), cleared.
    std::vector<uint32_t>& table = fetch_table_;
    table.assign(size_t(kEntries) * 4, 0);
    const auto upload = [&](const std::shared_ptr<const void>& holder, const uint8_t* data,
                            size_t size) -> uint32_t {
      const void* key = holder.get();
      if (const auto found = constant_offsets_.find(key); found != constant_offsets_.end()) {
        return found->second;
      }
      const size_t written = heap_.Write(data, size, 16);
      if (written == SIZE_MAX) return 0;
      constant_offsets_.emplace(key, uint32_t(written));
      constant_holders_.push_back(holder);
      return uint32_t(written);
    };
    for (const GlesComputedFetch& fetch : packet.computed_fetches) {
      if (fetch.slot >= kStreamSlotBase || !fetch.size) continue;
      uint32_t offset = 0;
      // A range a memory export region holds: the region (what the shaders wrote).
      if (!RedirectToRegion(fetch.address, fetch.size, offset)) {
        if (fetch.data) {
          offset = upload(fetch.data, fetch.data->data(), fetch.data->size());
        } else {
          // Captured inside a region that is gone now: the guest's bytes as they are now.
          const uint8_t* source = memory_->TranslatePhysical<const uint8_t*>(fetch.address);
          if (!source) continue;
          const size_t written = heap_.Write(source, fetch.size, 16);
          offset = written == SIZE_MAX ? 0 : uint32_t(written);
        }
        if (!offset) return false;
      }
      uint32_t* entry = &table[size_t(fetch.slot) * 4];
      entry[0] = offset;
      entry[2] = fetch.size;
      entry[3] = fetch.endian;
    }
    if (packet.declaration) {
      std::array<std::array<uint32_t, 4>, kVertexStreamCount> stream_entries{};
      uint32_t streams_written = 0;
      for (const VertexElement& element : *packet.declaration) {
        const uint32_t location = VertexUsageLocation(element.usage, element.usage_index);
        if (location >= kLocationCount || element.stream >= kVertexStreamCount) continue;
        const GlesStreamBinding& stream = packet.streams[element.stream];
        if (!stream.buffer || stream.buffer->payload.empty()) continue;
        uint32_t* entry = &table[size_t(kSlotCount + location) * 4];
        if (entry[3] & 0x80000000u) continue;
        const uint32_t slot = kStreamSlotBase + element.stream;
        if (!(streams_written & (1u << element.stream))) {
          uint32_t offset = 0;
          if (!RedirectToRegion(stream.buffer->address,
                                uint32_t(stream.buffer->payload.size()), offset)) {
            offset = upload(stream.buffer, stream.buffer->payload.data(),
                            stream.buffer->payload.size());
          }
          if (!offset) return false;
          stream_entries[element.stream] = {offset, 0, uint32_t(stream.buffer->payload.size()),
                                            stream.buffer->endian};
          std::memcpy(&table[size_t(slot) * 4], stream_entries[element.stream].data(), 16);
          streams_written |= 1u << element.stream;
        }
        const uint32_t type = element.type;
        const uint32_t words[4] = {slot, (stream.offset + element.offset) / 4u, stream.stride / 4u,
                                   (type & 0x3FFu) | 0x400u |
                                       (((type >> 10) & 0xFFFu) << 16) | 0x80000000u};
        std::memcpy(entry, words, 16);
        uint32_t* resolved = &table[size_t(kResolvedBase + 2 * location) * 4];
        std::memcpy(resolved, stream_entries[element.stream].data(), 16);
        std::memcpy(resolved + 4, words, 16);
      }
    }
    // At the uniform buffer alignment: also bound as the vertex shader's XcFetchTableBlock.
    const size_t written = heap_.Write(table.data(), table.size() * 4, ubo_alignment);
    if (written == SIZE_MAX) return false;
    shared.vertex_fetch_table[0] = uint32_t(written);
    fetch_table_offset_ = uint32_t(written);
  }

  // The memory export region table (XenosRecomp's XcMemExport): {count}, then per region
  // {guest base, bytes, heap offset, 0}.
  if (!regions_.empty()) {
    const uint32_t count = uint32_t(std::min<size_t>(regions_.size(), 32));
    std::vector<uint32_t> table(4 + size_t(count) * 4, 0);
    table[0] = count;
    for (uint32_t r = 0; r < count; ++r) {
      table[4 + r * 4] = regions_[r].guest_base;
      table[5 + r * 4] = regions_[r].bytes;
      table[6 + r * 4] = regions_[r].offset;
    }
    const size_t written = heap_.Write(table.data(), table.size() * 4, 16);
    if (written == SIZE_MAX) return false;
    shared.memexport_table[0] = uint32_t(written);
  }

  for (uint32_t stage = 0; stage < kTextureStageCount; ++stage) {
    const GlesTextureBinding& binding = packet.textures[stage];
    uint32_t sampler_flags = binding.valid() ? binding.sampler_flags : stage;
    // A resolve of a k_8_8_8_8_GAMMA surface holds linear values already: no gamma decode
    // (bit 31), or the world comes out darkened twice (graphics_system.cpp, Halo 3).
    if (binding.resolved_handle) {
      const auto resolved = resolved_textures_.find(binding.resolved_handle);
      if (resolved != resolved_textures_.end() && resolved->second.linear_from_gamma) {
        sampler_flags &= ~0x80000000u;
      }
    }
    const float lod_bias =
        binding.valid() ? std::clamp(float(binding.fetch.lod_bias) / 32.0f, -15.0f, 15.0f) : 0.0f;
    if (stage < kLegacySharedTextureStageCount) {
      shared.texture_2d_indices[stage] = stage;
      shared.texture_2d_array_indices[stage] = stage;
      shared.texture_3d_indices[stage] = stage;
      shared.texture_cube_indices[stage] = stage;
      shared.sampler_indices[stage] = sampler_flags;
      shared.sampler_lod_bias[stage] = lod_bias;
      for (uint32_t i = 0; i < 4; ++i) shared.texture_info[stage][i] = binding.texture_info[i];
    } else {
      const uint32_t hi = stage - kLegacySharedTextureStageCount;
      shared.texture_2d_indices_hi[hi] = stage;
      shared.texture_2d_array_indices_hi[hi] = stage;
      shared.texture_3d_indices_hi[hi] = stage;
      shared.texture_cube_indices_hi[hi] = stage;
      shared.sampler_indices_hi[hi] = sampler_flags;
      shared.sampler_lod_bias_hi[hi] = lod_bias;
      for (uint32_t i = 0; i < 4; ++i) shared.texture_info_hi[hi][i] = binding.texture_info[i];
    }
  }
  const GlesFixedState& fixed = packet.fixed;
  for (uint32_t i = 0; i < 4; ++i) {
    shared.clip_plane[i] = std::bit_cast<float>(fixed.clip_plane_bits[i]);
  }
  shared.clip_plane_enabled = (fixed.user_clip_plane_enable_mask & 1u) != 0;
  shared.clip_plane_mask = fixed.user_clip_plane_enable_mask;
  for (uint32_t i = 0; i < 20; ++i) {
    shared.clip_planes_1_5[i] = std::bit_cast<float>(fixed.clip_plane_bits[4 + i]);
  }
  shared.alpha_threshold = fixed.alpha_reference;
  shared.alpha_to_mask = fixed.alpha_to_mask;
  // The coverage the shader makes from alpha (Xenos alpha-to-mask) is for the target's samples.
  shared.alpha_to_mask_sample_count = draw_samples_;
  shared.booleans = PackNativeShaderBooleans(packet.booleans[0], packet.booleans[1]);
  shared.extended_booleans[0] = packet.booleans[0];
  shared.extended_booleans[1] = packet.booleans[2];
  shared.extended_booleans[2] = packet.booleans[1];
  shared.extended_booleans[3] = packet.booleans[3];
  std::copy(packet.loop_constants.begin(), packet.loop_constants.end(),
            std::begin(shared.loop_constants));
  shared.half_pixel_offset_x = 1.0f / float(std::max(width, 1u));
  shared.half_pixel_offset_y = -1.0f / float(std::max(height, 1u));
  shared.point_diameter_min = float(fixed.point_minmax & 0xFFFFu) * (2.0f / 16.0f);
  shared.point_diameter_max = float(fixed.point_minmax >> 16) * (2.0f / 16.0f);
  shared.point_constant_diameter = float(fixed.point_size >> 16) * (2.0f / 16.0f);
  shared.point_host_scale = 1.0f;
  // The same block as the last draw's, in the same heap segment: that copy (most draws repeat it).
  if (last_shared_generation_ == heap_.generation() && last_shared_.size() == sizeof(shared) &&
      !std::memcmp(last_shared_.data(), &shared, sizeof(shared))) {
    shared_offset = last_shared_offset_;
    return true;
  }
  const size_t written = heap_.Write(&shared, sizeof(shared), ubo_alignment);
  if (written == SIZE_MAX) return false;
  shared_offset = uint32_t(written);
  last_shared_.assign(reinterpret_cast<const uint8_t*>(&shared),
                      reinterpret_cast<const uint8_t*>(&shared) + sizeof(shared));
  last_shared_offset_ = shared_offset;
  last_shared_generation_ = heap_.generation();
  return true;
}

// ---------- fixed function ----------

void GlesRenderer::ApplyFixedState(const GlesFixedState& state, uint32_t color_mask,
                                   bool depth_target, bool stencil_target, GLenum mode) {
  // The same state as the last draw, nothing else having changed GL's since (the renderer's own
  // passes call InvalidateFixedState): no calls at all. Consecutive draws mostly share it.
  if (fixed_state_valid_ && applied_color_mask_ == color_mask &&
      applied_depth_target_ == depth_target && applied_stencil_target_ == stencil_target &&
      applied_mode_ == mode && !std::memcmp(&applied_fixed_, &state, sizeof(state))) {
    return;
  }
  fixed_state_valid_ = true;
  applied_fixed_ = state;
  applied_color_mask_ = color_mask;
  applied_depth_target_ = depth_target;
  applied_stencil_target_ = stencil_target;
  applied_mode_ = mode;
  // Viewport (guest rows, see the header) and depth range.
  const float viewport_x = std::bit_cast<float>(state.viewport_bits[0]);
  const float viewport_y = std::bit_cast<float>(state.viewport_bits[1]);
  const float viewport_width = std::bit_cast<float>(state.viewport_bits[2]);
  const float viewport_height = std::bit_cast<float>(state.viewport_bits[3]);
  glViewport(GLint(std::lround(viewport_x)), GLint(std::lround(viewport_y)),
             GLsizei(std::max(1l, std::lround(viewport_width))),
             GLsizei(std::max(1l, std::lround(viewport_height))));
  glDepthRangef(std::bit_cast<float>(state.viewport_bits[4]),
                std::bit_cast<float>(state.viewport_bits[5]));
  if (state.scissor_enable) {
    glEnable(GL_SCISSOR_TEST);
    glScissor(state.scissor[0], state.scissor[1],
              std::max(0, state.scissor[2] - state.scissor[0]),
              std::max(0, state.scissor[3] - state.scissor[1]));
  } else {
    glDisable(GL_SCISSOR_TEST);
  }

  // Culling: rectangle lists and points are not culled.
  const NativeCullRasterState cull = DecodeNativeCullRasterState(state.cull_mode);
  const bool polygon = mode == GL_TRIANGLES || mode == GL_TRIANGLE_STRIP || mode == GL_TRIANGLE_FAN;
  if (polygon && cull.valid() && cull.cull_face != NativeCullFace::kNone) {
    glEnable(GL_CULL_FACE);
    glCullFace(cull.cull_face == NativeCullFace::kFront ? GL_FRONT : GL_BACK);
  } else {
    glDisable(GL_CULL_FACE);
  }
  // Rows kept: the guest's clockwise is GL's counter-clockwise.
  glFrontFace(cull.front_face_clockwise ? GL_CCW : GL_CW);

  // Depth.
  if (depth_target && state.depth_enable) {
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(CompareFunctionToGl(state.depth_function));
    glDepthMask(state.depth_write_enable ? GL_TRUE : GL_FALSE);
  } else {
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
  }
  if (depth_target && state.depth_bias_enable) {
    glEnable(GL_POLYGON_OFFSET_FILL);
    // Xenos' constant bias is in depth units: 2^24 units per unit depth for a 24-bit buffer.
    glPolygonOffset(std::bit_cast<float>(state.slope_scaled_depth_bias_bits),
                    std::bit_cast<float>(state.depth_bias_bits) * float(1 << 24));
  } else {
    glDisable(GL_POLYGON_OFFSET_FILL);
  }

  // Stencil: the first set for front faces, the ccw one for back faces when two-sided.
  if (stencil_target && state.stencil_enable) {
    glEnable(GL_STENCIL_TEST);
    glStencilFuncSeparate(GL_FRONT, CompareFunctionToGl(state.stencil_function),
                          GLint(state.stencil_reference), state.stencil_mask);
    glStencilOpSeparate(GL_FRONT, StencilOpToGl(state.stencil_fail),
                        StencilOpToGl(state.stencil_depth_fail), StencilOpToGl(state.stencil_pass));
    glStencilMaskSeparate(GL_FRONT, state.stencil_write_mask);
    if (state.two_sided_stencil) {
      glStencilFuncSeparate(GL_BACK, CompareFunctionToGl(state.ccw_stencil_function),
                            GLint(state.back_stencil_reference), state.back_stencil_mask);
      glStencilOpSeparate(GL_BACK, StencilOpToGl(state.ccw_stencil_fail),
                          StencilOpToGl(state.ccw_stencil_depth_fail),
                          StencilOpToGl(state.ccw_stencil_pass));
      glStencilMaskSeparate(GL_BACK, state.back_stencil_write_mask);
    } else {
      glStencilFuncSeparate(GL_BACK, CompareFunctionToGl(state.stencil_function),
                            GLint(state.stencil_reference), state.stencil_mask);
      glStencilOpSeparate(GL_BACK, StencilOpToGl(state.stencil_fail),
                          StencilOpToGl(state.stencil_depth_fail),
                          StencilOpToGl(state.stencil_pass));
      glStencilMaskSeparate(GL_BACK, state.stencil_write_mask);
    }
  } else {
    glDisable(GL_STENCIL_TEST);
    glStencilMask(0);
  }

  // Blending and colour writes, per target.
  glBlendColor(state.blend_constants[0], state.blend_constants[1], state.blend_constants[2],
               state.blend_constants[3]);
  for (uint32_t target = 0; target < kRenderTargetCount; ++target) {
    const uint32_t write = (color_mask & (1u << target))
                               ? NativeColorWriteMaskForTarget(state.color_write_mask, target)
                               : 0u;
    glColorMaski(target, (write & 1u) != 0, (write & 2u) != 0, (write & 4u) != 0,
                 (write & 8u) != 0);
    const uint32_t packed = state.blend_controls[target];
    if (write && IsNativeBlendControlEnabled(packed)) {
      const NativeBlendControlState blend = DecodeNativeBlendControl(packed);
      glEnablei(GL_BLEND, target);
      glBlendFuncSeparatei(target, BlendFactorToGl(blend.source_color),
                           BlendFactorToGl(blend.destination_color),
                           BlendFactorToGl(blend.source_alpha),
                           BlendFactorToGl(blend.destination_alpha));
      glBlendEquationSeparatei(target, BlendOpToGl(blend.color_operation),
                               BlendOpToGl(blend.alpha_operation));
    } else {
      glDisablei(GL_BLEND, target);
    }
  }
}

// ---------- packed depth views ----------

namespace {

// A full-screen triangle (no vertex inputs).
constexpr char kPackVertexShader[] = R"(#version 320 es
void main() {
  vec2 corner = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
  gl_Position = vec4(corner * 2.0 - 1.0, 0.0, 1.0);
}
)";

// packed_depth_alias_ps.glsl, split in two: GLES samples a depth-stencil texture's depth or its
// stencil, one at a time. Bytes: R the stencil, G B A the 24-bit depth (low to high).
constexpr char kPackDepthFragmentShader[] = R"(#version 320 es
precision highp float;
precision highp int;
precision highp sampler2D;
uniform sampler2D source_depth;
uniform uint float_depth;
layout(location = 0) out vec4 output_color;
// src/graphics/xenos.cpp Float32To20e4, truncating (graphics_system's packed alias).
uint depth20e4(float depth) {
  if (!(depth > 0.0)) return 0u;
  uint bits = floatBitsToUint(depth);
  if (bits >= 0x3FFFFFF8u) return 0xFFFFFFu;
  if (bits < 0x38800000u) {
    uint shift = min(113u - (bits >> 23u), 24u);
    bits = (0x800000u | (bits & 0x7FFFFFu)) >> shift;
  } else {
    bits += 0xC8000000u;
  }
  return (bits >> 3u) & 0xFFFFFFu;
}
void main() {
  float depth = texelFetch(source_depth, ivec2(gl_FragCoord.xy), 0).r;
  uint packed_depth = float_depth != 0u ? depth20e4(depth)
                                        : uint(roundEven(clamp(depth, 0.0, 1.0) * 16777215.0));
  uint packed = packed_depth << 8u;
  output_color = vec4(uvec4(packed, packed >> 8u, packed >> 16u, packed >> 24u) & 255u) / 255.0;
}
)";

constexpr char kPackStencilFragmentShader[] = R"(#version 320 es
precision highp float;
precision highp int;
precision highp usampler2D;
uniform usampler2D source_stencil;
layout(location = 0) out vec4 output_color;
void main() {
  uint stencil = texelFetch(source_stencil, ivec2(gl_FragCoord.xy), 0).r & 255u;
  output_color = vec4(float(stencil) / 255.0, 0.0, 0.0, 0.0);
}
)";

GLuint CompileProgram(const char* vertex_source, const char* fragment_source, const char* name) {
  const auto stage = [name](GLenum type, const char* source) -> GLuint {
    const GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
      char log[1024] = {};
      glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
      REXLOG_ERROR("gles: {} shader failed: {}", name, log);
      glDeleteShader(shader);
      return 0;
    }
    return shader;
  };
  const GLuint vertex = stage(GL_VERTEX_SHADER, vertex_source);
  const GLuint fragment = stage(GL_FRAGMENT_SHADER, fragment_source);
  GLuint program = 0;
  if (vertex && fragment) {
    program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glLinkProgram(program);
    GLint ok = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
      REXLOG_ERROR("gles: {} program did not link", name);
      glDeleteProgram(program);
      program = 0;
    }
  }
  if (vertex) glDeleteShader(vertex);
  if (fragment) glDeleteShader(fragment);
  return program;
}

}  // namespace

bool GlesRenderer::InitializePackPrograms() {
  if (pack_depth_program_ && pack_stencil_program_) return true;
  if (pack_programs_failed_) return false;
  pack_depth_program_ = CompileProgram(kPackVertexShader, kPackDepthFragmentShader, "depth pack");
  pack_stencil_program_ =
      CompileProgram(kPackVertexShader, kPackStencilFragmentShader, "stencil pack");
  if (!pack_depth_program_ || !pack_stencil_program_) {
    pack_programs_failed_ = true;
    return false;
  }
  glUseProgram(pack_depth_program_);
  glUniform1i(glGetUniformLocation(pack_depth_program_, "source_depth"), 0);
  pack_float_location_ = glGetUniformLocation(pack_depth_program_, "float_depth");
  glUseProgram(pack_stencil_program_);
  glUniform1i(glGetUniformLocation(pack_stencil_program_, "source_stencil"), 0);
  return true;
}

GlesRenderer::PackedDepthView* GlesRenderer::GetPackedDepthView(uint32_t source_handle) {
  const auto source_entry = resolved_textures_.find(source_handle);
  if (source_entry == resolved_textures_.end() || !source_entry->second.depth) return nullptr;
  const ResolvedTexture& source = source_entry->second;
  PackedDepthView& view = packed_depth_views_[source_handle];
  if (view.texture && view.serial == source.serial && view.width == source.width &&
      view.height == source.height) {
    return &view;
  }
  // Packed again: this pass sets GL state ApplyFixedState and the binding caches also set.
  InvalidateFixedState();
  if (!InitializePackPrograms()) return nullptr;
  if (!view.texture || view.width != source.width || view.height != source.height) {
    if (view.texture) glDeleteTextures(1, &view.texture);
    view = {};
    glGenTextures(1, &view.texture);
    glBindTexture(GL_TEXTURE_2D, view.texture);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, GLsizei(source.width), GLsizei(source.height));
    view.width = source.width;
    view.height = source.height;
  }
  // The caller's state, around the two passes.
  GLint previous_framebuffer = 0, previous_program = 0;
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_framebuffer);
  glGetIntegerv(GL_CURRENT_PROGRAM, &previous_program);
  const GLboolean discard = glIsEnabled(GL_RASTERIZER_DISCARD);

  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_framebuffer_);
  glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, view.texture, 0);
  const GLenum draw_buffer = GL_COLOR_ATTACHMENT0;
  glDrawBuffers(1, &draw_buffer);
  glViewport(0, 0, GLsizei(view.width), GLsizei(view.height));
  glDisable(GL_RASTERIZER_DISCARD);
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_STENCIL_TEST);
  glDisable(GL_CULL_FACE);
  glDisablei(GL_BLEND, 0);
  glActiveTexture(GL_TEXTURE0);
  glBindSampler(0, 0);
  glBindTexture(GL_TEXTURE_2D, source.texture);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  // Depth into G, B, A.
  glTexParameteri(GL_TEXTURE_2D, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_DEPTH_COMPONENT);
  glColorMaski(0, GL_FALSE, GL_TRUE, GL_TRUE, GL_TRUE);
  glUseProgram(pack_depth_program_);
  glUniform1ui(pack_float_location_, source.float_depth ? 1u : 0u);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  // The stencil into R.
  glTexParameteri(GL_TEXTURE_2D, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_STENCIL_INDEX);
  glColorMaski(0, GL_TRUE, GL_FALSE, GL_FALSE, GL_FALSE);
  glUseProgram(pack_stencil_program_);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  // The source is sampled as depth everywhere else.
  glTexParameteri(GL_TEXTURE_2D, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_DEPTH_COMPONENT);
  glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);

  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(previous_framebuffer));
  glUseProgram(GLuint(previous_program));
  if (discard) glEnable(GL_RASTERIZER_DISCARD);
  view.serial = source.serial;
  return &view;
}

// ---------- readback ----------

GlesRenderer::ReadbackStatus GlesRenderer::PlanReadback(uint32_t handle, const TextureInfo& info,
                                                        uint32_t level, ReadbackPlan& plan) {
  const auto found = resolved_textures_.find(handle);
  // Nothing the GPU wrote: nothing to copy.
  if (found == resolved_textures_.end()) return ReadbackStatus::kNothing;
  const ResolvedTexture& image = found->second;
  static std::atomic<uint32_t> reports{0};
  if (image.depth || level != 0) {
    GLES_LOG_LIMITED(reports, 16, "gles: readback of {:08X} (depth {}, level {}) not supported",
                     handle, image.depth, level);
    return ReadbackStatus::kUnsupported;
  }
  const FormatInfo* format_info = info.format_info();
  if (!format_info || format_info->block_width != 1 || format_info->block_height != 1) {
    return ReadbackStatus::kUnsupported;
  }
  const uint32_t bytes_per_block = format_info->bytes_per_block();
  // The host image's texels in the guest format's bytes (as the resolve's copy and the texture
  // capture's CopySwapBlock see them).
  const xenos::TextureFormat base = GetBaseFormat(info.format);
  ReadbackLayout layout;
  if (image.internal_format == GL_RGBA8 && bytes_per_block == 4) {
    layout = ReadbackLayout::kRgba8;
  } else if (image.internal_format == GL_RGB10_A2 && bytes_per_block == 4) {
    layout = ReadbackLayout::kRgb10A2;
  } else if (image.internal_format == GL_RGBA16F && bytes_per_block == 8) {
    layout = ReadbackLayout::kRgba16f;
  } else if (image.internal_format == GL_RG16F && bytes_per_block == 4) {
    layout = ReadbackLayout::kRg16f;
  } else if (image.internal_format == GL_R32F && bytes_per_block == 4) {
    layout = ReadbackLayout::kR32f;
  } else if (image.internal_format == GL_RG32F && bytes_per_block == 8) {
    layout = ReadbackLayout::kRg32f;
  } else {
    GLES_LOG_LIMITED(reports, 16,
                     "gles: readback of {:08X}: host format {:#x} for guest format {} not supported",
                     handle, image.internal_format, uint32_t(base));
    return ReadbackStatus::kUnsupported;
  }
  uint32_t width = 0, height = 0;
  info.GetMipSize(level, &width, &height);
  width = std::min(width, image.width);
  height = std::min(height, image.height);
  if (!width || !height) return ReadbackStatus::kUnsupported;
  plan = {image.texture, width, height, bytes_per_block, layout};
  return ReadbackStatus::kReady;
}

void GlesRenderer::ReadPixels(const ReadbackPlan& plan, void* pixels) {
  glBindFramebuffer(GL_READ_FRAMEBUFFER, read_framebuffer_);
  glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, plan.texture, 0);
  glReadBuffer(GL_COLOR_ATTACHMENT0);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  // Float targets: RGBA float is the read every GLES implementation takes (packed to the target's
  // own layout by WriteReadbackToGuest).
  const GLenum type = plan.layout == ReadbackLayout::kRgba8     ? GL_UNSIGNED_BYTE
                      : plan.layout == ReadbackLayout::kRgb10A2 ? GL_UNSIGNED_INT_2_10_10_10_REV
                                                                : GL_FLOAT;
  glReadPixels(0, 0, GLsizei(plan.width), GLsizei(plan.height), GL_RGBA, type, pixels);
  glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
}

bool GlesRenderer::ReadbackToGuest(uint32_t handle, const TextureInfo& info, uint32_t level) {
  ReadbackPlan plan;
  switch (PlanReadback(handle, info, level, plan)) {
    case ReadbackStatus::kNothing: return true;
    case ReadbackStatus::kUnsupported: return false;
    case ReadbackStatus::kReady: break;
  }
  // Tiny readbacks of it still pending hold older content: this one is the newest.
  std::erase_if(tiny_readbacks_, [&](TinyReadback& pending) {
    if (pending.handle != handle) return false;
    glDeleteSync(pending.fence);
    free_readback_buffers_.push_back(pending.buffer);
    return true;
  });
  // Read now (finishing everything before it): the title waits for the lock.
  std::vector<uint8_t> pixels(plan.ReadBytes());
  ReadPixels(plan, pixels.data());
  return WriteReadbackToGuest(handle, info, level, plan, pixels.data());
}

void GlesRenderer::StartTinyReadback(uint32_t handle, const TextureInfo& info) {
  constexpr size_t kBufferBytes = 16 * 16;  // 16 texels of RGBA float
  ReadbackPlan plan;
  if (PlanReadback(handle, info, 0, plan) != ReadbackStatus::kReady) return;
  if (plan.ReadBytes() > kBufferBytes) return;
  // Bounded: a title resolving faster than the GPU finishes waits for the oldest ones.
  if (tiny_readbacks_.size() >= 64) CompleteTinyReadbacks(true);
  GLuint buffer = 0;
  if (!free_readback_buffers_.empty()) {
    buffer = free_readback_buffers_.back();
    free_readback_buffers_.pop_back();
    glBindBuffer(GL_PIXEL_PACK_BUFFER, buffer);
  } else {
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, buffer);
    glBufferData(GL_PIXEL_PACK_BUFFER, GLsizeiptr(kBufferBytes), nullptr, GL_STREAM_READ);
  }
  // Into the buffer: queued on the GPU after the resolve, nothing waits here.
  ReadPixels(plan, nullptr);
  glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
  TinyReadback pending;
  pending.handle = handle;
  pending.info = info;
  pending.frame = frame_;
  pending.plan = plan;
  pending.buffer = buffer;
  pending.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
  tiny_readbacks_.push_back(pending);
}

void GlesRenderer::CompleteTinyReadbacks(bool wait) {
  size_t done = 0;
  for (; done < tiny_readbacks_.size(); ++done) {
    TinyReadback& pending = tiny_readbacks_[done];
    if (!wait) {
      if (pending.frame >= frame_) break;  // this frame's: from the next one on
      if (glClientWaitSync(pending.fence, 0, 0) == GL_TIMEOUT_EXPIRED) {
        // In order: a later one waits for this one. Still running 3 frames on: waited for.
        if (frame_ - pending.frame < 3) break;
        const auto start = std::chrono::steady_clock::now();
        glClientWaitSync(pending.fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
        fence_wait_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now() - start)
                                       .count());
      }
    } else {
      const auto start = std::chrono::steady_clock::now();
      glClientWaitSync(pending.fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
      fence_wait_ns_ += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now() - start)
                                     .count());
    }
    glDeleteSync(pending.fence);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pending.buffer);
    if (const void* pixels = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0,
                                              GLsizeiptr(pending.plan.ReadBytes()), GL_MAP_READ_BIT)) {
      if (WriteReadbackToGuest(pending.handle, pending.info, 0, pending.plan,
                               static_cast<const uint8_t*>(pixels))) {
        ++tiny_readbacks_done_;
      }
      glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    free_readback_buffers_.push_back(pending.buffer);
  }
  tiny_readbacks_.erase(tiny_readbacks_.begin(), tiny_readbacks_.begin() + ptrdiff_t(done));
}

bool GlesRenderer::WriteReadbackToGuest(uint32_t handle, const TextureInfo& info, uint32_t level,
                                        const ReadbackPlan& plan, const uint8_t* pixels) {
  const uint32_t width = plan.width, height = plan.height;
  const uint32_t bytes_per_block = plan.bytes_per_block;
  const ReadbackLayout layout = plan.layout;
  // RGBA8 and RGB10A2 come back in the guest's 4 bytes per texel already.
  const uint8_t* host = pixels;
  std::vector<uint8_t> packed;
  if (layout != ReadbackLayout::kRgba8 && layout != ReadbackLayout::kRgb10A2) {
    // RGBA float, packed to the target's own layout here.
    packed.resize(size_t(width) * height * bytes_per_block);
    const auto half = [](float value) {
      // IEEE half from float, round to nearest even (normals, denormals, inf/NaN).
      const uint32_t bits = std::bit_cast<uint32_t>(value);
      const uint32_t sign = (bits >> 16) & 0x8000u;
      const int32_t exponent = int32_t((bits >> 23) & 0xFF) - 127 + 15;
      uint32_t mantissa = bits & 0x7FFFFFu;
      if (((bits >> 23) & 0xFF) == 0xFF) return uint16_t(sign | 0x7C00u | (mantissa ? 0x200u : 0));
      if (exponent >= 31) return uint16_t(sign | 0x7C00u);
      if (exponent <= 0) {
        if (exponent < -10) return uint16_t(sign);
        mantissa |= 0x800000u;
        const uint32_t shift = uint32_t(14 - exponent);
        uint32_t value16 = mantissa >> shift;
        const uint32_t rest = mantissa & ((1u << shift) - 1);
        const uint32_t halfway = 1u << (shift - 1);
        if (rest > halfway || (rest == halfway && (value16 & 1u))) ++value16;
        return uint16_t(sign | value16);
      }
      uint32_t value16 = (uint32_t(exponent) << 10) | (mantissa >> 13);
      const uint32_t rest = mantissa & 0x1FFFu;
      if (rest > 0x1000u || (rest == 0x1000u && (value16 & 1u))) ++value16;
      return uint16_t(sign | value16);
    };
    for (size_t i = 0; i < size_t(width) * height; ++i) {
      float texel[4];
      std::memcpy(texel, pixels + i * 16, sizeof(texel));
      uint8_t* out = &packed[i * bytes_per_block];
      if (layout == ReadbackLayout::kR32f) {
        std::memcpy(out, &texel[0], 4);
      } else if (layout == ReadbackLayout::kRg32f) {
        std::memcpy(out, &texel[0], 8);
      } else {
        const uint32_t components = layout == ReadbackLayout::kRgba16f ? 4 : 2;
        for (uint32_t c = 0; c < components; ++c) {
          const uint16_t value = half(texel[c]);
          std::memcpy(out + c * 2, &value, 2);
        }
      }
    }
    host = packed.data();
  }

  // Into guest memory: where the level is stored, tiled or linear, endian-swapped. Level 0 as
  // graphics_system.cpp CompleteTinyResolveReadbacks places it (GetMipLocation with the packed
  // tail, the extent's block pitch); other levels through LocateGuestMip.
  uint32_t guest_address = 0, packed_x = 0, packed_y = 0, pitch_h = 0;
  if (level == 0) {
    guest_address = info.GetMipLocation(0, &packed_x, &packed_y, true);
    pitch_h = info.GetMipExtent(0, true).block_pitch_h;
  } else {
    const GlesMipPlacement placement = LocateGuestMip(info, level);
    guest_address = placement.address;
    packed_x = placement.packed_x;
    packed_y = placement.packed_y;
    pitch_h = placement.pitch_h;
  }
  uint8_t* guest = guest_address ? memory_->TranslatePhysical<uint8_t*>(guest_address) : nullptr;
  if (!guest || !rex::is_pow2(bytes_per_block)) return false;
  const uint32_t bytes_per_block_log2 = rex::log2_floor(bytes_per_block);
  for (uint32_t y = 0; y < height; ++y) {
    for (uint32_t x = 0; x < width; ++x) {
      const uint32_t guest_x = packed_x + x;
      const uint32_t guest_y = packed_y + y;
      const int32_t offset =
          info.is_tiled ? texture_util::GetTiledOffset2D(int32_t(guest_x), int32_t(guest_y),
                                                         pitch_h, bytes_per_block_log2)
                        : int32_t((guest_y * pitch_h + guest_x) * bytes_per_block);
      if (offset < 0) return false;
      texture_conversion::CopySwapBlock(info.endianness, guest + uint32_t(offset),
                                        &host[(size_t(y) * width + x) * bytes_per_block],
                                        bytes_per_block);
      if (Dumping() && x == 0 && y == 0) {
        std::string bytes;
        for (uint32_t i = 0; i < bytes_per_block; ++i) {
          bytes += fmt::format("{:02X}", guest[uint32_t(offset) + i]);
        }
        CaptureEvent(fmt::format(
            "{{\"event\":\"readback\",\"frame\":{},\"handle\":\"{:08X}\",\"address\":\"{:08X}\","
            "\"offset\":{},\"format\":{},\"tiled\":{},\"endian\":{},\"guest_bytes\":\"{}\","
            "\"w\":{},\"h\":{}}}",
            frame_, handle, guest_address, offset, uint32_t(info.format), info.is_tiled,
            uint32_t(info.endianness), bytes, width, height));
      }
    }
  }
  return true;
}

// ---------- memory export ----------

void GlesRenderer::FlushExports() {
  if (!exports_pending_) return;
  // The shaders' writes before later shader reads, vertex fetches and buffer updates.
  glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT |
                  GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT);
  exports_pending_ = false;
}

void GlesRenderer::PublishRegionRanges() {
  if (!memexport_ranges_) return;
  std::vector<std::pair<uint32_t, uint32_t>> ranges;
  ranges.reserve(regions_.size());
  for (const MemExportRegion& region : regions_) {
    ranges.emplace_back(region.guest_base, region.guest_base + region.bytes);
  }
  memexport_ranges_->Publish(std::move(ranges));
}

uint32_t GlesRenderer::AllocateRegion(uint32_t bytes) {
  const uint64_t size = (uint64_t(bytes) + 255) & ~uint64_t(255);
  const uint64_t area_begin = GlesStreamBuffer::kReservedBytes;
  const uint64_t area_end = area_begin + heap_.persistent_size();
  std::vector<std::pair<uint64_t, uint64_t>> used;
  used.reserve(regions_.size());
  for (const MemExportRegion& region : regions_) {
    used.emplace_back(region.offset, (uint64_t(region.bytes) + 255) & ~uint64_t(255));
  }
  std::sort(used.begin(), used.end());
  // First fit between the regions.
  uint64_t at = area_begin;
  for (const auto& [offset, length] : used) {
    if (offset >= at + size) break;
    at = std::max(at, offset + length);
  }
  return at + size <= area_end ? uint32_t(at) : 0u;
}

void GlesRenderer::DiscoverMemExportRegions(const std::vector<uint8_t>& vertex_constants,
                                            uint64_t hash) {
  // A stream constant (Xenos memexport address): x the base in dwords with bits 30-31 = 01, y 2^23
  // (+ index), z the format (exponent 0x96, format in bits 8-13), w 2^23 + the element count. The
  // captured constants are host-order already.
  struct Range {
    uint64_t begin, end;
    uint32_t format;
  };
  std::vector<Range> ranges;
  const size_t count = std::min<size_t>(vertex_constants.size() / 16, 256);
  for (size_t c = 0; c < count; ++c) {
    uint32_t v[4];
    std::memcpy(v, vertex_constants.data() + c * 16, sizeof(v));
    if ((v[0] >> 30) != 1u || (v[1] >> 23) != 0x96u || (v[2] >> 23) != 0x96u ||
        (v[3] >> 23) != 0x96u) {
      continue;
    }
    const uint32_t base = (v[0] << 2) & 0x1FFFFFFFu;
    const uint32_t format = (v[2] >> 8) & 0x3Fu;
    const uint32_t element_bytes =
        (format == 26u || format == 32u || format == 37u) ? 8u : format == 38u ? 16u : 4u;
    const uint64_t bytes = uint64_t(v[3] & 0x7FFFFFu) * element_bytes;
    if (!base || !bytes || bytes > (64u << 20)) continue;
    ranges.push_back({base, base + bytes, format});
  }
  if (ranges.empty()) {
    static std::atomic<uint32_t> reports{0};
    GLES_LOG_LIMITED(reports, 4, "gles-memexport: vs={:016X} has no stream constant", hash);
    return;
  }
  std::sort(ranges.begin(), ranges.end(),
            [](const Range& a, const Range& b) { return a.begin < b.begin; });
  std::vector<Range> merged;
  for (const Range& range : ranges) {
    if (!merged.empty() && range.begin <= merged.back().end) {
      merged.back().end = std::max(merged.back().end, range.end);
    } else {
      merged.push_back(range);
    }
  }
  bool changed = false;
  for (const Range& range : merged) {
    bool known = false, overlap = false;
    for (MemExportRegion& region : regions_) {
      const uint64_t region_end = uint64_t(region.guest_base) + region.bytes;
      if (range.begin >= region.guest_base && range.end <= region_end) {
        region.last_used_frame = frame_;
        known = true;
        break;
      }
      if (range.begin < region_end && range.end > region.guest_base) overlap = true;
    }
    if (known) continue;
    // A range overlapping regions grows into one region covering them all.
    uint64_t merged_begin = range.begin, merged_end = range.end;
    if (overlap) {
      for (const MemExportRegion& region : regions_) {
        const uint64_t region_end = uint64_t(region.guest_base) + region.bytes;
        if (merged_begin < region_end && merged_end > region.guest_base) {
          merged_begin = std::min<uint64_t>(merged_begin, region.guest_base);
          merged_end = std::max(merged_end, region_end);
        }
      }
    }
    const uint32_t base = uint32_t(merged_begin);
    const uint32_t bytes = uint32_t(merged_end - merged_begin);
    const uint8_t* source = memory_->TranslatePhysical<const uint8_t*>(base);
    const uint32_t offset = source && (overlap || regions_.size() < 32) ? AllocateRegion(bytes) : 0;
    if (!offset) {
      static std::atomic<uint32_t> reports{0};
      GLES_LOG_LIMITED(reports, 8, "gles-memexport: range {:08X}+{:X} not kept ({} regions)",
                       base, bytes, regions_.size());
      continue;
    }
    FlushExports();
    MemExportRegion region;
    region.guest_base = base;
    region.bytes = bytes;
    region.offset = offset;
    region.shadow.assign(source, source + bytes);
    region.last_used_frame = frame_;
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, heap_.buffer());
    glBufferSubData(GL_SHADER_STORAGE_BUFFER, GLintptr(offset), GLsizeiptr(bytes), source);
    uint32_t merged_regions = 0;
    if (overlap) {
      // What the shaders wrote into the old regions moves into the new one.
      glBindBuffer(GL_COPY_READ_BUFFER, heap_.buffer());
      glBindBuffer(GL_COPY_WRITE_BUFFER, heap_.buffer());
      for (auto it = regions_.begin(); it != regions_.end();) {
        if (it->guest_base >= base && uint64_t(it->guest_base) + it->bytes <= merged_end) {
          const uint32_t at = it->guest_base - base;
          glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, GLintptr(it->offset),
                              GLintptr(offset + at), GLsizeiptr(it->bytes));
          std::memcpy(region.shadow.data() + at, it->shadow.data(), it->bytes);
          it = regions_.erase(it);
          ++merged_regions;
        } else {
          ++it;
        }
      }
    }
    REXLOG_INFO("gles-memexport: region {:08X}+{:X} (format {}) for vs={:016X}, {} regions{}",
                base, bytes, range.format, hash, regions_.size() + 1,
                merged_regions ? fmt::format(", {} merged in", merged_regions) : std::string());
    regions_.push_back(std::move(region));
    changed = true;
  }
  if (changed) PublishRegionRanges();
}

bool GlesRenderer::RedirectToRegion(uint32_t address, uint32_t size, uint32_t& offset) {
  address &= 0x1FFFFFFFu;
  for (MemExportRegion& region : regions_) {
    if (address >= region.guest_base &&
        uint64_t(address - region.guest_base) + size <= region.bytes) {
      offset = region.offset + (address - region.guest_base);
      region.last_used_frame = frame_;
      return true;
    }
  }
  return false;
}

void GlesRenderer::SyncMemExportRegions() {
  if (regions_.empty()) return;
  const size_t before = regions_.size();
  std::erase_if(regions_, [this](const MemExportRegion& region) {
    if (frame_ - region.last_used_frame <= 600) return false;
    REXLOG_INFO("gles-memexport: released region {:08X}+{:X}", region.guest_base, region.bytes);
    return true;
  });
  if (regions_.size() != before) PublishRegionRanges();
  // The shaders' writes never reach guest memory, so a change there is the CPU's: only the
  // dwords it changed go to the region (the rest may hold the shaders' writes).
  glBindBuffer(GL_SHADER_STORAGE_BUFFER, heap_.buffer());
  uint64_t copied = 0;
  for (MemExportRegion& region : regions_) {
    const uint8_t* source = memory_->TranslatePhysical<const uint8_t*>(region.guest_base);
    if (!source) continue;
    constexpr uint32_t kChunk = 256;
    for (uint32_t chunk = 0; chunk < region.bytes; chunk += kChunk) {
      const uint32_t length = std::min(kChunk, region.bytes - chunk);
      uint8_t* shadow = region.shadow.data() + chunk;
      if (!std::memcmp(source + chunk, shadow, length)) continue;
      uint8_t now[kChunk];
      std::memcpy(now, source + chunk, length);
      for (uint32_t word = 0; word < length;) {
        const uint32_t word_bytes = std::min(4u, length - word);
        if (!std::memcmp(now + word, shadow + word, word_bytes)) {
          word += word_bytes;
          continue;
        }
        uint32_t end = word + word_bytes;
        while (end < length && std::memcmp(now + end, shadow + end, std::min(4u, length - end))) {
          end += std::min(4u, length - end);
        }
        FlushExports();
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, GLintptr(region.offset + chunk + word),
                        GLsizeiptr(end - word), now + word);
        copied += end - word;
        word = end;
      }
      std::memcpy(shadow, now, length);
    }
  }
  static std::atomic<uint32_t> reports{0};
  if (copied && reports.fetch_add(1, std::memory_order_relaxed) < 16) {
    REXLOG_INFO("gles-memexport: frame {} CPU writes {} bytes to {} regions", frame_, copied,
                regions_.size());
  }
}

// ---------- draws ----------

void GlesRenderer::Draw(const GlesDrawPacket& packet) {
  if (Dumping()) {
    capture_textures_.clear();
    CaptureTrackPass(packet.render_targets, packet.depth_stencil);
  }
  static std::atomic<uint32_t> skip_reports{0};
  const auto skip = [&](const char* reason) {
    ++skipped_draws_;
    ++skip_reasons_[reason];
    GLES_LOG_LIMITED(skip_reports, 48, "gles: draw skipped ({}) vs={:016X} ps={:016X} type={}", reason,
               packet.vertex_shader_hash, packet.pixel_shader_hash, packet.primitive_type);
    if (Dumping()) CaptureDraw(packet, nullptr, reason);
  };
  GLenum mode = PrimitiveMode(packet.primitive_type);
  if (mode == kNoPrimitiveMode) return skip("primitive type");
  if (packet.fixed.polygon_mode == uint32_t(NativePolygonMode::kInvalid)) return skip("polygon");
  if (packet.primitive_type == 8 && packet.type == CommandType::kDrawIndexedPrimitive) {
    return skip("indexed rectangle list");
  }

  // Specialization (graphics_system.cpp): the alpha test of a capable pixel shader, point sprites,
  // clip planes through the pixel shader (no hardware clip distances here).
  uint32_t spec = 0;
  const bool alpha_test = packet.fixed.alpha_test_enable && packet.fixed.alpha_function != 7;
  if (packet.pixel_shader_hash && alpha_test &&
      (packet.pixel_spec_mask & kSpecAlphaTestCapability) == kSpecAlphaTestCapability) {
    spec |= kSpecAlphaTest | ((packet.fixed.alpha_function & 7u) << 8);
  }
  if (mode == GL_POINTS) spec |= kSpecPointSprite;
  if (packet.fixed.user_clip_plane_enable_mask) spec |= kSpecClipEmulation;
  // The water: N in bits 16-20 (XenosRecomp's XcTessellatedPatchInputs), the plain vertex order
  // (no dense indices, no patch records).
  if (const uint32_t segments = TessellationSegments(packet.primitive_type)) {
    spec |= kSpecTessellation | (segments << 16);
  }
  // Memory export needs storage writes in vertex shaders (none on Mali): not even compiled there.
  if ((packet.vertex_spec_mask & kSpecMemExport) && context_.limits().max_vertex_storage_blocks < 2) {
    return skip("no vertex storage writes");
  }
  GlesSpecialization specialization;
  specialization.values = {{0u, spec}};
  bool program_pending = false;
  const size_t programs_before = shaders_.program_count();
  const GlesProgram* program =
      shaders_.GetProgram(packet.vertex_shader_hash, specialization, packet.pixel_shader_hash,
                          specialization, &program_pending);
  // Programs finished in there were made current (glUseProgram) to set their units.
  if (shaders_.program_count() != programs_before) bound_program_ = kUnknownBinding;
  // Still being linked (the compiler thread): left out until it is, as the Vulkan renderer does
  // while a pipeline compiles. Not counted in the 48 logged skips.
  if (!program && program_pending) {
    ++skipped_draws_;
    ++skip_reasons_["program compiling"];
    return;
  }
  if (!program) return skip("program");

  // Memory export (the GPU particle update): the vertex shader writes the heap's regions, which
  // needs a second storage block in vertex shaders.
  const bool memory_export = (packet.vertex_spec_mask & kSpecMemExport) != 0;
  if (memory_export) {
    if (context_.limits().max_vertex_storage_blocks < 2) return skip("no vertex storage writes");
    if (packet.vertex_constants) {
      DiscoverMemExportRegions(*packet.vertex_constants, packet.vertex_shader_hash);
    }
  }
  // Earlier exports before this draw reads the regions.
  FlushExports();
  // Packed depth views this draw samples, packed now (their passes change the GL state, which the
  // draw sets after).
  for (const GlesTextureBinding& binding : packet.textures) {
    if (binding.packed_depth_source) GetPackedDepthView(binding.packed_depth_source);
  }

  uint32_t width = 0, height = 0, color_mask = 0;
  bool rasterize = true;
  draw_samples_ = 1;
  if (!BindTargets(packet.render_targets, packet.depth_stencil, width, height, color_mask,
                   &draw_samples_)) {
    if (!memory_export) return skip("targets");
    // An export with nothing to draw into: the vertex shader runs, nothing is rasterized.
    if (!empty_framebuffer_) {
      glGenFramebuffers(1, &empty_framebuffer_);
      glBindFramebuffer(GL_DRAW_FRAMEBUFFER, empty_framebuffer_);
      glFramebufferParameteri(GL_DRAW_FRAMEBUFFER, GL_FRAMEBUFFER_DEFAULT_WIDTH, 16);
      glFramebufferParameteri(GL_DRAW_FRAMEBUFFER, GL_FRAMEBUFFER_DEFAULT_HEIGHT, 16);
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, empty_framebuffer_);
    width = height = 16;
    rasterize = false;
  }
  if (rasterize) {
    glDisable(GL_RASTERIZER_DISCARD);
  } else {
    glEnable(GL_RASTERIZER_DISCARD);
  }
  // Rasterizer discard also drops clears and blits: off again however this draw ends.
  struct DiscardOff {
    bool active;
    ~DiscardOff() {
      if (active) glDisable(GL_RASTERIZER_DISCARD);
    }
  } discard_off{!rasterize};
  const bool depth_target = rasterize && GetSurface(packet.depth_stencil, true) != nullptr;
  // GPU timing: draws into one framebuffer, one section.
  if (const uint64_t pass_key =
          (uint64_t(1) << 40) | (rasterize ? bound_draw_framebuffer_ : empty_framebuffer_);
      GpuSectionNeeded(pass_key)) {
    std::string label = fmt::format("draws {}x{}", width, height);
    for (uint32_t i = 0; i < kRenderTargetCount; ++i) {
      if (color_mask & (1u << i)) {
        label += fmt::format(" rt{}:{:05X}/f{}", i, packet.render_targets[i].address & 0xFFFFFu,
                             (packet.render_targets[i].address >> 16) & 0xFu);
      }
    }
    if (depth_target) label += " +depth";
    if (!rasterize) label = "memexport (no target)";
    GpuSectionStart(pass_key, std::move(label));
  }

  uint32_t vertex_offset = 0, pixel_offset = 0, shared_offset = 0;
  const uint64_t heap_generation = heap_.generation();
  bool constants_written =
      WriteConstants(packet, width, height, vertex_offset, pixel_offset, shared_offset);
  if (constants_written && heap_.generation() != heap_generation) {
    // The ring moved on while this draw's data went in: all of it again, in one segment.
    constants_written =
        WriteConstants(packet, width, height, vertex_offset, pixel_offset, shared_offset);
  }
  if (!constants_written) return skip("heap full");
  const PushConstants push{vertex_offset, pixel_offset, shared_offset, 0};
  const size_t alignment = size_t(context_.limits().uniform_buffer_alignment);
  size_t color_output_offset = 0;
  auto write_color_output = [&]() -> bool {
    if (!program->has_color_output) return true;
    if (color_output_generation_ != uniforms_.generation()) {
      color_output_offsets_.clear();
      color_output_generation_ = uniforms_.generation();
    }
    uint32_t key_words[xnative::kNativeColorOutputTargetCount + 1]{};
    for (uint32_t i = 0; i < xnative::kNativeColorOutputTargetCount; ++i) {
      key_words[i] = (color_mask & (1u << i)) ? packet.render_targets[i].address : 0u;
    }
    key_words[xnative::kNativeColorOutputTargetCount] = color_mask;
    const uint64_t co_key = Hash(key_words, sizeof(key_words));
    if (const auto found = color_output_offsets_.find(co_key);
        found != color_output_offsets_.end()) {
      color_output_offset = found->second;
      return true;
    }
    std::array<xnative::NativeColorOutputParameters, xnative::kNativeColorOutputTargetCount>
        color_output{};
    for (uint32_t i = 0; i < xnative::kNativeColorOutputTargetCount; ++i) {
      color_output[i] =
          xnative::NativeColorOutput(key_words[i], (color_mask & (1u << i)) != 0);
    }
    const size_t written = uniforms_.Write(color_output.data(), sizeof(color_output), alignment);
    if (written == SIZE_MAX) return false;
    if (color_output_generation_ != uniforms_.generation()) {
      color_output_offsets_.clear();
      color_output_generation_ = uniforms_.generation();
    }
    color_output_offsets_.emplace(co_key, uint32_t(written));
    color_output_offset = written;
    return true;
  };
  if (!write_color_output()) return skip("uniforms full");
  const uint64_t ubo_generation = uniforms_.generation();
  // The same push constants as the last draw, in the same segment: its copy.
  const std::array<uint32_t, 4> push_words{push.vertex_constants, push.pixel_constants,
                                           push.shared_constants, push.padding};
  size_t push_offset;
  if (last_push_offset_ != SIZE_MAX && last_push_generation_ == ubo_generation &&
      last_push_ == push_words) {
    push_offset = last_push_offset_;
  } else {
    push_offset = uniforms_.Write(&push, sizeof(push), alignment);
    if (push_offset == SIZE_MAX) return skip("uniforms full");
    last_push_ = push_words;
    last_push_offset_ = push_offset;
    last_push_generation_ = uniforms_.generation();
  }
  if (program->has_color_output && uniforms_.generation() != ubo_generation) {
    if (!write_color_output()) return skip("uniforms full");
  }

  // Vertices of a DrawPrimitiveUp (and expanded rectangle lists, from either UP or stream 0):
  // converted into the stream ring.
  size_t up_offset = SIZE_MAX;
  uint32_t up_stride = packet.up_stride;
  uint32_t vertex_count = packet.vertex_count;
  const auto expand_rectangles = [](const std::vector<uint8_t>& converted,
                                    const std::vector<VertexElement>& declaration,
                                    uint32_t count, uint32_t stride,
                                    uint32_t& out_vertex_count) -> std::vector<uint8_t> {
    const uint32_t rectangles = std::min<uint32_t>(count, uint32_t(converted.size() / stride)) / 3;
    const VertexElement* position_element = nullptr;
    for (const VertexElement& element : declaration) {
      if (element.stream == 0 && VertexUsageLocation(element.usage, element.usage_index) == 0 &&
          (element.type == 0x2C23A5 || element.type == 0x2A23B9 || element.type == 0x1A23A6) &&
          element.offset + 8 <= stride) {
        position_element = &element;
        break;
      }
    }
    std::vector<uint8_t> expanded(size_t(rectangles) * 6 * stride);
    std::vector<uint8_t> fourth(stride);
    for (uint32_t r = 0; r < rectangles; ++r) {
      const uint8_t* raw[3] = {&converted[size_t(r * 3) * stride],
                               &converted[size_t(r * 3 + 1) * stride],
                               &converted[size_t(r * 3 + 2) * stride]};
      // The corner opposite the longest edge is the right-angle corner (graphics_system.cpp).
      uint32_t first_corner = 0;
      if (position_element) {
        float pos[3][2]{};
        for (uint32_t v = 0; v < 3; ++v) {
          std::memcpy(&pos[v][0], raw[v] + position_element->offset, 4);
          std::memcpy(&pos[v][1], raw[v] + position_element->offset + 4, 4);
        }
        float longest = -1.0f;
        for (uint32_t c = 0; c < 3; ++c) {
          const float dx = pos[(c + 2) % 3][0] - pos[(c + 1) % 3][0];
          const float dy = pos[(c + 2) % 3][1] - pos[(c + 1) % 3][1];
          const float len = dx * dx + dy * dy;
          if (len > longest) {
            longest = len;
            first_corner = c;
          }
        }
      }
      const uint8_t* corners[3] = {raw[first_corner], raw[(first_corner + 1) % 3],
                                   raw[(first_corner + 2) % 3]};
      std::memcpy(fourth.data(), corners[2], stride);
      for (const VertexElement& element : declaration) {
        uint32_t floats = 0;
        switch (element.type) {
          case 0x2C83A4: floats = 1; break;
          case 0x2C23A5: floats = 2; break;
          case 0x2A23B9: floats = 3; break;
          case 0x1A23A6: floats = 4; break;
        }
        if (element.stream || !floats || element.offset + floats * 4 > stride) continue;
        for (uint32_t c = 0; c < floats; ++c) {
          float v0, v1, v2;
          std::memcpy(&v0, corners[0] + element.offset + c * 4, 4);
          std::memcpy(&v1, corners[1] + element.offset + c * 4, 4);
          std::memcpy(&v2, corners[2] + element.offset + c * 4, 4);
          const float v3 = v1 + v2 - v0;
          std::memcpy(fourth.data() + element.offset + c * 4, &v3, 4);
        }
      }
      uint8_t* out = &expanded[size_t(r) * 6 * stride];
      const uint8_t* order[6] = {corners[0], corners[1], corners[2],
                                 corners[1], fourth.data(), corners[2]};
      for (uint32_t v = 0; v < 6; ++v) std::memcpy(out + size_t(v) * stride, order[v], stride);
    }
    out_vertex_count = rectangles * 6;
    return expanded;
  };
  if (packet.type == CommandType::kDrawPrimitiveUp) {
    if (!packet.declaration || packet.up_payload.empty() || !packet.up_stride) {
      return skip("up payload");
    }
    std::vector<uint8_t> converted(packet.up_payload.size());
    CopyGuestWordsToHost(converted.data(), packet.up_payload.data(), converted.size());
    ConvertVertexElements(converted.data(), packet.up_payload.data(), converted.size(),
                          *packet.declaration, 0, 0, packet.up_stride, *program);
    if (packet.primitive_type == 8) {
      converted =
          expand_rectangles(converted, *packet.declaration, packet.vertex_count, packet.up_stride,
                            vertex_count);
    }
    up_offset = vertices_.Write(converted.data(), converted.size(), 16);
    if (up_offset == SIZE_MAX) return skip("vertex ring full");
  } else if (packet.primitive_type == 8 && packet.type == CommandType::kDrawPrimitive) {
    const GlesStreamBinding& stream0 = packet.streams[0];
    if (!packet.declaration || !stream0.buffer || !stream0.stride || packet.vertex_count < 3) {
      return skip("rectangle list buffer");
    }
    const size_t slice_start = size_t(stream0.offset) + size_t(packet.start_vertex) * stream0.stride;
    if (slice_start >= stream0.buffer->payload.size()) {
      return skip("rectangle list bounds");
    }
    const size_t available = stream0.buffer->payload.size() - slice_start;
    const size_t slice_bytes =
        std::min(available, size_t(packet.vertex_count) * stream0.stride);
    std::vector<uint8_t> converted(slice_bytes);
    const uint8_t* source = stream0.buffer->payload.data() + slice_start;
    CopyGuestWordsToHost(converted.data(), source, slice_bytes);
    ConvertVertexElements(converted.data(), source, slice_bytes, *packet.declaration, 0, 0,
                          stream0.stride, *program);
    converted = expand_rectangles(converted, *packet.declaration, packet.vertex_count,
                                  stream0.stride, vertex_count);
    if (!vertex_count) return skip("rectangle list empty");
    up_stride = stream0.stride;
    up_offset = vertices_.Write(converted.data(), converted.size(), 16);
    if (up_offset == SIZE_MAX) return skip("vertex ring full");
  }

  UseProgramCached(program->program);
  BindUboCached(kPushConstantsBinding, uniforms_.buffer(), GLintptr(push_offset),
                sizeof(PushConstants));
  // The banks and the shared block, where WriteConstants put them in the heap (a draw without a
  // bank reads the heap's start: its zero bytes, then whatever follows).
  BindUboCached(kVertexConstantsBinding, heap_.buffer(), GLintptr(vertex_offset),
                GLsizeiptr(kVertexConstantsSize));
  BindUboCached(kPixelConstantsBinding, heap_.buffer(), GLintptr(pixel_offset),
                GLsizeiptr(kPixelConstantsSize));
  BindUboCached(kSharedConstantsBinding, heap_.buffer(), GLintptr(shared_offset),
                GLsizeiptr(sizeof(SharedConstants)));
  // The vertex fetch table as XenosRecomp's XcFetchTableBlock (read only when the shared block
  // names a table: without one, the heap's start).
  BindUboCached(kFetchTableBinding, heap_.buffer(), GLintptr(fetch_table_offset_),
                GLsizeiptr(kFetchTableBytes));
  if (program->has_color_output) {
    BindUboCached(
        kColorOutputBinding, uniforms_.buffer(), GLintptr(color_output_offset),
        sizeof(xnative::NativeColorOutputParameters) * xnative::kNativeColorOutputTargetCount);
  }
  BindTextures(packet, *program);
  if (program->heap_texel_unit >= 0) {
    BindTextureCached(GLuint(program->heap_texel_unit), GL_TEXTURE_BUFFER, heap_texels_);
  }
  BindVertexInputs(packet, *program, up_offset, up_stride);
  ApplyFixedState(packet.fixed, color_mask, depth_target, depth_target,
                  packet.primitive_type == 8 ? GL_POINTS : mode);  // rectangles: never culled
  // The guest's sample mask (PA_SC_AA_MASK), when the same for the quad's four pixels, in the host's
  // sample order (graphics_system.cpp SelectNativeSampleMask); off again however the draw ends,
  // so the renderer's own passes are not masked.
  const NativeSampleMaskSelection sample_mask =
      SelectNativeSampleMask(packet.fixed.sample_mask, draw_samples_);
  const bool masked = sample_mask.representable &&
                      sample_mask.host_mask != NativeActiveSampleBits(draw_samples_);
  struct SampleMaskOff {
    bool active;
    ~SampleMaskOff() {
      if (active) glDisable(GL_SAMPLE_MASK);
    }
  } sample_mask_off{masked};
  if (masked) {
    glEnable(GL_SAMPLE_MASK);
    glSampleMaski(0, sample_mask.host_mask);
  }

  // EDRAM color-to-depth/stencil restore (Halo 4 restores D24FS8 into EDRAM tile 0 by drawing a
  // packed_depth_source k_8_8_8_8 view into color surfaces 709E6800 / 709E6490 / 400DA200).
  // Intercept BEFORE rasterizing into the shared (tile 0, RGBA8) color surface so raw packed
  // depth bytes never overwrite color targets (or the front buffer) sharing that EDRAM placement.
  const bool draw_writes_depth_or_stencil =
      depth_target && ((packet.fixed.depth_enable && packet.fixed.depth_write_enable) ||
                       (packet.fixed.stencil_enable &&
                        (packet.fixed.stencil_write_mask ||
                         (packet.fixed.two_sided_stencil && packet.fixed.back_stencil_write_mask))));
  bool edram_depth_restored = false;
  if (rasterize && (color_mask & 1u) != 0 && (packet.fixed.color_write_mask & 0xFFF0u) == 0u &&
      !draw_writes_depth_or_stencil) {
    const SurfaceDescriptor& rt0 = packet.render_targets[0];
    const uint32_t rt0_edram_format = (rt0.address >> 16) & 0xFu;
    const uint32_t rt0_cwm = packet.fixed.color_write_mask & 0xFu;
    if (rt0_cwm && rt0_edram_format == 0u) {
      uint32_t packed_src_handle = 0;
      for (const GlesTextureBinding& binding : packet.textures) {
        if (binding.packed_depth_source) {
          packed_src_handle = binding.packed_depth_source;
          break;
        }
      }
      if (packed_src_handle) {
        const auto resolved_it = resolved_textures_.find(packed_src_handle);
        if (resolved_it != resolved_textures_.end() && resolved_it->second.depth &&
            resolved_it->second.width == rt0.width && resolved_it->second.height == rt0.height) {
          const uint32_t rt0_tile = rt0.address & 0x7FFu;
          const GLbitfield mask = ((rt0_cwm & 0xEu) ? GL_DEPTH_BUFFER_BIT : 0u) |
                                  ((rt0_cwm & 0x1u) ? GL_STENCIL_BUFFER_BIT : 0u);
          if (mask) {
            for (auto& [key, surf] : surfaces_) {
              if (!surf.depth || surf.samples != 1u || surf.width != rt0.width ||
                  surf.height != rt0.height || (key & 0x7FFu) != rt0_tile) {
                continue;
              }
              InvalidateFixedState();
              glBindFramebuffer(GL_READ_FRAMEBUFFER,
                                GetAttachmentFramebuffer(resolved_it->second.texture, GL_TEXTURE_2D,
                                                         true));
              glBindFramebuffer(GL_DRAW_FRAMEBUFFER,
                                GetAttachmentFramebuffer(surf.texture, surf.target, true));
              glDisable(GL_SCISSOR_TEST);
              glBlitFramebuffer(0, 0, GLint(surf.width), GLint(surf.height), 0, 0,
                                GLint(surf.width), GLint(surf.height), mask, GL_NEAREST);
              MarkSurfaceWritten(surf);
              edram_depth_restored = true;
              static std::atomic<uint32_t> restore_logs{0};
              if (restore_logs.fetch_add(1, std::memory_order_relaxed) < 16) {
                REXLOG_INFO("gles-depth-restore: frame={} rt0={:08X} <- src={:08X} "
                            "(tile={:03X} {}x{} mask={:#x} cwm={:X})",
                            frame_, rt0.handle, packed_src_handle, rt0_tile, surf.width,
                            surf.height, uint32_t(mask), rt0_cwm);
              }
            }
            if (edram_depth_restored) {
              glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
              glBindFramebuffer(GL_DRAW_FRAMEBUFFER, bound_draw_framebuffer_);
            }
          }
        }
      }
    }
  }

  if (edram_depth_restored) {
    // Already blitted exact depth/stencil directly to the aliased EDRAM depth surface.
  } else if (packet.type == CommandType::kDrawIndexedPrimitive) {
    if (!packet.index_buffer || !packet.index_count) return skip("index buffer");
    const size_t element_size = packet.index32 ? 4 : 2;
    if ((size_t(packet.start_index) + packet.index_count) * element_size >
        packet.index_buffer->payload.size()) {
      return skip("index bounds");
    }
    const GLenum index_type = packet.index32 ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
    if (packet.primitive_type == 13) {
      // Quad lists: each quad's indices as two triangles, from the converted indices.
      const uint32_t quads = packet.index_count / 4;
      std::vector<uint32_t> indices;
      indices.reserve(size_t(quads) * 6);
      const uint8_t* source = packet.index_buffer->payload.data() +
                              size_t(packet.start_index) * element_size;
      const auto index_at = [&](uint32_t i) {
        if (packet.index32) {
          uint32_t value;
          std::memcpy(&value, source + size_t(i) * 4, 4);
          return __builtin_bswap32(value) & xenos::kVertexIndexMask;
        }
        uint16_t value;
        std::memcpy(&value, source + size_t(i) * 2, 2);
        return uint32_t(__builtin_bswap16(value));
      };
      for (uint32_t q = 0; q < quads; ++q) {
        const uint32_t v[4] = {index_at(q * 4), index_at(q * 4 + 1), index_at(q * 4 + 2),
                               index_at(q * 4 + 3)};
        indices.insert(indices.end(), {v[0], v[1], v[2], v[0], v[2], v[3]});
      }
      const size_t offset = vertices_.Write(indices.data(), indices.size() * 4, 4);
      if (offset == SIZE_MAX) return skip("vertex ring full");
      BindElementBufferCached(vertices_.buffer());
      glDrawElementsBaseVertex(GL_TRIANGLES, GLsizei(indices.size()), GL_UNSIGNED_INT,
                               reinterpret_cast<const void*>(offset), packet.base_vertex);
    } else {
      BindElementBufferCached(GetIndexBuffer(*packet.index_buffer, packet.index32));
      glDrawElementsBaseVertex(
          mode, GLsizei(packet.index_count), index_type,
          reinterpret_cast<const void*>(size_t(packet.start_index) * element_size),
          packet.base_vertex);
    }
  } else if (packet.primitive_type == 13) {
    // Non-indexed quad lists.
    const uint32_t quads = vertex_count / 4;
    std::vector<uint32_t> indices;
    indices.reserve(size_t(quads) * 6);
    const uint32_t first = packet.type == CommandType::kDrawPrimitiveUp ? 0 : packet.start_vertex;
    for (uint32_t q = 0; q < quads; ++q) {
      const uint32_t v = first + q * 4;
      indices.insert(indices.end(), {v, v + 1, v + 2, v, v + 2, v + 3});
    }
    const size_t offset = vertices_.Write(indices.data(), indices.size() * 4, 4);
    if (offset == SIZE_MAX) return skip("vertex ring full");
    BindElementBufferCached(vertices_.buffer());
    glDrawElements(GL_TRIANGLES, GLsizei(indices.size()), GL_UNSIGNED_INT,
                   reinterpret_cast<const void*>(offset));
  } else {
    const GLint first = up_offset != SIZE_MAX ? 0 : GLint(packet.start_vertex);
    glDrawArrays(mode, first, GLsizei(vertex_count));
  }
  // The exports reach later reads after a barrier (FlushExports).
  if (memory_export) exports_pending_ = true;
  ++draws_;
  if (gpu_section_open_) ++gpu_sections_.back().draws;
  if (Dumping()) {
    CaptureDraw(packet, program, nullptr);
    ++capture_pass_draws_;
  }
}

// ---------- clears and resolves ----------

void GlesRenderer::ClearTargets(uint32_t flags, const uint32_t (&color_bits)[4], double depth,
                                uint32_t stencil, uint32_t color_mask, bool has_depth) {
  InvalidateFixedState();  // this pass sets GL state ApplyFixedState also sets
  for (uint32_t i = 0; i < kRenderTargetCount; ++i) {
    if (!(flags & (1u << i)) || !(color_mask & (1u << i))) continue;
    glColorMaski(i, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    float color[4];
    for (uint32_t c = 0; c < 4; ++c) color[c] = std::bit_cast<float>(color_bits[c]);
    glClearBufferfv(GL_COLOR, GLint(i), color);
  }
  if (has_depth && (flags & 0x30u)) {
    glDepthMask((flags & 0x10u) ? GL_TRUE : GL_FALSE);
    glStencilMask((flags & 0x20u) ? 0xFFu : 0u);
    if ((flags & 0x30u) == 0x30u) {
      glClearBufferfi(GL_DEPTH_STENCIL, 0, float(depth), GLint(stencil));
    } else if (flags & 0x10u) {
      const float value = float(depth);
      glClearBufferfv(GL_DEPTH, 0, &value);
    } else {
      const GLint value = GLint(stencil);
      glClearBufferiv(GL_STENCIL, 0, &value);
    }
  }
}

void GlesRenderer::Clear(const GlesClearPacket& packet) {
  InvalidateFixedState();  // this pass sets GL state ApplyFixedState also sets
  if (gpu_profiling_frame_) {
    GpuSectionStart((uint64_t(2) << 40) | ++gpu_section_serial_,
                    fmt::format("clear flags {:#x} rt0 {}x{}", packet.clear.flags,
                                packet.render_targets[0].width, packet.render_targets[0].height));
  }
  ++clears_;
  const ClearCommand& clear = packet.clear;
  if (Dumping()) {
    CaptureTrackPass(packet.render_targets, packet.depth_stencil);
    CaptureEvent(fmt::format(
        "{{\"event\":\"clear\",\"frame\":{},\"pass\":{},\"flags\":\"{:08X}\",\"rect\":[{},{},{},{}],"
        "\"color_bits\":[\"{:08X}\",\"{:08X}\",\"{:08X}\",\"{:08X}\"],\"depth\":{},\"stencil\":{},"
        "\"target0\":{},\"depth_target\":{}}}",
        frame_, capture_pass_, clear.flags, clear.left, clear.top, clear.right, clear.bottom,
        clear.color_bits[0], clear.color_bits[1], clear.color_bits[2], clear.color_bits[3],
        std::bit_cast<double>(clear.depth_bits), clear.stencil,
        DescribeSurface(packet.render_targets[0], false),
        DescribeSurface(packet.depth_stencil, true)));
  }
  uint32_t width = 0, height = 0, color_mask = 0;
  if (!BindTargets(packet.render_targets, packet.depth_stencil, width, height, color_mask)) return;
  const bool has_depth = GetSurface(packet.depth_stencil, true) != nullptr;
  const int32_t left = std::clamp(clear.left, 0, int32_t(width));
  const int32_t top = std::clamp(clear.top, 0, int32_t(height));
  const int32_t right = std::clamp(clear.right, left, int32_t(width));
  const int32_t bottom = std::clamp(clear.bottom, top, int32_t(height));
  if (right <= left || bottom <= top) return;
  glEnable(GL_SCISSOR_TEST);
  glScissor(left, top, right - left, bottom - top);
  ClearTargets(clear.flags, clear.color_bits, std::bit_cast<double>(clear.depth_bits),
               clear.stencil, color_mask, has_depth);
}

void GlesRenderer::Resolve(const GlesResolvePacket& packet) {
  InvalidateFixedState();  // this pass sets GL state ApplyFixedState also sets
  if (gpu_profiling_frame_) {
    GpuSectionStart((uint64_t(3) << 40) | ++gpu_section_serial_,
                    fmt::format("resolve {} {}x{} -> {}x{} flags {:#x}",
                                (packet.resolve.flags & 7u) == 4u ? "depth" : "color",
                                packet.resolve.source.width, packet.resolve.source.height,
                                packet.destination.width + 1, packet.destination.height + 1,
                                packet.resolve.flags));
  }
  ++resolves_;
  if (packet.resolve.destination_texture && !packet.destination_valid) ++resolves_invalid_;
  if (Dumping()) CaptureEndPass("resolve");
  const ResolveCommand& resolve = packet.resolve;
  const bool depth = (resolve.flags & 7u) == 4u;
  Surface* source = GetSurface(resolve.source, depth);
  if (!source) return;
  const int32_t resolve_exp = depth ? 0 : NativeResolveExponent(resolve.flags);
  const float resolve_scale = resolve_exp != 0 ? NativePowerOfTwo(resolve_exp) : 1.0f;
  // Resolving through the raw view of a 7e3 scene drawn through the float one copies its bits.
  PrepareSurface(*source);
  int32_t left = 0, top = 0, right = int32_t(source->width), bottom = int32_t(source->height);
  if (resolve.source_rectangle_valid) {
    left = std::clamp(resolve.source_rectangle.left, 0, int32_t(source->width));
    top = std::clamp(resolve.source_rectangle.top, 0, int32_t(source->height));
    right = std::clamp(resolve.source_rectangle.right, left, int32_t(source->width));
    bottom = std::clamp(resolve.source_rectangle.bottom, top, int32_t(source->height));
  }

  if (resolve.destination_texture && packet.destination_valid && right > left && bottom > top) {
    const uint32_t width = packet.destination.width + 1;
    const uint32_t height = packet.destination.height + 1;
    ResolvedTexture& destination = resolved_textures_[resolve.destination_texture];
    // The source surface's own format: the copy is exact, and depth copies need it.
    if (!destination.texture || destination.width != width || destination.height != height ||
        destination.internal_format != source->internal_format) {
      if (destination.texture) {
        ForgetTextureFramebuffers(destination.texture);
        glDeleteTextures(1, &destination.texture);
      }
      destination = {};
      glGenTextures(1, &destination.texture);
      glBindTexture(GL_TEXTURE_2D, destination.texture);
      glTexStorage2D(GL_TEXTURE_2D, 1, source->internal_format, GLsizei(width), GLsizei(height));
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
      destination.width = width;
      destination.height = height;
      destination.internal_format = source->internal_format;
      destination.depth = depth;
    }
    destination.float_depth = depth && source->texture_format == xenos::TextureFormat::k_24_8_FLOAT;
    destination.fetch_key = PhysicalImageKey(
        std::bit_cast<xenos::xe_gpu_texture_fetch_t>(resolve.destination_fetch));
    destination.resolved_at = ++write_clock_;
    // Present from surface (graphics_system.cpp): a whole single-sampled colour surface resolved
    // with no clear after it is presented from its own content, the 7e3 scene in float when it went
    // through the raw view (its float values, not the 7e3 bits the resolve stores, are what the
    // gamma ramp is given).
    destination.present_surface = 0;
    if (!depth && !(resolve.flags & 0x300u) && source->samples == 1 && left == 0 && top == 0 &&
        right >= int32_t(source->width) && bottom >= int32_t(source->height) &&
        (!resolve.destination_point_valid ||
         (!resolve.destination_point.x && !resolve.destination_point.y))) {
      destination.present_surface = source->key;
      if (source->view_7e3 == 2) {
        const auto owner = placement_owners_.find(source->placement);
        if (owner != placement_owners_.end()) {
          const auto content = surfaces_.find(owner->second);
          if (content != surfaces_.end() && content->second.view_7e3 == 1 &&
              content->second.samples == 1) {
            destination.present_surface = owner->second;
          }
        }
      }
    }
    destination.linear_from_gamma =
        !depth && ((resolve.source.address >> 16) & 0xFu) ==
                      uint32_t(xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA);
    ++destination.serial;  // packed views of it are stale now
    const int32_t x = resolve.destination_point_valid ? resolve.destination_point.x : 0;
    const int32_t y = resolve.destination_point_valid ? resolve.destination_point.y : 0;
    const int32_t copy_width = std::min(right - left, int32_t(width) - x);
    const int32_t copy_height = std::min(bottom - top, int32_t(height) - y);

    // Which samples the copy takes (resolve flags bits 4-6, surface_view.h): one, a pair or all
    // four, in the host's sample order (Xenos 2x top, bottom are host 1, 0; 4x TL, BL, TR, BR are
    // host TL, TR, BL, BR). A device with fewer samples than the guest averages what it has.
    uint32_t host_mask = (1u << source->samples) - 1u;
    if (source->samples > 1) {
      const auto guest_samples = xenos::MsaaSamples(DecodeSurfaceSampleType(resolve.source.base));
      const xenos::CopySampleSelect select = SanitizeGuestCopySampleSelect(
          DecodeResolveSampleSelect(resolve.flags), guest_samples, depth);
      const uint32_t guest_count = guest_samples >= xenos::MsaaSamples::k4X ? 4u : 2u;
      if (guest_count == source->samples) {
        uint32_t guest_mask = 0;
        switch (select) {
          case xenos::CopySampleSelect::k0: guest_mask = 1u; break;
          case xenos::CopySampleSelect::k1: guest_mask = 2u; break;
          case xenos::CopySampleSelect::k2: guest_mask = 4u; break;
          case xenos::CopySampleSelect::k3: guest_mask = 8u; break;
          case xenos::CopySampleSelect::k01: guest_mask = 3u; break;
          case xenos::CopySampleSelect::k23: guest_mask = 12u; break;
          default: guest_mask = 15u; break;
        }
        guest_mask &= (1u << guest_count) - 1u;
        host_mask = guest_count == 2u
                        ? ((guest_mask & 1u) << 1) | ((guest_mask & 2u) >> 1)
                        : (guest_mask & 9u) | ((guest_mask & 2u) << 1) | ((guest_mask & 4u) >> 1);
        if (!host_mask) host_mask = 1u;
      }
    }

    const bool all_samples = host_mask == (1u << source->samples) - 1u;
    const bool same_place = x == left && y == top;
    // glBlitFramebuffer from a multisample image needs the same rectangle on both sides, and
    // averages every sample (colour) or takes one (depth); resolve_exp != 0 scales by a shader.
    const bool blit =
        (resolve_scale == 1.0f) && (source->samples == 1 || (same_place && (depth || all_samples)));
    if (copy_width > 0 && copy_height > 0) {
      if (blit && !(resolve_by_shader_ && !depth && source->samples == 1)) {
        // Each side's own framebuffer, attached once (GetAttachmentFramebuffer).
        glBindFramebuffer(GL_READ_FRAMEBUFFER,
                          GetAttachmentFramebuffer(source->texture, source->target, depth));
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER,
                          GetAttachmentFramebuffer(destination.texture, GL_TEXTURE_2D, depth));
        glDisable(GL_SCISSOR_TEST);
        glBlitFramebuffer(left, top, left + copy_width, top + copy_height, x, y, x + copy_width,
                          y + copy_height,
                          depth ? GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT : GL_COLOR_BUFFER_BIT,
                          GL_NEAREST);
      } else if (source->samples == 1) {
        const uint32_t convert_mode = (!depth && source->view_7e3 == 2) ? 3u : 0u;
        ConvertCopy(source->texture, left, top, destination.texture, x, y, copy_width, copy_height,
                    convert_mode, resolve_scale);
      } else if (!ResolveMultisample(*source, left, top, copy_width, copy_height,
                                     destination.texture, x, y, host_mask, depth, resolve_scale)) {
        static std::atomic<uint32_t> reports{0};
        GLES_LOG_LIMITED(reports, 8, "gles: multisample resolve of {:08X} not done",
                         resolve.source.handle);
      }
    }
  }

  if (!depth && resolve.destination_texture && packet.destination_valid &&
      (packet.destination.width + 1) * (packet.destination.height + 1) <= 16) {
    // Read straight from memory by the title (Halo 3's exposure): read into a buffer now, back to
    // the guest once the GPU is done (CompleteTinyReadbacks, from the next frame on).
    StartTinyReadback(resolve.destination_texture, packet.destination);
  }
  if (Dumping()) {
    std::string image = "null";
    const auto dumped = resolved_textures_.find(resolve.destination_texture);
    if (!depth && resolve.destination_texture && packet.destination_valid &&
        dumped != resolved_textures_.end()) {
      image = DumpTexture(dumped->second.texture, dumped->second.width, dumped->second.height,
                          dumped->second.internal_format,
                          fmt::format("resolve_{:08X}", resolve.destination_texture));
    }
    CaptureEvent(fmt::format(
        "{{\"event\":\"resolve\",\"frame\":{},\"pass\":{},\"flags\":\"{:08X}\",\"depth\":{},"
        "\"source\":{},\"rect\":[{},{},{},{}],\"destination\":\"{:08X}\","
        "\"destination_valid\":{},\"destination_format\":{},\"destination_w\":{},"
        "\"destination_h\":{},\"destination_base\":\"{:08X}\",\"tiny_readback\":{},\"image\":{}}}",
        frame_, capture_pass_, resolve.flags, depth, DescribeSurface(resolve.source, depth), left,
        top, right, bottom, resolve.destination_texture, packet.destination_valid,
        uint32_t(packet.destination.format), packet.destination.width + 1,
        packet.destination.height + 1, packet.destination.memory.base_address,
        packet.destination_valid &&
            (packet.destination.width + 1) * (packet.destination.height + 1) <= 16,
        image));
  }
  // Bits 8 and 9: clear the source's colour and depth after the copy (RecordResolveClears).
  const bool clear_color = (resolve.flags & (1u << 8)) != 0;
  const bool clear_depth = (resolve.flags & (1u << 9)) != 0;
  if ((clear_color && !depth) || (clear_depth && depth)) {
    std::array<GLuint, kRenderTargetCount> colors{};
    GLuint depth_texture = 0;
    (depth ? depth_texture : colors[0]) = source->texture;
    MarkSurfaceWritten(*source);
    const uint32_t multisample = source->samples > 1 ? (depth ? 0x10u : 0x1u) : 0u;
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GetFramebuffer(colors, depth_texture, multisample));
    glEnable(GL_SCISSOR_TEST);
    glScissor(left, top, right - left, bottom - top);
    ClearTargets(depth ? 0x30u : 0x1u, resolve.clear_color_bits,
                 std::bit_cast<double>(resolve.clear_depth_bits), resolve.clear_stencil,
                 depth ? 0u : 1u, depth);
  }
}

void GlesRenderer::ReleaseResource(uint32_t handle) {
  InvalidateTextureBindings();  // a texture deleted below may be bound (its name may come back)
  // Its pending tiny readbacks: the guest memory is not its any more.
  std::erase_if(tiny_readbacks_, [&](TinyReadback& pending) {
    if (pending.handle != handle) return false;
    glDeleteSync(pending.fence);
    free_readback_buffers_.push_back(pending.buffer);
    return true;
  });
  if (const auto found = packed_depth_views_.find(handle); found != packed_depth_views_.end()) {
    glDeleteTextures(1, &found->second.texture);
    packed_depth_views_.erase(found);
  }
  if (const auto found = resolved_textures_.find(handle); found != resolved_textures_.end()) {
    ForgetTextureFramebuffers(found->second.texture);
    glDeleteTextures(1, &found->second.texture);
    resolved_textures_.erase(found);
  }
  if (const auto found = guest_textures_.find(handle); found != guest_textures_.end()) {
    glDeleteTextures(1, &found->second.texture);
    guest_textures_.erase(found);
  }
}

namespace {

// 7e3 conversions (resolve_convert_ps.glsl) for a rectangle copy between the two views of the
// EDRAM's 10-bit float bits.
constexpr char kConvertFragmentShader[] = R"(#version 320 es
precision highp float;
precision highp int;
precision highp sampler2D;
uniform sampler2D source_image;
uniform ivec2 source_offset;  // source texel = destination pixel + offset
uniform uint mode;            // 0 as is, 1 float to 7e3 bits, 2 7e3 bits to float
uniform float scale;          // RB_COLOR_INFO exp_bias scale (32 for Halo 3's 7e3 scene)
layout(location = 0) out vec4 output_color;
vec3 encode_7e3(vec3 value) {
  value = clamp(value, vec3(0.0), vec3(31.875));
  vec3 exponent = floor(log2(max(value, vec3(0.25))));
  vec3 normal = (exponent + 3.0) * 128.0 + floor((value / exp2(exponent) - 1.0) * 128.0 + 0.5);
  vec3 denormal = floor(value * 512.0 + 0.5);
  return mix(normal, denormal, lessThan(value, vec3(0.25))) / 1023.0;
}
vec3 decode_7e3(vec3 unorm) {
  vec3 bits = floor(clamp(unorm, vec3(0.0), vec3(1.0)) * 1023.0 + 0.5);
  vec3 exponent = floor(bits / 128.0);
  vec3 mantissa = (bits - exponent * 128.0) / 128.0;
  return mix((1.0 + mantissa) * exp2(exponent - 3.0), mantissa * 0.25, equal(exponent, vec3(0.0)));
}
void main() {
  vec4 value = texelFetch(source_image, ivec2(gl_FragCoord.xy) + source_offset, 0);
  if (mode == 1u) {
    value = vec4(encode_7e3(value.rgb * scale), clamp(value.a, 0.0, 1.0));
  } else if (mode == 2u) {
    value.rgb = decode_7e3(value.rgb) * scale;
  } else if (mode == 3u) {
    value = vec4(encode_7e3(decode_7e3(value.rgb) * scale), clamp(value.a * scale, 0.0, 1.0));
  } else if (scale != 1.0) {
    value *= scale;
  }
  output_color = value;
}
)";

// The front buffer to the window (hdr_present_ps.glsl's SDR path): letterboxed by the viewport,
// rows flipped, and the gamma ramp the game programs (a TV would apply it; Halo 3's PWL ramp decodes
// the raw 7e3 bits its front buffer holds), 32 knots as half floats, two to a uint.
constexpr char kPresentFragmentShader[] = R"(#version 320 es
precision highp float;
precision highp int;
precision highp sampler2D;
uniform sampler2D source_image;
uniform vec4 viewport;  // x, y, width, height of the image in the window
uniform uint gamma_ramp[16];
uniform uint use_ramp;
uniform uint unorm8;  // the source is a float surface standing for an RGBA8 front buffer
uniform float encode_7e3_scale;  // > 0: source is a 7e3 float surface needing 7e3 encoding
layout(location = 0) out vec4 output_color;
vec3 encode_7e3(vec3 value) {
  value = clamp(value, vec3(0.0), vec3(31.875));
  vec3 exponent = floor(log2(max(value, vec3(0.25))));
  vec3 normal = (exponent + 3.0) * 128.0 + floor((value / exp2(exponent) - 1.0) * 128.0 + 0.5);
  vec3 denormal = floor(value * 512.0 + 0.5);
  return mix(normal, denormal, lessThan(value, vec3(0.25))) / 1023.0;
}
float knot(int index) {
  vec2 pair = unpackHalf2x16(gamma_ramp[index >> 1]);
  return (index & 1) != 0 ? pair.y : pair.x;
}
float ramp(float value) {
  float position = clamp(value, 0.0, 1.0) * 31.0;
  int index = min(int(position), 30);
  return mix(knot(index), knot(index + 1), position - float(index));
}
void main() {
  vec2 uv = (gl_FragCoord.xy - viewport.xy) / viewport.zw;
  uv.y = 1.0 - uv.y;
  vec3 color = texture(source_image, uv).rgb;
  if (encode_7e3_scale > 0.0) {
    color = encode_7e3(color * encode_7e3_scale);
  } else if (unorm8 != 0u) {
    color = floor(clamp(color, 0.0, 1.0) * 255.0 + 0.5) * (1.0 / 255.0);
  }
  if (use_ramp != 0u) color = vec3(ramp(color.r), ramp(color.g), ramp(color.b));
  output_color = vec4(clamp(color, 0.0, 1.0), 1.0);
}
)";

}  // namespace

bool GlesRenderer::InitializePresentPrograms() {
  if (convert_program_ && present_program_) return true;
  if (present_programs_failed_) return false;
  convert_program_ = CompileProgram(kPackVertexShader, kConvertFragmentShader, "7e3 convert");
  present_program_ = CompileProgram(kPackVertexShader, kPresentFragmentShader, "present");
  if (!convert_program_ || !present_program_) {
    present_programs_failed_ = true;
    return false;
  }
  glUseProgram(convert_program_);
  glUniform1i(glGetUniformLocation(convert_program_, "source_image"), 0);
  convert_offset_location_ = glGetUniformLocation(convert_program_, "source_offset");
  convert_mode_location_ = glGetUniformLocation(convert_program_, "mode");
  convert_scale_location_ = glGetUniformLocation(convert_program_, "scale");
  glUseProgram(present_program_);
  glUniform1i(glGetUniformLocation(present_program_, "source_image"), 0);
  present_viewport_location_ = glGetUniformLocation(present_program_, "viewport");
  present_ramp_location_ = glGetUniformLocation(present_program_, "gamma_ramp");
  present_use_ramp_location_ = glGetUniformLocation(present_program_, "use_ramp");
  present_unorm8_location_ = glGetUniformLocation(present_program_, "unorm8");
  present_encode_7e3_scale_location_ = glGetUniformLocation(present_program_, "encode_7e3_scale");
  return true;
}

void GlesRenderer::ConvertCopy(GLuint source, int32_t source_x, int32_t source_y,
                               GLuint destination, int32_t destination_x, int32_t destination_y,
                               int32_t width, int32_t height, uint32_t mode, float scale) {
  InvalidateFixedState();  // this pass sets GL state ApplyFixedState also sets
  if (width <= 0 || height <= 0 || !InitializePresentPrograms()) return;
  GLint previous_framebuffer = 0;
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_framebuffer);
  // The destination's own framebuffer, attached once (GetAttachmentFramebuffer).
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER,
                    GetAttachmentFramebuffer(destination, GL_TEXTURE_2D, false));
  glViewport(destination_x, destination_y, width, height);
  glEnable(GL_SCISSOR_TEST);
  glScissor(destination_x, destination_y, width, height);
  glDisable(GL_RASTERIZER_DISCARD);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_STENCIL_TEST);
  glDisable(GL_CULL_FACE);
  glDisablei(GL_BLEND, 0);
  glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glActiveTexture(GL_TEXTURE0);
  glBindSampler(0, 0);
  glBindTexture(GL_TEXTURE_2D, source);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glUseProgram(convert_program_);
  glUniform2i(convert_offset_location_, source_x - destination_x, source_y - destination_y);
  glUniform1ui(convert_mode_location_, mode);
  glUniform1f(convert_scale_location_, scale);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(previous_framebuffer));
}

namespace {

// Multisample colour resolve: the average of the selected samples (host order).
constexpr char kResolveMultisampleFragmentShader[] = R"(#version 320 es
precision highp float;
precision highp int;
precision highp sampler2DMS;
uniform sampler2DMS source_image;
uniform ivec2 source_offset;
uniform uint sample_mask;
uniform int sample_count;
uniform float scale;
layout(location = 0) out vec4 output_color;
void main() {
  ivec2 coordinate = ivec2(gl_FragCoord.xy) + source_offset;
  vec4 sum = vec4(0.0);
  float taken = 0.0;
  for (int i = 0; i < sample_count; ++i) {
    if (((sample_mask >> uint(i)) & 1u) != 0u) {
      sum += texelFetch(source_image, coordinate, i);
      taken += 1.0;
    }
  }
  output_color = (sum / max(taken, 1.0)) * scale;
}
)";

// Multisample depth resolve: one sample's depth (the stencil stays as it was: GLES writes no
// stencil from a shader).
constexpr char kResolveDepthMultisampleFragmentShader[] = R"(#version 320 es
precision highp float;
precision highp int;
precision highp sampler2DMS;
uniform sampler2DMS source_depth;
uniform ivec2 source_offset;
uniform int source_sample;
void main() {
  gl_FragDepth = texelFetch(source_depth, ivec2(gl_FragCoord.xy) + source_offset, source_sample).r;
}
)";

// The 7e3 views of a multisample surface: sample by sample (gl_SampleID shades per sample).
constexpr char kConvertMultisampleFragmentShader[] = R"(#version 320 es
precision highp float;
precision highp int;
precision highp sampler2DMS;
uniform sampler2DMS source_image;
uniform uint mode;
uniform float scale;
layout(location = 0) out vec4 output_color;
vec3 encode_7e3(vec3 value) {
  value = clamp(value, vec3(0.0), vec3(31.875));
  vec3 exponent = floor(log2(max(value, vec3(0.25))));
  vec3 normal = (exponent + 3.0) * 128.0 + floor((value / exp2(exponent) - 1.0) * 128.0 + 0.5);
  vec3 denormal = floor(value * 512.0 + 0.5);
  return mix(normal, denormal, lessThan(value, vec3(0.25))) / 1023.0;
}
vec3 decode_7e3(vec3 unorm) {
  vec3 bits = floor(clamp(unorm, vec3(0.0), vec3(1.0)) * 1023.0 + 0.5);
  vec3 exponent = floor(bits / 128.0);
  vec3 mantissa = (bits - exponent * 128.0) / 128.0;
  return mix((1.0 + mantissa) * exp2(exponent - 3.0), mantissa * 0.25, equal(exponent, vec3(0.0)));
}
void main() {
  vec4 value = texelFetch(source_image, ivec2(gl_FragCoord.xy), gl_SampleID);
  if (mode == 1u) {
    value = vec4(encode_7e3(value.rgb * scale), clamp(value.a, 0.0, 1.0));
  } else if (mode == 2u) {
    value.rgb = decode_7e3(value.rgb) * scale;
  }
  output_color = value;
}
)";

}  // namespace

bool GlesRenderer::InitializeMultisamplePrograms() {
  if (resolve_ms_program_ && resolve_depth_ms_program_ && convert_ms_program_) return true;
  if (multisample_programs_failed_) return false;
  resolve_ms_program_ =
      CompileProgram(kPackVertexShader, kResolveMultisampleFragmentShader, "MSAA resolve");
  resolve_depth_ms_program_ = CompileProgram(
      kPackVertexShader, kResolveDepthMultisampleFragmentShader, "MSAA depth resolve");
  convert_ms_program_ =
      CompileProgram(kPackVertexShader, kConvertMultisampleFragmentShader, "MSAA 7e3 convert");
  if (!resolve_ms_program_ || !resolve_depth_ms_program_ || !convert_ms_program_) {
    multisample_programs_failed_ = true;
    return false;
  }
  glUseProgram(resolve_ms_program_);
  glUniform1i(glGetUniformLocation(resolve_ms_program_, "source_image"), 0);
  resolve_ms_offset_ = glGetUniformLocation(resolve_ms_program_, "source_offset");
  resolve_ms_first_ = glGetUniformLocation(resolve_ms_program_, "sample_mask");
  resolve_ms_count_ = glGetUniformLocation(resolve_ms_program_, "sample_count");
  resolve_ms_scale_ = glGetUniformLocation(resolve_ms_program_, "scale");
  glUseProgram(resolve_depth_ms_program_);
  glUniform1i(glGetUniformLocation(resolve_depth_ms_program_, "source_depth"), 0);
  resolve_depth_ms_offset_ = glGetUniformLocation(resolve_depth_ms_program_, "source_offset");
  resolve_depth_ms_sample_ = glGetUniformLocation(resolve_depth_ms_program_, "source_sample");
  glUseProgram(convert_ms_program_);
  glUniform1i(glGetUniformLocation(convert_ms_program_, "source_image"), 0);
  convert_ms_mode_ = glGetUniformLocation(convert_ms_program_, "mode");
  convert_ms_scale_ = glGetUniformLocation(convert_ms_program_, "scale");
  return true;
}

bool GlesRenderer::ResolveMultisample(const Surface& source, int32_t left, int32_t top,
                                      int32_t width, int32_t height, GLuint destination,
                                      int32_t x, int32_t y, uint32_t select, bool depth,
                                      float scale) {
  InvalidateFixedState();  // this pass sets GL state ApplyFixedState also sets
  if (!InitializeMultisamplePrograms()) return false;
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_framebuffer_);
  if (depth) {
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D,
                           destination, 0);
    const GLenum none = GL_NONE;
    glDrawBuffers(1, &none);
  } else {
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, destination,
                           0);
    const GLenum draw_buffer = GL_COLOR_ATTACHMENT0;
    glDrawBuffers(1, &draw_buffer);
  }
  glViewport(x, y, width, height);
  glEnable(GL_SCISSOR_TEST);
  glScissor(x, y, width, height);
  glDisable(GL_RASTERIZER_DISCARD);
  glDisable(GL_SAMPLE_MASK);
  glDisable(GL_STENCIL_TEST);
  glDisable(GL_CULL_FACE);
  glDisablei(GL_BLEND, 0);
  glActiveTexture(GL_TEXTURE0);
  glBindSampler(0, 0);
  glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, source.texture);
  if (depth) {
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_ALWAYS);
    glDepthMask(GL_TRUE);
    glColorMaski(0, GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glUseProgram(resolve_depth_ms_program_);
    glUniform2i(resolve_depth_ms_offset_, left - x, top - y);
    glUniform1i(resolve_depth_ms_sample_, std::countr_zero(select | 0x10u) & 3);
  } else {
    glDisable(GL_DEPTH_TEST);
    glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glUseProgram(resolve_ms_program_);
    glUniform2i(resolve_ms_offset_, left - x, top - y);
    glUniform1ui(resolve_ms_first_, select);
    glUniform1i(resolve_ms_count_, GLint(source.samples));
    glUniform1f(resolve_ms_scale_, scale);
  }
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER,
                         depth ? GL_DEPTH_STENCIL_ATTACHMENT : GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                         0, 0);
  return true;
}

void GlesRenderer::ConvertCopyMultisample(const Surface& source, const Surface& destination,
                                          int32_t width, int32_t height, uint32_t mode,
                                          float scale) {
  InvalidateFixedState();  // this pass sets GL state ApplyFixedState also sets
  if (width <= 0 || height <= 0 || !InitializeMultisamplePrograms()) return;
  GLint previous_framebuffer = 0;
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_framebuffer);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_framebuffer_);
  glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE,
                         destination.texture, 0);
  const GLenum draw_buffer = GL_COLOR_ATTACHMENT0;
  glDrawBuffers(1, &draw_buffer);
  glViewport(0, 0, width, height);
  glEnable(GL_SCISSOR_TEST);
  glScissor(0, 0, width, height);
  glDisable(GL_RASTERIZER_DISCARD);
  glDisable(GL_SAMPLE_MASK);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_STENCIL_TEST);
  glDisable(GL_CULL_FACE);
  glDisablei(GL_BLEND, 0);
  glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glActiveTexture(GL_TEXTURE0);
  glBindSampler(0, 0);
  glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, source.texture);
  glUseProgram(convert_ms_program_);
  glUniform1ui(convert_ms_mode_, mode);
  glUniform1f(convert_ms_scale_, scale);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D_MULTISAMPLE, 0,
                         0);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(previous_framebuffer));
}

void GlesRenderer::Present(uint32_t frontbuffer_texture, const uint32_t (&frontbuffer_fetch)[6],
                           int32_t window_width, int32_t window_height) {
  InvalidateFixedState();  // this pass sets GL state ApplyFixedState also sets
  // GPU timing: the present alone, closed before the swap however this returns.
  if (gpu_profiling_frame_) {
    GpuSectionStart((uint64_t(4) << 40) | ++gpu_section_serial_,
                    fmt::format("present to {}x{}", window_width, window_height));
  }
  struct EndSection {
    GlesRenderer* renderer;
    ~EndSection() { renderer->GpuSectionEnd(); }
  } end_section{this};
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_RASTERIZER_DISCARD);
  glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glViewport(0, 0, window_width, window_height);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  ++presents_;
  last_front_buffer_ = frontbuffer_texture;
  auto found = resolved_textures_.find(frontbuffer_texture);
  if (found == resolved_textures_.end() || found->second.depth) {
    // Never resolved through that handle: the newest resolve into a texture with the same image
    // (memory, format, size), as graphics_system.cpp's present does.
    const std::array<uint32_t, 6> key =
        PhysicalImageKey(std::bit_cast<xenos::xe_gpu_texture_fetch_t>(frontbuffer_fetch));
    for (auto entry = resolved_textures_.begin(); entry != resolved_textures_.end(); ++entry) {
      if (entry->second.depth || entry->second.fetch_key != key) continue;
      if (found == resolved_textures_.end() || found->second.depth ||
          entry->second.resolved_at > found->second.resolved_at) {
        found = entry;
      }
    }
  }
  if (found == resolved_textures_.end() || found->second.depth) {
    ++presents_unresolved_;
    static std::atomic<uint32_t> reports{0};
    GLES_LOG_LIMITED(reports, 8, "gles: front buffer {:08X} was never resolved", frontbuffer_texture);
    return;
  }
  const ResolvedTexture& image = found->second;
  // Present from surface: the content the resolve copied, in float (see Resolve).
  GLuint source_texture = image.texture;
  bool from_surface = false;
  if (image.present_surface) {
    const auto surface = surfaces_.find(image.present_surface);
    if (surface != surfaces_.end() && !surface->second.depth && surface->second.samples == 1 &&
        surface->second.width == image.width && surface->second.height == image.height) {
      source_texture = surface->second.texture;
      from_surface = true;
    }
  }
  if (Dumping()) {
    CaptureEndPass("present");
    const std::string front = DumpTexture(image.texture, image.width, image.height,
                                          image.internal_format,
                                          fmt::format("present_{:08X}", found->first));
    // What is actually shown: the surface (present from surface) or the front buffer texture.
    std::string shown = "null";
    if (from_surface) {
      const Surface& surface = surfaces_.find(image.present_surface)->second;
      shown = DumpTexture(surface.texture, surface.width, surface.height, surface.internal_format,
                          fmt::format("shown_{:08X}", found->first));
    }
    std::string ramp;
    for (uint32_t i = 0; i < 16; ++i) ramp += fmt::format("{}\"{:08X}\"", i ? "," : "", g_xportGammaRamp[i]);
    CaptureEvent(fmt::format(
        "{{\"event\":\"present\",\"frame\":{},\"front_buffer\":\"{:08X}\",\"found_as\":\"{:08X}\","
        "\"by_handle\":{},\"from_surface\":{},\"gamma_ramp_set\":{},\"gamma_ramp\":[{}],"
        "\"image\":{},\"shown\":{}}}",
        frame_, frontbuffer_texture, found->first, found->first == frontbuffer_texture,
        from_surface, g_xportGammaRampSet.load(std::memory_order_acquire), ramp, front, shown));
  }
  // Letterboxed to the image's aspect.
  if (presents_ % 300 == 1) {
    // The centre texel and the format, for the stats line.
    const bool float_format = image.internal_format == GL_RGBA16F || image.internal_format == GL_RGBA32F ||
                              image.internal_format == GL_R11F_G11F_B10F || image.internal_format == GL_R32F ||
                              image.internal_format == GL_RG16F || image.internal_format == GL_R16F;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read_framebuffer_);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, image.texture, 0);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    const GLint cx = GLint(image.width / 2), cy = GLint(image.height / 2);
    if (float_format) {
      float texel[4] = {};
      glReadPixels(cx, cy, 1, 1, GL_RGBA, GL_FLOAT, texel);
      front_sample_ = fmt::format("{}x{} {:#x} centre {:.3f} {:.3f} {:.3f} {:.3f}", image.width, image.height,
                                  image.internal_format, texel[0], texel[1], texel[2], texel[3]);
    } else {
      uint8_t texel[4] = {};
      glReadPixels(cx, cy, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, texel);
      front_sample_ = fmt::format("{}x{} {:#x} centre {} {} {} {}", image.width, image.height,
                                  image.internal_format, texel[0], texel[1], texel[2], texel[3]);
    }
    if (const GLenum error = glGetError(); error != GL_NO_ERROR) front_sample_ += fmt::format(" (GL error {:#x})", error);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
  }
  const float scale = std::min(float(window_width) / float(image.width),
                               float(window_height) / float(image.height));
  const int32_t width = std::max(1, int32_t(float(image.width) * scale));
  const int32_t height = std::max(1, int32_t(float(image.height) * scale));
  const int32_t x = (window_width - width) / 2;
  const int32_t y = (window_height - height) / 2;
  if (!InitializePresentPrograms()) {
    // No shader: a plain flipped blit.
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read_framebuffer_);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           image.texture, 0);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glBlitFramebuffer(0, 0, GLint(image.width), GLint(image.height), x, y + height, x + width, y,
                      GL_COLOR_BUFFER_BIT, GL_LINEAR);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    return;
  }
  glViewport(x, y, width, height);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_STENCIL_TEST);
  glDisable(GL_CULL_FACE);
  glDisablei(GL_BLEND, 0);
  glActiveTexture(GL_TEXTURE0);
  glBindSampler(0, 0);
  glBindTexture(GL_TEXTURE_2D, source_texture);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  // Sampled raw (its swizzle is the draws' business): identity for the present.
  const std::array<GLint, 4> identity{GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA};
  if (!from_surface) {
    std::array<GLint, 4>& swizzle = found->second.swizzle;
    SetSwizzle(image.texture, GL_TEXTURE_2D, swizzle, identity);
  }
  glUseProgram(present_program_);
  glUniform4f(present_viewport_location_, float(x), float(y), float(width), float(height));
  const bool ramp = g_xportGammaRampSet.load(std::memory_order_acquire);
  glUniform1ui(present_use_ramp_location_, ramp ? 1u : 0u);
  float encode_7e3_scale = 0.0f;
  bool present_unorm8 = from_surface;
  if (from_surface) {
    const Surface& surface = surfaces_.find(image.present_surface)->second;
    if (surface.view_7e3 == 1) {
      encode_7e3_scale = 1.0f;
      present_unorm8 = false;
    } else if (surface.view_7e3 == 2) {
      present_unorm8 = false;
    }
  }
  glUniform1f(present_encode_7e3_scale_location_, encode_7e3_scale);
  // A float surface stands for the RGBA8 front buffer the title blits it into: each read rounded
  // to 8 bits (graphics_system.cpp present_source_unorm8_), unless it is a 10-bit 7e3 surface.
  glUniform1ui(present_unorm8_location_, present_unorm8 ? 1u : 0u);
  if (ramp) glUniform1uiv(present_ramp_location_, 16, g_xportGammaRamp);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  // Linear filtering back off: the draws sample it through their own samplers anyway.
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
}

void GlesRenderer::GpuSectionStart(uint64_t key, std::string label) {
  if (!gpu_profiling_frame_) return;
  GpuSectionEnd();
  gpu_section_key_ = key;
  // Out of queries (or 512 sections): the rest untimed.
  if (gpu_sections_.size() >= (gpu_finish_timing_ ? size_t(512) : gpu_queries_.size())) return;
  GpuSection section;
  section.label = std::move(label);
  if (gpu_finish_timing_) {
    gpu_section_start_ = std::chrono::steady_clock::now();
  } else {
    section.query = gpu_queries_[gpu_sections_.size()];
    glBeginQuery(GL_TIME_ELAPSED_EXT, section.query);
  }
  gpu_sections_.push_back(std::move(section));
  gpu_section_open_ = true;
}

void GlesRenderer::GpuSectionEnd() {
  if (!gpu_section_open_) return;
  gpu_section_open_ = false;
  if (!gpu_finish_timing_) {
    glEndQuery(GL_TIME_ELAPSED_EXT);
    return;
  }
  const auto submitted = std::chrono::steady_clock::now();
  glFinish();
  const auto finished = std::chrono::steady_clock::now();
  GpuSection& section = gpu_sections_.back();
  section.submit_ms =
      double(std::chrono::duration_cast<std::chrono::nanoseconds>(submitted - gpu_section_start_)
                 .count()) /
      1e6;
  section.finish_ms =
      double(std::chrono::duration_cast<std::chrono::nanoseconds>(finished - submitted).count()) /
      1e6;
}

void GlesRenderer::GpuTimingEndFrame() {
  if (!gpu_timing_) return;
  if (gpu_profiling_frame_) {
    // The timed frame is complete: its results are read once the GPU has them.
    GpuSectionEnd();
    gpu_profiling_frame_ = false;
    gpu_profiled_frame_ = frame_;
    if (gpu_finish_timing_) {
      // Measured as it ran: reported now.
      std::vector<double> ms;
      for (const GpuSection& section : gpu_sections_) ms.push_back(section.finish_ms);
      if (!ms.empty()) ReportGpuSections(ms);
      return;
    }
    gpu_results_pending_ = !gpu_sections_.empty();
    return;
  }
  if (gpu_results_pending_) {
    GLuint available = 0;
    glGetQueryObjectuiv(gpu_sections_.back().query, GL_QUERY_RESULT_AVAILABLE, &available);
    if (!available) return;
    gpu_results_pending_ = false;
    GLint disjoint = 0;
    glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
    if (disjoint) {
      REXLOG_INFO("gles: GPU frame {}: timer disjoint (frequency change), discarded",
                  gpu_profiled_frame_);
      return;
    }
    std::vector<double> ms(gpu_sections_.size());
    for (size_t i = 0; i < gpu_sections_.size(); ++i) {
      GLuint ns = 0;
      glGetQueryObjectuiv(gpu_sections_[i].query, GL_QUERY_RESULT, &ns);
      ms[i] = double(ns) / 1e6;
    }
    ReportGpuSections(ms);
    return;
  }
  if (frame_ % 30 == 0) {
    // Reading the disjoint flag clears it: the next frame's results are checked against it.
    if (!gpu_finish_timing_) {
      GLint disjoint = 0;
      glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
    }
    gpu_sections_.clear();
    gpu_section_serial_ = 0;
    gpu_profiling_frame_ = true;
    // The finish timing's first section starts from an idle GPU.
    if (gpu_finish_timing_) glFinish();
  }
}

void GlesRenderer::ReportGpuSections(const std::vector<double>& ms) {
  {
    double total = 0.0;
    double submit_total = 0.0;
    struct Kind {
      double ms = 0.0;
      uint32_t count = 0;
      uint32_t draws = 0;
    };
    std::array<Kind, 5> kinds{};  // draws, clears, resolves, present, other
    for (size_t i = 0; i < gpu_sections_.size(); ++i) {
      total += ms[i];
      submit_total += gpu_sections_[i].submit_ms;
      const std::string& label = gpu_sections_[i].label;
      const size_t kind = label.starts_with("draws")     ? 0
                          : label.starts_with("clear")   ? 1
                          : label.starts_with("resolve") ? 2
                          : label.starts_with("present") ? 3
                                                         : 4;
      kinds[kind].ms += ms[i];
      ++kinds[kind].count;
      kinds[kind].draws += gpu_sections_[i].draws;
    }
    REXLOG_INFO("gles: GPU frame {}: {:.2f} ms in {} sections{} | draws {:.2f} ms ({} passes, {} "
                "draws), clears {:.2f} ms ({}), resolves {:.2f} ms ({}), present {:.2f} ms, other "
                "{:.2f} ms ({})",
                gpu_profiled_frame_, total, gpu_sections_.size(),
                gpu_finish_timing_ ? fmt::format(" (glFinish waits; CPU submit {:.2f} ms)",
                                                 submit_total)
                                   : std::string(),
                kinds[0].ms, kinds[0].count, kinds[0].draws, kinds[1].ms, kinds[1].count,
                kinds[2].ms, kinds[2].count, kinds[3].ms, kinds[4].ms, kinds[4].count);
    std::vector<size_t> order(gpu_sections_.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return ms[a] > ms[b]; });
    for (size_t rank = 0; rank < std::min<size_t>(order.size(), 12); ++rank) {
      const size_t i = order[rank];
      REXLOG_INFO("gles: GPU   #{:<3} {:7.2f} ms {:5.1f}%  {:4} draws  submit {:5.2f} ms  {}", i,
                  ms[i], total > 0.0 ? ms[i] * 100.0 / total : 0.0, gpu_sections_[i].draws,
                  gpu_sections_[i].submit_ms, gpu_sections_[i].label);
    }
  }
}

void GlesRenderer::EndFrame() {
  GpuTimingEndFrame();
  // Earlier frames' tiny resolves whose reads finished, into guest memory (this frame's wait).
  CompleteTinyReadbacks(false);
  // The capture's last frame: frame.jsonl next to its images, with what the device is.
  if (!capture_written_ && !dump_folder_.empty() && frame_ + 1 >= dump_frame_ + dump_count_ &&
      frame_ >= dump_frame_) {
    CaptureEndPass("frame end");
    const GlesLimits& limits = context_.limits();
    const std::string header = fmt::format(
        "{{\"event\":\"device\",\"renderer\":\"{}\",\"version\":\"{}\",\"vertex_storage\":{},"
        "\"texture_buffer\":{},\"s3tc\":{},\"first_frame\":{},\"frames\":{}}}\n",
        limits.renderer, limits.version, limits.max_vertex_storage_blocks,
        limits.max_texture_buffer_size, limits.texture_compression_s3tc, dump_frame_, dump_count_);
    if (FILE* file = std::fopen((dump_folder_ + "/frame.jsonl").c_str(), "wb")) {
      std::fwrite(header.data(), 1, header.size(), file);
      std::fwrite(capture_log_.data(), 1, capture_log_.size(), file);
      std::fclose(file);
    }
    REXLOG_INFO("gles: frame capture written to {}/frame.jsonl ({} bytes)", dump_folder_,
                capture_log_.size());
    capture_log_.clear();
    capture_written_ = true;
  }
  // gles-dump/trigger (pushed while the game runs): the next frame captured, without a restart.
  if (frame_ % 30 == 0 && (dump_frame_ == UINT32_MAX || capture_written_)) {
    static const std::string trigger_folder = [] {
      const char* save_dir = std::getenv("XPORT_SAVE_DIR");
      return ((save_dir && *save_dir ? std::filesystem::path(save_dir).parent_path()
                                     : std::filesystem::path(".")) /
              "gles-dump")
          .string();
    }();
    std::error_code error;
    if (std::filesystem::remove(std::filesystem::path(trigger_folder) / "trigger", error)) {
      dump_folder_ = trigger_folder;
      dump_frame_ = uint32_t(frame_ + 1);
      dump_count_ = 1;
      capture_written_ = false;
      capture_log_.clear();
      REXLOG_INFO("gles: frame {} will be dumped to {} (trigger)", dump_frame_, dump_folder_);
    }
  }
  heap_.EndFrame();
  uniforms_.EndFrame();
  vertices_.EndFrame();
  constant_offsets_.clear();
  constant_holders_.clear();
  color_output_offsets_.clear();
  ++frame_;
  SyncMemExportRegions();
  // Converted buffers and textures unused for 10 s (300 frames) go.
  const auto old = [this](uint32_t last_used) { return frame_ - last_used > 300; };
  std::erase_if(vertex_buffers_, [&](auto& entry) {
    if (!old(entry.second.last_used_frame)) return false;
    glDeleteBuffers(1, &entry.second.buffer);
    return true;
  });
  std::erase_if(index_buffers_, [&](auto& entry) {
    if (!old(entry.second.last_used_frame)) return false;
    glDeleteBuffers(1, &entry.second.buffer);
    return true;
  });
  std::erase_if(guest_textures_, [&](auto& entry) {
    if (!old(entry.second.last_used_frame)) return false;
    glDeleteTextures(1, &entry.second.texture);
    return true;
  });
  // Deleted buffers and textures were unbound (and GL may give their names out again): the
  // binding caches forget them.
  InvalidateTextureBindings();
  for (AttributeState& attribute : attributes_) attribute.buffer = kUnknownBinding;
  bound_element_buffer_ = kUnknownBinding;
  // Surfaces unused for 20 s (600 frames), checked every 2 s; the framebuffers that may hold them
  // are made again when needed.
  if (!(frame_ % 60)) {
    bool released = false;
    std::erase_if(surfaces_, [&](auto& entry) {
      if (frame_ - entry.second.last_used_frame <= 600) return false;
      ForgetTextureFramebuffers(entry.second.texture);
      glDeleteTextures(1, &entry.second.texture);
      released = true;
      return true;
    });
    if (released) {
      for (auto& [key, framebuffer] : framebuffers_) glDeleteFramebuffers(1, &framebuffer);
      framebuffers_.clear();
      std::erase_if(placement_owners_,
                    [this](const auto& entry) { return !surfaces_.count(entry.second); });
    }
  }
  if (!(frame_ % 300)) {
    if (const GLenum error = glGetError(); error != GL_NO_ERROR) {
      REXLOG_WARN("gles: GL error {:#x} pending at frame {}", error, frame_);
    }
    REXLOG_INFO("gles: frame {}: {} draws, {} skipped, {} programs, {} surfaces, {} textures, "
                "{} clears, {} resolves ({} without destination, {} tiny read back), {} presents ({} unresolved, front {:08X}: {})",
                frame_, draws_, skipped_draws_, shaders_.program_count(), surfaces_.size(),
                guest_textures_.size() + resolved_textures_.size(), clears_, resolves_, resolves_invalid_, tiny_readbacks_done_, presents_,
                presents_unresolved_, last_front_buffer_, front_sample_);
    REXLOG_INFO("gles: per frame: heap {:.2f} MiB, vertices {:.2f} MiB, uniforms {:.2f} MiB; "
                "segments filled mid-frame: heap {}, vertices {}, uniforms {}",
                double(heap_.bytes_written) / 300.0 / 1048576.0,
                double(vertices_.bytes_written) / 300.0 / 1048576.0,
                double(uniforms_.bytes_written) / 300.0 / 1048576.0, heap_.full_rotations,
                vertices_.full_rotations, uniforms_.full_rotations);
    REXLOG_INFO("gles: per frame: fence waits {:.2f} ms (ring segments {:.2f} ms, tiny readbacks "
                "{:.2f} ms)",
                double(heap_.wait_ns + vertices_.wait_ns + uniforms_.wait_ns + fence_wait_ns_) /
                    300.0 / 1e6,
                double(heap_.wait_ns + vertices_.wait_ns + uniforms_.wait_ns) / 300.0 / 1e6,
                double(fence_wait_ns_) / 300.0 / 1e6);
    if (gpu_transcoded_textures_) {
      REXLOG_INFO("gles: {} textures transcoded on the GPU in the last 300 frames",
                  gpu_transcoded_textures_);
      gpu_transcoded_textures_ = 0;
    }
    heap_.bytes_written = vertices_.bytes_written = uniforms_.bytes_written = 0;
    heap_.full_rotations = vertices_.full_rotations = uniforms_.full_rotations = 0;
    heap_.wait_ns = vertices_.wait_ns = uniforms_.wait_ns = fence_wait_ns_ = 0;
    if (!skip_reasons_.empty()) {
      std::string reasons;
      for (const auto& [reason, count] : skip_reasons_) {
        reasons += fmt::format("{}{} {}", reasons.empty() ? "" : ", ", reason, count);
      }
      REXLOG_INFO("gles: skipped draws by reason: {}", reasons);
      skip_reasons_.clear();
    }
    draws_ = skipped_draws_ = clears_ = resolves_ = resolves_invalid_ = presents_unresolved_ = 0;
  }
}

}  // namespace rex::graphics::gles
