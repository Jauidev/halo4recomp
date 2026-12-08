#include "gles_capture.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string_view>

#include <xxhash.h>

#ifdef __ANDROID__
#include <pthread.h>
#endif

#include <rex/graphics/pipeline/texture/conversion.h>
#include <rex/graphics/pipeline/texture/util.h>
#include <rex/graphics/xnative/shader_translator.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/system/xmemory.h>

#include "../xnative/etc2_encode.h"
#include "../xnative/native_buffer_metadata.h"
#include "../xnative/native_texture_image_identity.h"

namespace rex::graphics::gles {

using namespace rex::graphics::xnative;

namespace {

// A texture image's identity (memory, format, size, layout), its sampling state left out.
// The formats that are another filtering of the same bytes (graphics_system.cpp same_layout).
uint32_t CanonicalLayout(uint32_t format) {
  switch (format) {
    case 50: return 6;   // k_8_8_8_8_AS_16_16_16_16
    case 54: return 7;   // k_2_10_10_10_AS_16_16_16_16
    case 55: return 16;  // k_10_11_11_AS_16_16_16_16
    case 56: return 17;  // k_11_11_10_AS_16_16_16_16
    case 26: return 32;  // k_16_16_16_16 -> k_16_16_16_16_FLOAT
    case 29: return 32;  // k_16_16_16_16_EXPAND
    case 25: return 31;  // k_16_16 -> k_16_16_FLOAT
    case 28: return 31;  // k_16_16_EXPAND
    case 27: return 30;  // k_16_EXPAND
    default: return format;
  }
}

uint64_t ImageHash(xenos::xe_gpu_texture_fetch_t fetch) {
  // Physical addresses (29 bits): a resolve's destination fetch carries the 0xA0000000 view of
  // the memory the texture sampling it names without (A0766000 and 00766000: Halo 3's depth).
  fetch.base_address &= 0x1FFFFu;
  fetch.mip_address &= 0x1FFFFu;
  const std::array<uint32_t, 6> key = xnative::NativeTextureImageFetchKey(fetch);
  return XXH3_64bits(key.data(), sizeof(key));
}

constexpr uint32_t kMaximumResourcePayloadSize = 0x4000000;  // 64 MiB, as the Vulkan renderer

const uint8_t* DeviceBytes(memory::Memory* memory, uint32_t device) {
  return memory->TranslateVirtual<const uint8_t*>(device);
}

// The fetch words that select the image (not the sampler state: filters, clamps, LOD bias change
// between draws of the same image). graphics_system.cpp NativeTextureImageFetchKey keeps the
// same: dword 0 without the clamps, dword 1-2 whole, dword 3's swizzle and exp, dword 4's mips,
// dword 5's mip address.
std::array<uint32_t, 6> ImageKey(const xenos::xe_gpu_texture_fetch_t& fetch) {
  return {fetch.dword_0 & ~(0x1FFu << 10), fetch.dword_1, fetch.dword_2,
          fetch.dword_3 & 0x7FFFEu, fetch.dword_4 & 0x3FCu, fetch.dword_5 & 0xFFFFF000u};
}

xenos::xe_gpu_texture_fetch_t ReadFetch(std::span<const uint8_t> device, uint32_t stage) {
  xenos::xe_gpu_texture_fetch_t fetch{};
  uint32_t words[6];
  for (uint32_t i = 0; i < 6; ++i) {
    words[i] = LoadGuestWord(device, kTextureFetchBase + stage * kTextureFetchSize + i * 4);
  }
  std::memcpy(&fetch, words, sizeof(words));
  return fetch;
}

// Where a guest mip is stored (graphics_system.cpp LocateGuestMip).
struct MipPlacement {
  uint32_t address = 0;
  uint32_t packed_x = 0, packed_y = 0;
  uint32_t pitch_h = 0, pitch_v = 0;  // blocks
  uint32_t array_slice_stride_bytes = 0;
};

MipPlacement LocateMip(const TextureInfo& info, const texture_util::TextureGuestLayout& layout,
                       uint32_t mip, const TextureExtent& guest_extent) {
  MipPlacement placement;
  const uint32_t bytes_per_block_log2 = rex::log2_floor(info.format_info()->bytes_per_block());
  const bool is_3d = info.dimension == xenos::DataDimension::k3D;
  if (info.has_packed_mips && mip >= layout.packed_level) {
    uint32_t packed_z = 0;
    texture_util::GetPackedMipOffset(info.width + 1, info.height + 1, is_3d ? info.depth + 1 : 1u,
                                     info.format, mip, placement.packed_x, placement.packed_y,
                                     packed_z);
  }
  if (mip == 0) {
    placement.address = info.memory.base_address;
    placement.pitch_h = guest_extent.block_pitch_h;
    placement.pitch_v = guest_extent.block_pitch_v;
    placement.array_slice_stride_bytes = layout.base.array_slice_stride_bytes;
    return placement;
  }
  if (!info.memory.mip_address) return placement;
  const uint32_t stored_level = std::min(mip, layout.packed_level);
  const texture_util::TextureGuestLayout::Level& level = layout.mips[stored_level];
  placement.address = info.memory.mip_address + layout.mip_offsets_bytes[stored_level];
  placement.pitch_h = level.row_pitch_bytes >> bytes_per_block_log2;
  placement.pitch_v = level.z_slice_stride_block_rows;
  placement.array_slice_stride_bytes = level.array_slice_stride_bytes;
  if (!placement.pitch_h || !placement.pitch_v) placement.address = 0;
  return placement;
}

bool IsBlockDecoded(xenos::TextureFormat base, bool s3tc) {
  using F = xenos::TextureFormat;
  switch (base) {
    case F::k_DXT1:
    case F::k_DXT2_3:
    case F::k_DXT4_5:
      return !s3tc;
    case F::k_DXT3A:
    case F::k_CTX1:
    case F::k_DXN:
    case F::k_DXT5A:
      return true;
    default:
      return false;
  }
}

}  // namespace

GlesMipPlacement LocateGuestMip(const TextureInfo& info, uint32_t mip) {
  const texture_util::TextureGuestLayout layout = texture_util::GetGuestTextureLayout(
      info.dimension, info.pitch >> 5, info.width + 1, info.height + 1, info.depth + 1,
      info.is_tiled, info.format, info.has_packed_mips, info.memory.base_address != 0,
      info.mip_max_level);
  const MipPlacement placement = LocateMip(info, layout, mip, info.GetMipExtent(mip, true));
  return {placement.address, placement.packed_x, placement.packed_y, placement.pitch_h,
          placement.pitch_v, placement.array_slice_stride_bytes};
}

bool GlesCapture::FindResolved(uint32_t handle, TextureInfo& info) const {
  const auto found = resolved_textures_.find(handle);
  if (found == resolved_textures_.end()) return false;
  info = found->second.info;
  return true;
}

void GlesCapture::ForgetResource(uint32_t handle) {
  buffers_.erase(handle);
  dirty_buffers_.erase(handle);
  textures_.erase(handle);
  dirty_textures_.erase(handle);
  resolved_textures_.erase(handle);
  shaders_.erase(handle);
  packed_depth_views_.erase(handle);
}

void GlesCapture::Observe(CommandType type, const void* command) {
  switch (type) {
    case CommandType::kDeviceCreated:
    case CommandType::kDeviceDestroyed: {
      const auto& device = *static_cast<const DeviceCommand*>(command);
      devices_.erase(device.device);
      break;
    }
    case CommandType::kRegisterShader: {
      const auto& shader = *static_cast<const RegisterShaderCommand*>(command);
      // The hooks send the canonical hash, the one the runtime translator files shaders by.
      shaders_[shader.shader] = {shader.hash, shader.stage};
      break;
    }
    case CommandType::kRegisterVertexDeclaration: {
      const auto& declaration = *static_cast<const RegisterVertexDeclarationCommand*>(command);
      const uint32_t count = std::min(declaration.element_count, kMaximumVertexElementCount);
      declarations_[declaration.declaration] = std::make_shared<const std::vector<VertexElement>>(
          declaration.elements, declaration.elements + count);
      break;
    }
    case CommandType::kSetVertexShader:
    case CommandType::kSetPixelShader: {
      const auto& set = *static_cast<const SetShaderCommand*>(command);
      DeviceState& state = devices_[set.device];
      (type == CommandType::kSetVertexShader ? state.vertex_shader : state.pixel_shader) =
          set.shader;
      break;
    }
    case CommandType::kSetVertexDeclaration: {
      const auto& set = *static_cast<const SetVertexDeclarationCommand*>(command);
      devices_[set.device].declaration = set.declaration;
      break;
    }
    case CommandType::kSetVertexStream: {
      const auto& set = *static_cast<const SetVertexStreamCommand*>(command);
      if (set.stream < kVertexStreamCount) devices_[set.device].streams[set.stream] = set;
      break;
    }
    case CommandType::kSetIndexBuffer: {
      const auto& set = *static_cast<const SetIndexBufferCommand*>(command);
      devices_[set.device].index_buffer = set.buffer;
      break;
    }
    case CommandType::kSetTexture: {
      const auto& set = *static_cast<const SetTextureCommand*>(command);
      if (set.stage < kTextureStageCount) devices_[set.device].textures[set.stage] = set.texture;
      break;
    }
    case CommandType::kResourceUnlock: {
      const auto& unlock = *static_cast<const ResourceUnlockCommand*>(command);
      if (unlock.access == ResourceUnlockAccess::kGuestWrite) {
        dirty_buffers_.insert(unlock.resource);
        dirty_textures_.insert(unlock.resource);
        // The CPU wrote it: no longer what the GPU resolved into it.
        resolved_textures_.erase(unlock.resource);
      }
      break;
    }
    case CommandType::kReleaseResource: {
      ForgetResource(static_cast<const ReleaseResourceCommand*>(command)->resource);
      break;
    }
    case CommandType::kRegisterVirtualResource: {
      // Halo 3's sub_828D9768 reads a resolved D24FS8 texture through an A8R8G8B8 header
      // (d3d_hooks.cpp RegisterPackedDepthView): that header is a packed view of the depth.
      const auto& registration = *static_cast<const RegisterVirtualResourceCommand*>(command);
      if (registration.packed_depth_source && registration.kind == VirtualResourceKind::kTexture &&
          registration.packed_depth_source != registration.resource) {
        packed_depth_views_[registration.resource] = registration.packed_depth_source;
        textures_.erase(registration.resource);
      } else {
        packed_depth_views_.erase(registration.resource);
      }
      break;
    }
    default:
      break;
  }
}

std::shared_ptr<const GlesBufferData> GlesCapture::CaptureBuffer(uint32_t handle) {
  if (!handle) return nullptr;
  const uint8_t* object = memory_->TranslateVirtual<const uint8_t*>(handle);
  if (!object) return nullptr;
  uint32_t flags, address_word, size_word;
  std::memcpy(&flags, object, 4);
  std::memcpy(&address_word, object + kResourceDataOffset, 4);
  std::memcpy(&size_word, object + kResourceSizeOffset, 4);
  flags = __builtin_bswap32(flags);
  address_word = __builtin_bswap32(address_word);
  size_word = __builtin_bswap32(size_word);
  const auto metadata = DecodeNativeBufferMetadata(flags, address_word, size_word);
  if (!metadata || !metadata->HasValidPayload(kMaximumResourcePayloadSize)) return nullptr;
  const uint8_t* data = memory_->TranslateVirtual<const uint8_t*>(metadata->guest_address);
  if (!data) return nullptr;

  // XPORT_GLES_BUFFER_CHECK=draw: compare with guest memory on every draw instead of once a frame
  // (a buffer the title rewrites without an unlock between two passes of the same frame; the
  // Vulkan renderer's xnative_buffer_validation_per_frame is the same trade).
  static const bool every_draw = [] {
    const char* value = std::getenv("XPORT_GLES_BUFFER_CHECK");
    return value && std::string_view(value) == "draw";
  }();
  BufferEntry& entry = buffers_[handle];
  const bool dirty = dirty_buffers_.erase(handle) != 0;
  if (entry.data && entry.data->flags == flags && entry.data->address == metadata->guest_address &&
      entry.data->payload.size() == metadata->guest_size) {
    // Unchanged, already compared this frame and not written through an unlock since: reused.
    if (!every_draw && !dirty && !metadata->guest_locked && entry.validated_frame == frame_) {
      return entry.data;
    }
    if (!std::memcmp(entry.data->payload.data(), data, metadata->guest_size)) {
      entry.validated_frame = frame_;
      return entry.data;
    }
  }
  auto buffer = std::make_shared<GlesBufferData>();
  buffer->handle = handle;
  buffer->flags = flags;
  buffer->address = metadata->guest_address;
  buffer->generation = next_generation_++;
  buffer->endian = size_word & 3u;
  buffer->payload.assign(data, data + metadata->guest_size);
  entry.data = std::move(buffer);
  entry.validated_frame = frame_;
  return entry.data;
}

namespace {

// The guest bytes a conversion reads, copied at capture: the title may reuse the memory before a
// conversion thread gets to it. A read the copy does not cover goes to guest memory, as before.
struct TextureSource {
  memory::Memory* memory = nullptr;
  uint32_t base_address = 0;
  std::vector<uint8_t> base;
  uint32_t mip_address = 0;
  std::vector<uint8_t> mips;

  const uint8_t* Find(uint32_t address, size_t length) const {
    const auto inside = [&](uint32_t start, const std::vector<uint8_t>& bytes) {
      return !bytes.empty() && address >= start &&
             uint64_t(address - start) + length <= bytes.size();
    };
    if (inside(base_address, base)) return base.data() + (address - base_address);
    if (inside(mip_address, mips)) return mips.data() + (address - mip_address);
    return memory->TranslatePhysical<const uint8_t*>(address);
  }
};

void CopyGuestRange(memory::Memory* memory, uint32_t address, uint32_t size, uint32_t& start,
                    std::vector<uint8_t>& out) {
  if (!address || !size || size > kMaximumResourcePayloadSize) return;
  const uint8_t* bytes = memory->TranslatePhysical<const uint8_t*>(address);
  if (!bytes) return;
  start = address;
  out.assign(bytes, bytes + size);
}

// One DXT1-5 / DXT3A block as ETC2 (RGB8A1 for DXT1, else RGBA8), or one DXN / CTX1 / DXT5A
// block as EAC (RG11, R11): decoded, then encoded as graphics_system.cpp's CPU transcode does.
void TranscodeBlock(xenos::TextureFormat base, xenos::Endian endian, const uint8_t* source,
                    uint8_t* out) {
  using F = xenos::TextureFormat;
  if (base == F::k_DXN || base == F::k_CTX1 || base == F::k_DXT5A) {
    uint8_t channels[2][16];
    const uint32_t channel_count = base == F::k_DXT5A ? 1u : 2u;
    if (base == F::k_CTX1) {
      // ConvertTexelCTX1ToR8G8's layout (g0, r0, g1, r1, then 2-bit selectors), integer thirds.
      uint8_t bytes[8];
      texture_conversion::CopySwapBlock(endian, bytes, source, 8);
      const uint32_t selectors = uint32_t(bytes[4]) | (uint32_t(bytes[5]) << 8) |
                                 (uint32_t(bytes[6]) << 16) | (uint32_t(bytes[7]) << 24);
      for (uint32_t c = 0; c < 2; ++c) {
        const uint32_t e0 = bytes[c == 0 ? 1 : 0], e1 = bytes[c == 0 ? 3 : 2];
        const uint32_t palette[4] = {e0, e1, (2 * e0 + e1) / 3, (e0 + 2 * e1) / 3};
        for (uint32_t i = 0; i < 16; ++i) {
          channels[c][i] = uint8_t(palette[(selectors >> (2 * i)) & 3]);
        }
      }
    } else {
      uint8_t texels[16 * 2];
      if (base == F::k_DXN) {
        texture_conversion::ConvertTexelDXNToR8G8(endian, texels, source, 4 * 2);
      } else {
        texture_conversion::ConvertTexelDXT5AToR8(endian, texels, source, 4);
      }
      for (uint32_t c = 0; c < channel_count; ++c) {
        for (uint32_t i = 0; i < 16; ++i) channels[c][i] = texels[i * channel_count + c];
      }
    }
    for (uint32_t c = 0; c < channel_count; ++c) {
      xnative::etc2::EncodeAlphaBlock(channels[c], out + 8 * c);
    }
    return;
  }
  uint8_t texels[16][4];
  switch (base) {
    case F::k_DXT1:
      texture_conversion::ConvertTexelDXT1ToR8G8B8A8(endian, texels, source, 16);
      break;
    case F::k_DXT2_3:
      texture_conversion::ConvertTexelDXT2_3ToR8G8B8A8(endian, texels, source, 16);
      break;
    case F::k_DXT4_5:
      texture_conversion::ConvertTexelDXT4_5ToR8G8B8A8(endian, texels, source, 16);
      break;
    default:  // k_DXT3A
      texture_conversion::ConvertTexelDXT3AToR8G8B8A8(endian, texels, source, 16);
      break;
  }
  if (base == F::k_DXT1) {
    xnative::etc2::EncodeColorBlock(texels, true, out);
  } else {
    uint8_t alpha[16];
    for (uint32_t i = 0; i < 16; ++i) alpha[i] = texels[i][3];
    xnative::etc2::EncodeAlphaBlock(alpha, out);
    xnative::etc2::EncodeColorBlock(texels, false, out + 8);
  }
}

// The texture's mips and layers from the guest's layout into GL's (texture.mips, payload):
// detiled, endian-swapped, and decoded or transcoded for the block formats GL cannot sample.
// texture.gpu_transcode: the transcoded formats' guest blocks only detiled and swapped (the GPU
// transcodes them), in the transcoded layout.
bool FillTexture(GlesTextureData& texture, const TextureSource& source, bool signed_values,
                 bool decode, bool transcode) {
  using F = xenos::TextureFormat;
  const TextureInfo& info = texture.info;
  const F base = GetBaseFormat(info.format);
  const bool raw = transcode && texture.gpu_transcode;
  const FormatInfo* guest_format_info = info.format_info();
  const FormatInfo* host_format_info =
      decode || transcode ? FormatInfo::Get(uint32_t(texture.format.payload_format))
                          : guest_format_info;
  const uint32_t guest_bytes_per_block = guest_format_info->bytes_per_block();
  const uint32_t host_bytes_per_block =
      raw ? guest_bytes_per_block : host_format_info->bytes_per_block();
  const uint32_t guest_bytes_per_block_log2 = rex::log2_floor(guest_bytes_per_block);
  const bool is_3d = info.dimension == xenos::DataDimension::k3D;
  const uint32_t subresource_count = is_3d ? 1 : texture.depth;  // layers (cube: 6)

  const texture_util::TextureGuestLayout layout = texture_util::GetGuestTextureLayout(
      info.dimension, info.pitch >> 5, info.width + 1, info.height + 1, info.depth + 1,
      info.is_tiled, info.format, info.has_packed_mips, info.memory.base_address != 0,
      info.mip_max_level);

  size_t size = 0;
  for (uint32_t mip = texture.first_level; mip <= texture.last_level; ++mip) {
    uint32_t mip_width = 0, mip_height = 0;
    info.GetMipSize(mip, &mip_width, &mip_height);
    const uint32_t mip_depth = is_3d ? std::max((info.depth + 1) >> mip, 1u) : 1u;
    const TextureExtent guest_extent = info.GetMipExtent(mip, true);
    // Blocks copied per row and rows: the visible ones (a decoded block gives block_width x
    // block_height texels).
    const uint32_t block_columns =
        (mip_width + guest_format_info->block_width - 1) / guest_format_info->block_width;
    const uint32_t block_rows =
        (mip_height + guest_format_info->block_height - 1) / guest_format_info->block_height;
    const uint32_t texel_columns = decode ? block_columns * guest_format_info->block_width
                                          : block_columns * host_format_info->block_width;
    const uint32_t texel_rows = decode ? block_rows * guest_format_info->block_height
                                       : block_rows * host_format_info->block_height;
    // Destination: rows of host blocks (decoded: of texels), tightly packed.
    const uint32_t host_columns = decode ? texel_columns : block_columns;
    const uint32_t host_rows = decode ? texel_rows : block_rows;
    const size_t row_bytes = size_t(host_columns) * host_bytes_per_block;
    const size_t slice_bytes = row_bytes * host_rows;
    const size_t subresource_size = slice_bytes * mip_depth;
    if (!subresource_size || subresource_size > kMaximumResourcePayloadSize) return false;

    const MipPlacement placement = LocateMip(info, layout, mip, guest_extent);
    if (!placement.address) return false;

    for (uint32_t layer = 0; layer < subresource_count; ++layer) {
      const size_t offset = rex::round_up(size, size_t(16), false);
      if (offset + subresource_size > kMaximumResourcePayloadSize) return false;
      size = offset + subresource_size;
      texture.payload.resize(size);
      uint8_t* destination = texture.payload.data() + offset;
      const uint32_t layer_address =
          placement.address + layer * placement.array_slice_stride_bytes;
      for (uint32_t z = 0; z < mip_depth; ++z) {
        uint8_t* slice = destination + z * slice_bytes;
        for (uint32_t y = 0; y < block_rows; ++y) {
          const uint32_t source_y = placement.packed_y + y;
          // A linear plain copy moves whole rows (one CopySwapBlock per row).
          if (!info.is_tiled && (raw || (!decode && !transcode && base != F::k_DXT3A))) {
            const int64_t source_offset =
                ((int64_t(z) * placement.pitch_v + source_y) * placement.pitch_h +
                 placement.packed_x)
                << guest_bytes_per_block_log2;
            const size_t row = size_t(block_columns) * host_bytes_per_block;
            const uint8_t* bytes = source.Find(layer_address + uint32_t(source_offset), row);
            if (!bytes) return false;
            texture_conversion::CopySwapBlock(info.endianness, slice + y * row_bytes, bytes, row);
            continue;
          }
          for (uint32_t x = 0; x < block_columns; ++x) {
            const uint32_t source_x = placement.packed_x + x;
            int32_t source_offset;
            if (info.is_tiled) {
              source_offset =
                  is_3d ? texture_util::GetTiledOffset3D(int32_t(source_x), int32_t(source_y),
                                                         int32_t(z), placement.pitch_h,
                                                         placement.pitch_v,
                                                         guest_bytes_per_block_log2)
                        : texture_util::GetTiledOffset2D(int32_t(source_x), int32_t(source_y),
                                                         placement.pitch_h,
                                                         guest_bytes_per_block_log2);
            } else {
              source_offset = int32_t(((z * placement.pitch_v + source_y) * placement.pitch_h +
                                       source_x) *
                                      guest_bytes_per_block);
            }
            if (source_offset < 0) return false;
            // A plain copy's host block is the guest's: one guest block is read either way.
            const uint8_t* block =
                source.Find(layer_address + uint32_t(source_offset), guest_bytes_per_block);
            if (!block) return false;
            if (raw) {
              texture_conversion::CopySwapBlock(
                  info.endianness, slice + size_t(y) * row_bytes + size_t(x) * host_bytes_per_block,
                  block, guest_bytes_per_block);
            } else if (transcode) {
              TranscodeBlock(base, info.endianness, block,
                             slice + size_t(y) * row_bytes + size_t(x) * host_bytes_per_block);
            } else if (decode) {
              // Block to texels: block_width x block_height texels at (x, y) in blocks.
              uint8_t* texels = slice + size_t(y) * guest_format_info->block_height * row_bytes +
                                size_t(x) * guest_format_info->block_width * host_bytes_per_block;
              switch (base) {
                case F::k_DXT1:
                  texture_conversion::ConvertTexelDXT1ToR8G8B8A8(info.endianness, texels, block,
                                                                 row_bytes);
                  break;
                case F::k_DXT2_3:
                  texture_conversion::ConvertTexelDXT2_3ToR8G8B8A8(info.endianness, texels,
                                                                   block, row_bytes);
                  break;
                case F::k_DXT4_5:
                  texture_conversion::ConvertTexelDXT4_5ToR8G8B8A8(info.endianness, texels,
                                                                   block, row_bytes);
                  break;
                case F::k_DXT3A:
                  texture_conversion::ConvertTexelDXT3AToR8G8B8A8(info.endianness, texels, block,
                                                                  row_bytes);
                  break;
                case F::k_CTX1:
                  texture_conversion::ConvertTexelCTX1ToR8G8(info.endianness, texels, block,
                                                             row_bytes);
                  break;
                case F::k_DXN:
                  texture_conversion::ConvertTexelDXNToR8G8(info.endianness, texels, block,
                                                            row_bytes);
                  break;
                default:  // k_DXT5A
                  texture_conversion::ConvertTexelDXT5AToR8(info.endianness, texels, block,
                                                            row_bytes);
                  break;
              }
            } else {
              texture_conversion::CopySwapBlock(
                  info.endianness, slice + size_t(y) * row_bytes + size_t(x) * host_bytes_per_block,
                  block, host_bytes_per_block);
            }
          }
        }
      }
      if (base == F::k_4_4_4_4) {
        // Nibbles rotated left by 4 (graphics_system.cpp, Xenia's XeR4G4B4A4ToB4G4R4A4).
        for (size_t i = 0; i + 2 <= subresource_size; i += 2) {
          uint16_t texel;
          std::memcpy(&texel, destination + i, 2);
          texel = uint16_t((texel << 4) | (texel >> 12));
          std::memcpy(destination + i, &texel, 2);
        }
      }
      // 16-bit fixed point (no 16-bit normalized formats in GLES 3.2): each word as a half float
      // with the value the console's sampler returns. Normalized: unsigned / 65535, signed /
      // 32767 (at least -1); _EXPAND: the integer itself.
      const bool fixed16 = base == F::k_16 || base == F::k_16_16 || base == F::k_16_16_16_16;
      const bool expand16 = base == F::k_16_EXPAND || base == F::k_16_16_EXPAND ||
                            base == F::k_16_16_16_16_EXPAND;
      if (fixed16 || expand16) {
        for (size_t i = 0; i + 2 <= subresource_size; i += 2) {
          uint16_t word;
          std::memcpy(&word, destination + i, 2);
          float value;
          if (signed_values) {
            const float integer = float(int16_t(word));
            value = expand16 ? integer : std::max(integer / 32767.0f, -1.0f);
          } else {
            value = expand16 ? float(word) : float(word) / 65535.0f;
          }
          const _Float16 half = _Float16(std::min(value, 65504.0f));
          std::memcpy(destination + i, &half, 2);
        }
      }
      GlesTextureData::Mip level;
      level.level = mip;
      level.layer = layer;
      level.width = mip_width;
      level.height = info.dimension == xenos::DataDimension::k1D ? 1 : mip_height;
      level.depth = mip_depth;
      level.row_length = decode ? texel_columns : block_columns * host_format_info->block_width;
      level.image_height = decode ? texel_rows : block_rows * host_format_info->block_height;
      level.offset = offset;
      level.size = subresource_size;
      level.source_pitch = host_columns;  // raw: detiled already
      texture.mips.push_back(level);
    }
  }
  return true;
}

// gpu_transcode without the detiling: the guest's bytes as payload (base range, then the mip range
// at a 16-byte boundary) and where each level's blocks are in it, for the GPU to detile, swap and
// transcode. False (nothing changed) when a level does not start inside the copied ranges.
bool PlanGuestLayout(GlesTextureData& texture, TextureSource& source) {
  const TextureInfo& info = texture.info;
  const FormatInfo* format_info = info.format_info();
  if (info.dimension == xenos::DataDimension::k3D || format_info->block_width != 4 ||
      format_info->block_height != 4) {
    return false;
  }
  const texture_util::TextureGuestLayout layout = texture_util::GetGuestTextureLayout(
      info.dimension, info.pitch >> 5, info.width + 1, info.height + 1, info.depth + 1,
      info.is_tiled, info.format, info.has_packed_mips, info.memory.base_address != 0,
      info.mip_max_level);
  const size_t mip_start = rex::round_up(source.base.size(), size_t(16), false);
  const auto locate = [&](uint32_t address, size_t& offset) {
    if (!source.base.empty() && address >= source.base_address &&
        address - source.base_address < source.base.size()) {
      offset = address - source.base_address;
      return true;
    }
    if (!source.mips.empty() && address >= source.mip_address &&
        address - source.mip_address < source.mips.size()) {
      offset = mip_start + (address - source.mip_address);
      return true;
    }
    return false;
  };
  std::vector<GlesTextureData::Mip> mips;
  for (uint32_t mip = texture.first_level; mip <= texture.last_level; ++mip) {
    uint32_t mip_width = 0, mip_height = 0;
    info.GetMipSize(mip, &mip_width, &mip_height);
    const MipPlacement placement = LocateMip(info, layout, mip, info.GetMipExtent(mip, true));
    if (!placement.address) return false;
    const uint32_t block_columns = (mip_width + 3) / 4, block_rows = (mip_height + 3) / 4;
    for (uint32_t layer = 0; layer < texture.depth; ++layer) {
      GlesTextureData::Mip level;
      if (!locate(placement.address + layer * placement.array_slice_stride_bytes, level.offset) ||
          level.offset % 4) {
        return false;
      }
      level.level = mip;
      level.layer = layer;
      level.width = mip_width;
      level.height = info.dimension == xenos::DataDimension::k1D ? 1 : mip_height;
      level.row_length = block_columns * 4;
      level.image_height = block_rows * 4;
      level.source_pitch = placement.pitch_h;
      level.packed_x = placement.packed_x;
      level.packed_y = placement.packed_y;
      level.tiled = info.is_tiled;
      mips.push_back(level);
    }
  }
  texture.mips = std::move(mips);
  texture.source_endian = info.endianness;
  texture.payload = std::move(source.base);
  texture.payload.resize(mip_start);
  texture.payload.insert(texture.payload.end(), source.mips.begin(), source.mips.end());
  return true;
}

}  // namespace

void GlesTranscodeBlock(xenos::TextureFormat base, const uint8_t* block, uint8_t* out) {
  TranscodeBlock(base, xenos::Endian::kNone, block, out);
}

GlesCapture::GlesCapture(memory::Memory* memory, bool s3tc,
                         std::shared_ptr<GlesMemExportRanges> ranges)
    : memory_(memory), s3tc_(s3tc), memexport_ranges_(std::move(ranges)) {
  if (const char* value = std::getenv("XPORT_GLES_ETC2"); value && *value == '0') etc2_ = false;
  if (const char* value = std::getenv("XPORT_GLES_GPU_TEXTURES"); value && *value == '0') {
    gpu_transcode_ = false;
  }
  uint32_t threads = 2;
  if (const char* value = std::getenv("XPORT_GLES_TEXTURE_THREADS"); value && *value) {
    threads = uint32_t(std::clamp(std::atoi(value), 0, 8));
  }
  for (uint32_t i = 0; i < threads; ++i) workers_.emplace_back([this] { WorkerMain(); });
  REXLOG_INFO("gles: textures converted on {} thread(s), block formats {}", threads,
              !etc2_          ? "decoded"
              : gpu_transcode_ ? "transcoded to ETC2/EAC on the GPU"
                               : "transcoded to ETC2/EAC");
}

GlesCapture::~GlesCapture() {
  {
    std::lock_guard lock(work_mutex_);
    work_stop_ = true;
  }
  work_condition_.notify_all();
  for (std::thread& worker : workers_) {
    if (worker.joinable()) worker.join();
  }
}

void GlesCapture::WorkerMain() {
#ifdef __ANDROID__
  pthread_setname_np(pthread_self(), "XpGlesTexture");
#endif
  while (true) {
    std::function<void()> job;
    {
      std::unique_lock lock(work_mutex_);
      work_condition_.wait(lock, [this] { return work_stop_ || !work_.empty(); });
      // Stopping: what is queued is still converted (a render thread may wait for it).
      if (work_.empty()) return;
      job = std::move(work_.front());
      work_.pop_front();
    }
    job();
  }
}

std::shared_ptr<const GlesTextureData> GlesCapture::ConvertTexture(uint32_t handle,
                                                                   const TextureInfo& info,
                                                                   bool signed_values) {
  using F = xenos::TextureFormat;
  if (info.dimension != xenos::DataDimension::k1D &&
      info.dimension != xenos::DataDimension::k2DOrStacked &&
      info.dimension != xenos::DataDimension::k3D &&
      info.dimension != xenos::DataDimension::kCube) {
    return nullptr;
  }
  const F base = GetBaseFormat(info.format);
  const bool is_3d = info.dimension == xenos::DataDimension::k3D;
  GlesTextureFormat gl_format = GetTextureFormat(info.format, s3tc_, etc2_ && !is_3d);
  if (signed_values && base == F::k_8_8) {
    // V8U8 signed bump/normal maps (Halo 3/4): match Vulkan's VK_FORMAT_R8G8_SNORM.
    gl_format.internal_format = GL_RG8_SNORM;
    gl_format.format = GL_RG;
    gl_format.type = GL_BYTE;
  }
  if (!gl_format.internal_format || gl_format.depth) return nullptr;
  if (!info.memory.base_address && !(info.mip_min_level > 0 && info.memory.mip_address)) {
    return nullptr;
  }
  const FormatInfo* guest_format_info = info.format_info();
  const bool transcode = IsTranscodedFormat(gl_format.internal_format);
  const bool decode = !transcode && IsBlockDecoded(base, s3tc_);
  const FormatInfo* host_format_info =
      decode || transcode ? FormatInfo::Get(uint32_t(gl_format.payload_format))
                          : guest_format_info;
  if (!guest_format_info || !host_format_info) return nullptr;
  const uint32_t guest_bytes_per_block = guest_format_info->bytes_per_block();
  const uint32_t host_bytes_per_block = host_format_info->bytes_per_block();
  if (!guest_bytes_per_block || !host_bytes_per_block || !rex::is_pow2(guest_bytes_per_block)) {
    return nullptr;
  }

  auto texture = std::make_shared<GlesTextureData>();
  texture->handle = handle;
  texture->info = info;
  texture->format = gl_format;
  texture->gpu_transcode = transcode && gpu_transcode_;
  const uint32_t layers = info.dimension == xenos::DataDimension::kCube ? 6
                          : info.is_stacked                            ? info.depth + 1
                                                                       : 1;
  texture->target = is_3d                                              ? GL_TEXTURE_3D
                    : info.dimension == xenos::DataDimension::kCube    ? GL_TEXTURE_CUBE_MAP
                    // A stack of one layer: a plain 2D texture (what the shaders' 2D fetch takes).
                    : info.is_stacked && info.depth > 0               ? GL_TEXTURE_2D_ARRAY
                                                                       : GL_TEXTURE_2D;
  texture->width = info.width + 1;
  texture->height = info.dimension == xenos::DataDimension::k1D ? 1 : info.height + 1;
  texture->depth = is_3d ? info.depth + 1 : layers;
  texture->first_level = info.mip_min_level;
  texture->last_level = std::max(info.mip_min_level, info.mip_max_level);
  texture->generation = next_generation_++;

  // The guest bytes now (cheap), the conversion on a worker (or here without workers).
  auto source = std::make_shared<TextureSource>();
  source->memory = memory_;
  CopyGuestRange(memory_, info.memory.base_address, info.memory.base_size, source->base_address,
                 source->base);
  CopyGuestRange(memory_, info.memory.mip_address, info.memory.mip_size, source->mip_address,
                 source->mips);
  const auto convert = [texture, source, signed_values, decode, transcode]() {
    // On the GPU: only located here (the guest's bytes are the payload).
    if (texture->gpu_transcode && PlanGuestLayout(*texture, *source)) return true;
    if (FillTexture(*texture, *source, signed_values, decode, transcode)) return true;
    static std::atomic<uint32_t> reports{0};
    if (reports.fetch_add(1, std::memory_order_relaxed) < 32) {
      REXLOG_WARN("gles: texture {:08X} not converted (format {} {}x{} dimension {} base {:08X})",
                  texture->handle, uint32_t(texture->info.format), texture->width,
                  texture->height, uint32_t(texture->info.dimension),
                  texture->info.memory.base_address);
    }
    texture->payload.clear();
    texture->mips.clear();
    return false;
  };
  if (workers_.empty()) {
    if (!convert()) return nullptr;
    return texture;
  }
  texture->conversion = std::make_shared<GlesTextureData::Conversion>();
  {
    std::lock_guard lock(work_mutex_);
    work_.push_back([texture, convert] {
      const bool ok = convert();
      {
        std::lock_guard done_lock(texture->conversion->mutex);
        texture->conversion->done = true;
        texture->conversion->ok = ok;
      }
      texture->conversion->condition.notify_all();
    });
  }
  work_condition_.notify_one();
  return texture;
}

uint64_t GlesCapture::TextureSignature(const TextureInfo& info) const {
  // 16 samples of 64 bytes over the base level and 16 over the mips (all of a smaller range),
  // as graphics_system.cpp SampleGuestTextureSignature.
  uint64_t hash = 0;
  const auto sample = [&](uint32_t address, uint32_t size) {
    if (!address || !size) return;
    const uint8_t* bytes = memory_->TranslatePhysical<const uint8_t*>(address);
    if (!bytes) return;
    if (size <= 16 * 64) {
      hash = XXH3_64bits_withSeed(bytes, size, hash);
      return;
    }
    const uint32_t step = (size - 64) / 15;
    for (uint32_t i = 0; i < 16; ++i) {
      hash = XXH3_64bits_withSeed(bytes + size_t(i) * step, 64, hash);
    }
  };
  sample(info.memory.base_address, info.memory.base_size);
  sample(info.memory.mip_address, info.memory.mip_size);
  return hash;
}

std::shared_ptr<const GlesTextureData> GlesCapture::CaptureTexture(
    uint32_t handle, const xenos::xe_gpu_texture_fetch_t& fetch) {
  if (!handle || fetch.type != xenos::FetchConstantType::kTexture) return nullptr;
  const std::array<uint32_t, 6> key = ImageKey(fetch);
  TextureEntry& entry = textures_[handle];
  const bool dirty = dirty_textures_.erase(handle) != 0;
  if (entry.data && !dirty && entry.image_key == key) {
    if (entry.checked_frame == frame_) return entry.data;
    entry.checked_frame = frame_;
    if (TextureSignature(entry.data->info) == entry.signature) return entry.data;
    // Rewritten without an unlock: converted again below.
  }
  TextureInfo info{};
  if (!TextureInfo::Prepare(fetch, &info)) return nullptr;
  auto texture = ConvertTexture(handle, info, fetch.sign_x == xenos::TextureSign::kSigned);
  if (!texture) {
    static std::atomic<uint32_t> reports{0};
    if (reports.fetch_add(1, std::memory_order_relaxed) < 32) {
      REXLOG_WARN("gles: texture {:08X} not captured (format {} {}x{} dimension {} base {:08X} key {:016X})",
                  handle, uint32_t(info.format), info.width + 1, info.height + 1,
                  uint32_t(info.dimension), info.memory.base_address, ImageHash(fetch));
    }
    textures_.erase(handle);
    return nullptr;
  }
  entry.data = std::move(texture);
  entry.image_key = key;
  entry.signature = TextureSignature(info);
  entry.checked_frame = frame_;
  return entry.data;
}

void GlesCapture::CaptureTextures(std::span<const uint8_t> device, const DeviceState& state,
                                  uint32_t stage_mask, GlesDrawPacket& packet) {
  for (uint32_t stage = 0; stage < kTextureStageCount; ++stage) {
    if (!(stage_mask & (1u << stage))) continue;
    uint32_t handle = state.textures[stage];
    GlesTextureBinding& binding = packet.textures[stage];
    binding.fetch = ReadFetch(device, stage);
    const xenos::xe_gpu_texture_fetch_t& fetch = binding.fetch;
    if (!handle) {
      // Halo 3 reaches some textures only through fetch constants it writes itself (the device's
      // slot stays 0), as graphics_system.cpp does for it: the light passes' albedo and normal
      // buffers (stages 10 and 11, resolves: bound below through resolved_by_base_) and bitmaps
      // from the disc (terrain and rock lightmaps on stages 12-13, the water's wave mask). Those
      // are captured under a key of their own, odd so it is never a guest object's address (base
      // and format: another texture there gets another key). Without them the stage read the null
      // image: a black world.
      const uint32_t base = fetch.dword_1 & 0x1FFFF000u;
      if ((fetch.dword_0 & 3u) != 2u || !base) continue;
      const uint32_t format = fetch.dword_1 & 0x3Fu;
      // A depth with no resolve at that memory has nothing to read.
      if ((format == 22 || format == 23) && !resolved_by_base_.count(base)) continue;
      // The key: below, the latest resolve into that memory is bound (resolved_by_base_), and
      // only without one is the memory captured.
      handle = 0xE0000001u | (((base >> 12) & 0x1FFFFu) << 7) | (format << 1);
    }
    TextureInfo info{};
    if (fetch.type != xenos::FetchConstantType::kTexture || !TextureInfo::Prepare(fetch, &info)) {
      continue;
    }
    const uint32_t physical_base = fetch.dword_1 & 0x1FFFF000u;
    // A packed depth view of a resolved depth texture of its size: the renderer packs the depth.
    const auto view = packed_depth_views_.find(handle);
    const auto view_source =
        view != packed_depth_views_.end() ? resolved_textures_.find(view->second)
                                          : resolved_textures_.end();
    const bool view_source_is_depth =
        view_source != resolved_textures_.end() &&
        (GetBaseFormat(view_source->second.format) == xenos::TextureFormat::k_24_8 ||
         GetBaseFormat(view_source->second.format) == xenos::TextureFormat::k_24_8_FLOAT) &&
        (view_source->second.info.memory.base_address & 0x1FFFF000u) == physical_base;
    // A texture a resolve wrote (and the CPU has not written since): the GPU's image.
    auto resolved = resolved_textures_.find(handle);
    if (resolved != resolved_textures_.end() &&
        (resolved->second.info.memory.base_address & 0x1FFFF000u) != physical_base) {
      resolved = resolved_textures_.end();
    }
    uint32_t resolved_handle = handle;
    if (resolved == resolved_textures_.end()) {
      // Never resolved through this handle: the latest resolve into the same memory, of the same
      // size and layout, through another header (graphics_system.cpp's Halo 3 depth and colour
      // aliases): the GPU's image, sampled in the resolve's own format.
      const auto alias = resolved_by_base_.find(physical_base);
      if (alias != resolved_by_base_.end() && alias->second.handle != handle &&
          frame_ - alias->second.frame <= 300 && alias->second.size_word == fetch.dword_2 &&
          CanonicalLayout(alias->second.format) == CanonicalLayout(fetch.dword_1 & 0x3Fu)) {
        const auto candidate = resolved_textures_.find(alias->second.handle);
        if (candidate != resolved_textures_.end()) {
          resolved = candidate;
          resolved_handle = alias->second.handle;
          binding.fetch.dword_1 = (binding.fetch.dword_1 & ~0x3Fu) | alias->second.format;
        }
      }
    }
    if (view_source_is_depth && view_source->second.width == info.width + 1 &&
        view_source->second.height == info.height + 1 &&
        GetBaseFormat(info.format) == xenos::TextureFormat::k_8_8_8_8) {
      binding.packed_depth_source = view->second;
    } else if (resolved != resolved_textures_.end() && resolved->second.width == info.width + 1 &&
               resolved->second.height == info.height + 1) {
      binding.resolved_handle = resolved_handle;
    } else {
      binding.data = CaptureTexture(handle, fetch);
      if (!binding.data) continue;
    }
    // The fetch helpers' flags (graphics_system.cpp, tools/shaders/xenos_shader_common.h).
    uint32_t flags = stage;
    if (fetch.sign_x == xenos::TextureSign::kGamma || fetch.sign_y == xenos::TextureSign::kGamma ||
        fetch.sign_z == xenos::TextureSign::kGamma) {
      flags |= 0x80000000u;
    }
    const xenos::TextureSign signs[4] = {fetch.sign_x, fetch.sign_y, fetch.sign_z, fetch.sign_w};
    uint32_t biased = 0;
    for (uint32_t component = 0; component < 4; ++component) {
      const uint32_t source = (uint32_t(fetch.swizzle) >> (3 * component)) & 7u;
      if (source < 4 && signs[source] == xenos::TextureSign::kUnsignedBiased) {
        biased |= 1u << component;
      }
    }
    flags |= biased << 24;
#if XPORT_TITLE_ID == 0x4D530919
    // Xcompiler (Halo 4, 2026-11-25): bits 18-23, the fetch constant's exp_adjust (as the Vulkan
    // renderer; xenosGammaFetch scales the value by 2^exp): the FXAA pass's 0/-1/-2 and +3 elsewhere.
    if (const int32_t exp_adjust = int32_t(fetch.exp_adjust); exp_adjust != 0) {
      flags |= (uint32_t(exp_adjust) & 0x3Fu) << 18;
    }
#endif
    const bool is_3d = info.dimension == xenos::DataDimension::k3D;
    if (info.dimension == xenos::DataDimension::k1D ||
        (info.dimension == xenos::DataDimension::k2DOrStacked && !info.is_stacked)) {
      flags |= 0x10000000u;
    } else if (is_3d) {
      flags |= 0x20000000u;
    }
    binding.sampler_flags = flags;
    const float width = float(info.width + 1);
    const float height = float(info.dimension == xenos::DataDimension::k1D ? 1 : info.height + 1);
    const float depth = float(is_3d || info.is_stacked ? info.depth + 1 : 1);
    binding.texture_info = {1.0f / width, 1.0f / height, 1.0f / depth, depth};
    if (info.dimension == xenos::DataDimension::kCube) {
      binding.texture_info = {1.0f, 1.0f, 1.0f, 1.0f};
    }
  }
}

void GlesCapture::CaptureComputedFetches(std::span<const uint8_t> device,
                                         const uint32_t (&slots)[3], GlesDrawPacket& packet) {
  // Once a frame: ranges unused for 120 frames go (all of them past 512, as graphics_system.cpp).
  if (computed_fetch_memo_frame_ != frame_) {
    if (computed_fetch_memo_.size() > 512) {
      computed_fetch_memo_.clear();
    } else {
      std::erase_if(computed_fetch_memo_, [this](const auto& entry) {
        return frame_ - entry.second.last_used_frame > 120;
      });
    }
    computed_fetch_memo_frame_ = frame_;
  }
  for (uint32_t slot = 0; slot < 96; ++slot) {
    if (!(slots[slot / 32] & (1u << (slot % 32)))) continue;
    const uint32_t dword_0 = LoadGuestWord(device, kTextureFetchBase + slot * 8);
    const uint32_t dword_1 = LoadGuestWord(device, kTextureFetchBase + slot * 8 + 4);
    const uint32_t address = dword_0 & 0x1FFFFFFCu;
    const uint32_t size = ((dword_1 >> 2) & 0xFFFFFFu) * 4;
    if ((dword_0 & 3u) != 3u || !address || !size || size > (64u << 20)) continue;
    if (memexport_ranges_ && memexport_ranges_->Contains(address, size)) {
      packet.computed_fetches.push_back({slot, dword_1 & 3u, address, size, nullptr});
      continue;
    }
    const uint8_t* source = memory_->TranslatePhysical<const uint8_t*>(address);
    if (!source) continue;
    // Compared with the last copy on every draw (the title may rewrite the range between two
    // draws), copied only when it changed.
    ComputedFetchMemo& memo = computed_fetch_memo_[(uint64_t(address) << 32) | size];
    if (!memo.data || std::memcmp(memo.data->data(), source, size) != 0) {
      memo.data = std::make_shared<const std::vector<uint8_t>>(source, source + size);
    }
    memo.last_used_frame = frame_;
    packet.computed_fetches.push_back({slot, dword_1 & 3u, address, size, memo.data});
  }
}

std::shared_ptr<const std::vector<uint8_t>> GlesCapture::CaptureConstants(
    std::span<const uint8_t> device, uint32_t offset, uint32_t size, uint64_t dirty_word,
    std::shared_ptr<const std::vector<uint8_t>>& last) {
  if (last && last->size() == size && !dirty_word) return last;
  auto constants = std::make_shared<std::vector<uint8_t>>(size);
  // Big-endian float registers to host order: what the shaders' XcConstant reads.
  for (uint32_t i = 0; i + 4 <= size; i += 4) {
    const uint32_t word = LoadGuestWord(device, offset + i);
    std::memcpy(constants->data() + i, &word, 4);
  }
#if (XPORT_TITLE_ID == 0x4D5307E6)
  if (offset == kPixelConstantsOffset && size >= 112 * 16) {
    float c108[4], c109[4];
    std::memcpy(c108, constants->data() + 108 * 16, sizeof(c108));
    std::memcpy(c109, constants->data() + 109 * 16, sizeof(c109));
    // sub_8216CEC0 writes each predicated tile's origin into PS c108 (0, 160, 320, 480) and its
    // inverse height (1/160) into PS c109. BeginTiling collapsed the four 1152x160 tiles into one
    // full-screen 1152x640 target, so the collapsed tile origin is (0, 0) and height is 640.
    if (c108[0] == 0.0f && (c108[1] == 160.0f || c108[1] == 320.0f || c108[1] == 480.0f) &&
        c108[2] == 0.0f && c108[3] == 0.0f) {
      c108[1] = 0.0f;
      std::memcpy(constants->data() + 108 * 16, c108, sizeof(c108));
      if (c109[1] == 1.0f / 160.0f) {
        c109[1] = 1.0f / 640.0f;
        c109[3] = 0.5f / 640.0f;
        std::memcpy(constants->data() + 109 * 16, c109, sizeof(c109));
      }
    }
  }
#endif
  last = constants;
  return last;
}

xnative::SurfaceDescriptor GlesCapture::ReadSurface(uint32_t handle) const {
  if (!handle) return {};
  return ReadSurfaceDescriptor(memory_->TranslateVirtual<const uint8_t*>(handle), handle);
}

void GlesCapture::ReadTargets(std::span<const uint8_t> device,
                              std::array<SurfaceDescriptor, kRenderTargetCount>& targets,
                              SurfaceDescriptor& depth) const {
  for (uint32_t i = 0; i < kRenderTargetCount; ++i) {
    targets[i] = ReadSurface(LoadGuestWord(device, kRenderTargetOffset + i * 4));
  }
  depth = ReadSurface(LoadGuestWord(device, kDepthStencilOffset));
}

std::unique_ptr<GlesDrawPacket> GlesCapture::CaptureDraw(CommandType type, const void* command,
                                                         std::vector<uint8_t> up_payload) {
  uint32_t device_address = 0;
  const NativeDirtyState* dirty = nullptr;
  auto packet = std::make_unique<GlesDrawPacket>();
  packet->type = type;
  if (type == CommandType::kDrawPrimitive) {
    const auto& draw = *static_cast<const DrawPrimitiveCommand*>(command);
    device_address = draw.device;
    dirty = &draw.dirty_state;
    packet->primitive_type = draw.primitive_type;
    packet->start_vertex = draw.start_vertex;
    packet->vertex_count = draw.vertex_count;
  } else if (type == CommandType::kDrawPrimitiveUp) {
    const auto& draw = *static_cast<const DrawPrimitiveUpCommand*>(command);
    device_address = draw.device;
    dirty = &draw.dirty_state;
    packet->primitive_type = draw.primitive_type;
    packet->vertex_count = draw.vertex_count;
    packet->up_stride = draw.stride;
    packet->up_payload = std::move(up_payload);
  } else {
    const auto& draw = *static_cast<const DrawIndexedPrimitiveCommand*>(command);
    device_address = draw.device;
    dirty = &draw.dirty_state;
    packet->primitive_type = draw.primitive_type;
    packet->base_vertex = draw.base_vertex;
    packet->start_index = draw.start_index;
    packet->index_count = draw.index_count;
    packet->primitive_restart = draw.primitive_restart_enabled != 0;
    packet->primitive_restart_index = draw.primitive_restart_index;
  }
  const uint8_t* device_memory = DeviceBytes(memory_, device_address);
  if (!device_memory) return nullptr;
  const std::span<const uint8_t> device(device_memory, xd3d::kDeviceSize);
  DeviceState& state = devices_[device_address];
  state.dirty_vertex_constants |= dirty ? dirty->words[0] : UINT64_MAX;
  state.dirty_pixel_constants |= dirty ? dirty->words[1] : UINT64_MAX;
  // XPORT_GLES_CONSTANTS_ALWAYS=1 (diagnostic): both banks read again at every draw.
  static const bool constants_always = [] {
    const char* value = std::getenv("XPORT_GLES_CONSTANTS_ALWAYS");
    return value && *value == '1';
  }();
  if (constants_always) {
    state.dirty_vertex_constants = state.dirty_pixel_constants = UINT64_MAX;
  }

  // Shaders: by their registered hashes. One the translator has not finished (or failed) leaves
  // the draw out, as the Vulkan renderer does while its pipeline compiles.
  const auto vertex = shaders_.find(state.vertex_shader);
  if (vertex == shaders_.end()) return nullptr;
  packet->vertex_shader_hash = vertex->second.hash;
  const RuntimeShader* vertex_shader = FindRuntimeShader(packet->vertex_shader_hash);
  if (!vertex_shader) return nullptr;
  packet->vertex_spec_mask = vertex_shader->entry.specConstantsMask;
  uint32_t texture_mask = vertex_shader->entry.usedTextureMask;
  const uint32_t* fetch_slots = vertex_shader->entry.vertexFetchSlots;
  packet->computed_fetch = fetch_slots[0] || fetch_slots[1] || fetch_slots[2];
  if (state.pixel_shader) {
    const auto pixel = shaders_.find(state.pixel_shader);
    if (pixel == shaders_.end()) return nullptr;
    packet->pixel_shader_hash = pixel->second.hash;
    const RuntimeShader* pixel_shader = FindRuntimeShader(packet->pixel_shader_hash);
    if (!pixel_shader) return nullptr;
    packet->pixel_spec_mask = pixel_shader->entry.specConstantsMask;
    texture_mask |= pixel_shader->entry.usedTextureMask;
  }

  packet->vertex_constants = CaptureConstants(device, kVertexConstantsOffset, kVertexConstantsSize,
                                              state.dirty_vertex_constants, state.vertex_constants);
  state.dirty_vertex_constants = 0;
  packet->pixel_constants = CaptureConstants(device, kPixelConstantsOffset, kPixelConstantsSize,
                                             state.dirty_pixel_constants, state.pixel_constants);
  state.dirty_pixel_constants = 0;
  packet->booleans = {LoadGuestWord(device, kVertexBooleansOffset),
                      LoadGuestWord(device, kPixelBooleansOffset),
                      LoadGuestWord(device, kVertexBooleansHighOffset),
                      LoadGuestWord(device, kPixelBooleansHighOffset)};
  for (uint32_t loop = 0; loop < kLoopConstantCount; ++loop) {
    packet->loop_constants[loop] = LoadGuestWord(device, kLoopConstantsOffset + loop * 4);
  }
  packet->fixed = DecodeFixedState(device);

  if (const auto declaration = declarations_.find(state.declaration);
      declaration != declarations_.end()) {
    packet->declaration = declaration->second;
  }
  if (type != CommandType::kDrawPrimitiveUp && packet->declaration) {
    uint32_t streams_used = 0;
    for (const VertexElement& element : *packet->declaration) {
      if (element.stream < kVertexStreamCount) streams_used |= 1u << element.stream;
    }
    for (uint32_t stream = 0; stream < kVertexStreamCount; ++stream) {
      if (!(streams_used & (1u << stream))) continue;
      const SetVertexStreamCommand& set = state.streams[stream];
      packet->streams[stream] = {CaptureBuffer(set.buffer), set.offset, set.stride};
    }
  }
  if (type == CommandType::kDrawIndexedPrimitive) {
    packet->index_buffer = CaptureBuffer(state.index_buffer);
    if (!packet->index_buffer) return nullptr;
    packet->index32 = (packet->index_buffer->flags & kIndex32Flag) != 0;
  }
  if (packet->computed_fetch) {
    const uint32_t slots[3] = {fetch_slots[0], fetch_slots[1], fetch_slots[2]};
    CaptureComputedFetches(device, slots, *packet);
  }
  CaptureTextures(device, state, texture_mask, *packet);
  ReadTargets(device, packet->render_targets, packet->depth_stencil);
  return packet;
}

std::unique_ptr<GlesClearPacket> GlesCapture::CaptureClear(const ClearCommand& clear) {
  DeviceState& state = devices_[clear.device];
  state.dirty_vertex_constants |= clear.dirty_state.words[0];
  state.dirty_pixel_constants |= clear.dirty_state.words[1];
  const uint8_t* device_memory = DeviceBytes(memory_, clear.device);
  if (!device_memory) return nullptr;
  const std::span<const uint8_t> device(device_memory, xd3d::kDeviceSize);
  auto packet = std::make_unique<GlesClearPacket>();
  packet->clear = clear;
  ReadTargets(device, packet->render_targets, packet->depth_stencil);
  packet->fixed = DecodeFixedState(device);
  return packet;
}

std::unique_ptr<GlesResolvePacket> GlesCapture::CaptureResolve(const ResolveCommand& resolve) {
  auto packet = std::make_unique<GlesResolvePacket>();
  packet->resolve = resolve;
  if (resolve.destination_texture) {
    xenos::xe_gpu_texture_fetch_t fetch{};
    std::memcpy(&fetch, resolve.destination_fetch, sizeof(fetch));
    if (fetch.type == xenos::FetchConstantType::kTexture &&
        TextureInfo::Prepare(fetch, &packet->destination)) {
      packet->destination_valid = true;
      resolved_textures_[resolve.destination_texture] = {
          packet->destination.format, packet->destination.width + 1,
          packet->destination.height + 1, packet->destination};
      // The guest bytes are stale now: a later CPU capture would read the old image.
      textures_.erase(resolve.destination_texture);
      resolved_by_base_[fetch.dword_1 & 0x1FFFF000u] = {resolve.destination_texture,
                                                     fetch.dword_1 & 0x3Fu, fetch.dword_2, frame_};
      static std::unordered_set<uint32_t> reported;  // once per destination (producer thread)
      if (reported.size() < 128 && reported.insert(resolve.destination_texture).second) {
        REXLOG_INFO("gles: resolve into {:08X} (format {} {}x{} base {:08X} key {:016X}, flags {:#x})",
                    resolve.destination_texture, uint32_t(packet->destination.format),
                    packet->destination.width + 1, packet->destination.height + 1,
                    packet->destination.memory.base_address, ImageHash(fetch), resolve.flags);
      }
    }
  }
  return packet;
}

}  // namespace rex::graphics::gles
