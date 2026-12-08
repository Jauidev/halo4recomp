#pragma once

// The OpenGL ES renderer's producer side (rex_gles): what each title command needs from guest
// memory, copied while the game's thread is still in the D3D call (the title reuses that memory
// right after). Called under GlesGraphicsSystem's submit lock only, in command order.
//
// Buffers and textures are captured once and reused while the guest has not written them
// (ResourceUnlock marks them dirty; a buffer is also compared with guest memory once per frame,
// and on every draw while the guest keeps it locked). The render thread only ever sees immutable
// captures (shared_ptr<const ...>).

#include <array>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <GLES3/gl32.h>

#include <rex/graphics/pipeline/texture/info.h>
#include <rex/graphics/xnative/title_commands.h>

#include "gles_device.h"
#include "gles_formats.h"

namespace rex::memory {
class Memory;
}

namespace rex::graphics::gles {

struct GlesBufferData {
  uint32_t handle = 0;
  uint32_t flags = 0;
  uint32_t address = 0;
  uint64_t generation = 0;
  uint32_t endian = 0;              // the fetch size word's low bits (computed fetch)
  std::vector<uint8_t> payload;     // the guest bytes (big-endian), as captured
};

struct GlesTextureData {
  uint32_t handle = 0;
  uint64_t generation = 0;
  TextureInfo info{};
  GlesTextureFormat format{};
  GLenum target = GL_TEXTURE_2D;
  uint32_t width = 1, height = 1, depth = 1;  // depth: layers (array, cube: 6) or 3D depth
  uint32_t first_level = 0, last_level = 0;
  struct Mip {
    uint32_t level = 0, layer = 0;
    uint32_t width = 0, height = 0, depth = 1;
    uint32_t row_length = 0;    // texels (host blocks * block width)
    uint32_t image_height = 0;  // texels
    size_t offset = 0, size = 0;
    // gpu_transcode: where the level's guest blocks are in payload. offset is the subresource's
    // first byte; block (x, y) is at offset + the tiled (GetTiledOffset2D) or linear offset of
    // (packed_x + x, packed_y + y) with source_pitch blocks per row. row_length / image_height
    // give the visible blocks (4x4 texels each).
    uint32_t source_pitch = 0;
    uint32_t packed_x = 0, packed_y = 0;
    bool tiled = false;
  };
  std::vector<Mip> mips;
  std::vector<uint8_t> payload;  // host layout, ready for glTex(Sub)Image
  // A block format transcoded on the GPU (GlesRenderer's compute shader, XPORT_GLES_GPU_TEXTURES):
  // payload holds guest blocks instead of ETC2 / EAC: the guest's own bytes (base range, then the
  // mip range at a 16-byte boundary), detiled and endian-swapped there by the GPU too; or, when a
  // level lies outside those ranges, detiled and swapped by the capture (linear, kNone).
  bool gpu_transcode = false;
  xenos::Endian source_endian = xenos::Endian::kNone;  // of gpu_transcode's payload

  // mips and payload are filled by a conversion thread (GlesCapture's workers) from a copy of the
  // guest bytes made at capture: valid once Wait returned true (false: the conversion failed).
  struct Conversion {
    std::mutex mutex;
    std::condition_variable condition;
    bool done = false;
    bool ok = false;
  };
  std::shared_ptr<Conversion> conversion;  // null: filled when it was made
  bool Wait() const {
    if (!conversion) return true;
    std::unique_lock lock(conversion->mutex);
    conversion->condition.wait(lock, [this] { return conversion->done; });
    return conversion->ok;
  }
};

// One guest block (DXT1-5, DXT3A, DXN, CTX1, DXT5A, already endian-swapped) as ETC2 / EAC: what
// the GPU transcode writes, for when its compute shader is unavailable.
void GlesTranscodeBlock(xenos::TextureFormat base, const uint8_t* block, uint8_t* out);

// A texture stage as one draw sees it.
struct GlesTextureBinding {
  std::shared_ptr<const GlesTextureData> data;  // guest-memory texture
  uint32_t resolved_handle = 0;                 // or a resolve destination (GPU-written)
  // or an A8R8G8B8 view of a resolved depth texture (this handle; RegisterVirtualResource's
  // packed_depth_source): the depth and stencil packed into bytes (packed_depth_alias_ps.glsl).
  uint32_t packed_depth_source = 0;
  xenos::xe_gpu_texture_fetch_t fetch{};        // host-order words: sampler state, swizzle
  uint32_t sampler_flags = 0;                   // s<N>_SamplerDescriptorIndex flag bits
  std::array<float, 4> texture_info{1.0f, 1.0f, 1.0f, 1.0f};
  bool valid() const { return data || resolved_handle || packed_depth_source; }
};

// Where a guest mip is stored (graphics_system.cpp LocateGuestMip): address, packed offsets (blocks),
// pitches (blocks) and array slice stride.
struct GlesMipPlacement {
  uint32_t address = 0;
  uint32_t packed_x = 0, packed_y = 0;
  uint32_t pitch_h = 0, pitch_v = 0;
  uint32_t array_slice_stride_bytes = 0;
};
GlesMipPlacement LocateGuestMip(const TextureInfo& info, uint32_t mip);

struct GlesStreamBinding {
  std::shared_ptr<const GlesBufferData> buffer;
  uint32_t offset = 0;
  uint32_t stride = 0;
};

// Raw guest data a computed-fetch vertex shader reads (XenosRecomp's XcFetchVertex), by fetch slot.
// data is null for a range inside a memory export region: the render thread reads the region.
struct GlesComputedFetch {
  uint32_t slot = 0;
  uint32_t endian = 0;
  uint32_t address = 0;
  uint32_t size = 0;
  std::shared_ptr<const std::vector<uint8_t>> data;
};

// The memory export regions' guest ranges [begin, end), published by the render thread (which
// owns the regions) for the producer, which then copies no data that lies in one: the draws read
// the region on the GPU (Halo 3's particle pool, MBs, read by every particle draw).
class GlesMemExportRanges {
 public:
  void Publish(std::vector<std::pair<uint32_t, uint32_t>> ranges) {
    std::lock_guard lock(mutex_);
    ranges_ = std::move(ranges);
  }
  bool Contains(uint32_t address, uint32_t size) const {
    std::lock_guard lock(mutex_);
    const uint64_t end = uint64_t(address) + size;
    for (const auto& [begin, range_end] : ranges_) {
      if (address >= begin && end <= range_end) return true;
    }
    return false;
  }

 private:
  mutable std::mutex mutex_;
  std::vector<std::pair<uint32_t, uint32_t>> ranges_;
};

struct GlesDrawPacket {
  xnative::CommandType type = xnative::CommandType::kDrawPrimitive;
  uint32_t primitive_type = 0;
  uint32_t start_vertex = 0, vertex_count = 0;
  int32_t base_vertex = 0;
  uint32_t start_index = 0, index_count = 0;
  bool primitive_restart = false;
  uint32_t primitive_restart_index = 0xFFFF;

  uint64_t vertex_shader_hash = 0;
  uint64_t pixel_shader_hash = 0;  // 0: no pixel shader (depth only)
  uint32_t vertex_spec_mask = 0, pixel_spec_mask = 0;
  bool computed_fetch = false;

  // Host-order (byte-swapped) float registers.
  std::shared_ptr<const std::vector<uint8_t>> vertex_constants;
  std::shared_ptr<const std::vector<uint8_t>> pixel_constants;
  std::array<uint32_t, 4> booleans{};  // vertex, pixel, vertex high, pixel high
  std::array<uint32_t, kLoopConstantCount> loop_constants{};
  GlesFixedState fixed{};

  std::shared_ptr<const std::vector<xnative::VertexElement>> declaration;
  std::array<GlesStreamBinding, xnative::kVertexStreamCount> streams{};
  std::shared_ptr<const GlesBufferData> index_buffer;
  bool index32 = false;
  std::vector<uint8_t> up_payload;  // DrawPrimitiveUp: stream 0's vertices
  uint32_t up_stride = 0;
  std::vector<GlesComputedFetch> computed_fetches;

  std::array<GlesTextureBinding, xnative::kTextureStageCount> textures{};

  std::array<xnative::SurfaceDescriptor, xnative::kRenderTargetCount> render_targets{};
  xnative::SurfaceDescriptor depth_stencil{};
};

struct GlesClearPacket {
  xnative::ClearCommand clear{};
  std::array<xnative::SurfaceDescriptor, xnative::kRenderTargetCount> render_targets{};
  xnative::SurfaceDescriptor depth_stencil{};
  GlesFixedState fixed{};
};

// A resolve: the destination's texture shape, decided on the producer from its fetch constant.
struct GlesResolvePacket {
  xnative::ResolveCommand resolve{};
  TextureInfo destination{};
  bool destination_valid = false;
};

class GlesCapture {
 public:
  // Starts the texture conversion threads (XPORT_GLES_TEXTURE_THREADS, default 2; 0 converts on
  // the game's thread). XPORT_GLES_ETC2=0 decodes the block formats instead of transcoding them.
  GlesCapture(memory::Memory* memory, bool s3tc, std::shared_ptr<GlesMemExportRanges> ranges);
  ~GlesCapture();  // finishes the queued conversions

  // Commands that only change the producer's view of the device (shaders, declarations,
  // streams, textures, resources). Returns false for ones the renderer must not see either.
  void Observe(xnative::CommandType type, const void* command);

  // A draw's packet, or null when it cannot be drawn (missing shader, buffer...).
  std::unique_ptr<GlesDrawPacket> CaptureDraw(xnative::CommandType type, const void* command,
                                              std::vector<uint8_t> up_payload);
  std::unique_ptr<GlesClearPacket> CaptureClear(const xnative::ClearCommand& clear);
  std::unique_ptr<GlesResolvePacket> CaptureResolve(const xnative::ResolveCommand& resolve);

  // Frame boundary (a present): buffers are compared with guest memory again next frame.
  // Also drops the fetch-only textures (keys 0xE0000001 | ...) unused for 900 frames: nothing else
  // releases them (a streamed-out zone's lightmaps).
  void EndFrame() {
    ++frame_;
    if (frame_ % 300) return;
    std::erase_if(textures_, [this](const auto& entry) {
      return (entry.first & 0xE0000001u) == 0xE0000001u && frame_ - entry.second.checked_frame > 900;
    });
  }

  // A texture a resolve wrote and the CPU has not written since: its shape, for a lock's readback.
  bool FindResolved(uint32_t handle, TextureInfo& info) const;

 private:
  struct DeviceState {
    uint32_t vertex_shader = 0;
    uint32_t pixel_shader = 0;
    uint32_t declaration = 0;
    uint32_t index_buffer = 0;
    std::array<xnative::SetVertexStreamCommand, xnative::kVertexStreamCount> streams{};
    std::array<uint32_t, xnative::kTextureStageCount> textures{};
    std::shared_ptr<const std::vector<uint8_t>> vertex_constants;
    std::shared_ptr<const std::vector<uint8_t>> pixel_constants;
    uint64_t dirty_vertex_constants = UINT64_MAX;
    uint64_t dirty_pixel_constants = UINT64_MAX;
  };
  struct ShaderInfo {
    uint64_t hash = 0;
    xnative::ShaderStage stage = xnative::ShaderStage::kVertex;
  };
  struct BufferEntry {
    std::shared_ptr<const GlesBufferData> data;
    uint32_t validated_frame = UINT32_MAX;
  };
  struct TextureEntry {
    std::shared_ptr<const GlesTextureData> data;
    std::array<uint32_t, 6> image_key{};  // fetch words that select the image
    // Samples of the guest bytes when captured, compared once a frame: the title rewrites some
    // textures in place without an unlock (graphics_system.cpp GuestTextureStillCaptured).
    uint64_t signature = 0;
    uint32_t checked_frame = UINT32_MAX;
  };
  uint64_t TextureSignature(const TextureInfo& info) const;
  struct ResolvedTexture {
    xenos::TextureFormat format = xenos::TextureFormat::k_8_8_8_8;
    uint32_t width = 0, height = 0;
    TextureInfo info{};
  };

  std::shared_ptr<const GlesBufferData> CaptureBuffer(uint32_t handle);
  std::shared_ptr<const GlesTextureData> CaptureTexture(uint32_t handle,
                                                        const xenos::xe_gpu_texture_fetch_t& fetch);
  // signed_values: the fetch's first component is signed (16-bit fixed formats: snorm).
  std::shared_ptr<const GlesTextureData> ConvertTexture(uint32_t handle, const TextureInfo& info,
                                                        bool signed_values = false);
  void CaptureTextures(std::span<const uint8_t> device, const DeviceState& state,
                       uint32_t stage_mask, GlesDrawPacket& packet);
  void CaptureComputedFetches(std::span<const uint8_t> device, const uint32_t (&slots)[3],
                              GlesDrawPacket& packet);
  std::shared_ptr<const std::vector<uint8_t>> CaptureConstants(
      std::span<const uint8_t> device, uint32_t offset, uint32_t size, uint64_t dirty_word,
      std::shared_ptr<const std::vector<uint8_t>>& last);
  void ReadTargets(std::span<const uint8_t> device,
                   std::array<xnative::SurfaceDescriptor, xnative::kRenderTargetCount>& targets,
                   xnative::SurfaceDescriptor& depth) const;
  xnative::SurfaceDescriptor ReadSurface(uint32_t handle) const;
  void ForgetResource(uint32_t handle);

  memory::Memory* memory_;
  bool s3tc_;
  bool etc2_ = true;
  bool gpu_transcode_ = true;  // XPORT_GLES_GPU_TEXTURES=0: ETC2 / EAC encoded on the workers
  std::shared_ptr<GlesMemExportRanges> memexport_ranges_;
  // Texture conversions (detile, decode or transcode) off the game's thread.
  void WorkerMain();
  std::vector<std::thread> workers_;
  std::mutex work_mutex_;
  std::condition_variable work_condition_;
  std::deque<std::function<void()>> work_;
  bool work_stop_ = false;
  uint32_t frame_ = 0;
  uint64_t next_generation_ = 1;
  std::unordered_map<uint32_t, DeviceState> devices_;
  std::unordered_map<uint32_t, ShaderInfo> shaders_;
  std::unordered_map<uint32_t, std::shared_ptr<const std::vector<xnative::VertexElement>>>
      declarations_;
  std::unordered_map<uint32_t, BufferEntry> buffers_;
  std::unordered_set<uint32_t> dirty_buffers_;
  // Computed-fetch ranges by (address << 32 | size), as graphics_system.cpp computed_fetch_memo_:
  // draws reading unchanged bytes share one copy (compared, not copied, per draw), which the
  // renderer then puts into the heap once per segment instead of once per draw.
  struct ComputedFetchMemo {
    std::shared_ptr<const std::vector<uint8_t>> data;
    uint32_t last_used_frame = 0;
  };
  std::unordered_map<uint64_t, ComputedFetchMemo> computed_fetch_memo_;
  uint32_t computed_fetch_memo_frame_ = UINT32_MAX;
  std::unordered_map<uint32_t, TextureEntry> textures_;
  std::unordered_set<uint32_t> dirty_textures_;
  std::unordered_map<uint32_t, ResolvedTexture> resolved_textures_;
  // The latest resolve destination per physical base address (4 KiB): the title resolves into one
  // texture header and samples the same memory through another (graphics_system.cpp's Halo 3
  // resolved_color_by_base_ / resolved_depth_by_base_).
  struct ResolvedAlias {
    uint32_t handle = 0;
    uint32_t format = 0;     // the resolve fetch's format
    uint32_t size_word = 0;  // its dword_2 (the size)
    uint32_t frame = 0;
  };
  std::unordered_map<uint32_t, ResolvedAlias> resolved_by_base_;
  // Packed depth views: view handle -> the resolved depth texture it reads.
  std::unordered_map<uint32_t, uint32_t> packed_depth_views_;
};

}  // namespace rex::graphics::gles
