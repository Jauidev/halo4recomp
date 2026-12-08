#pragma once

// The OpenGL ES renderer's GL side (rex_gles): draws, clears, resolves and the present, from the
// packets GlesCapture made. Render thread only, with the context current.
//
// Conventions:
// - Rows: every render target and texture keeps the guest's row order in memory (row 0 = the top
//   of the guest image). SPIRV-Cross flips clip-space Y (flip_vert_y), so a guest viewport or
//   scissor rectangle is the GL one as is, gl_FragCoord.y is the guest pixel row, and only the
//   present to the window flips.
// - Depth: SPIRV-Cross maps D3D's [0, w] clip depth to GL's [-w, w] (fixup_clipspace).
// - Winding: with rows kept, a triangle the guest calls clockwise is counter-clockwise for GL.
// - Surfaces (render targets) are GL textures, one per EDRAM placement, size and format.
// - The shaders' "addresses" are byte offsets into one storage buffer (the heap): per draw the
//   float constants, the shared constants and the computed-fetch table go there.

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <string>
#include <vector>

#include <GLES3/gl32.h>

#include "gles_capture.h"
#include "gles_shader.h"

namespace rex::graphics::gles {

class GlesContext;

// A ring of three per-frame segments of one GL buffer, written in order; a segment is reused once
// the frame that filled it has finished on the GPU (fence). Persistently mapped with
// GL_EXT_buffer_storage, else written with glBufferSubData.
class GlesStreamBuffer {
 public:
  // persistent_size: bytes before the ring (after 256 zero bytes) that the renderer manages itself
  // (the memory export regions), written with glBufferSubData / glCopyBufferSubData only.
  bool Initialize(GLenum target, size_t segment_size, bool persistent,
                  size_t persistent_size = 0);
  void Shutdown();
  // Space for size bytes at the given alignment in the current segment; the offset in the buffer,
  // or SIZE_MAX if the segment is full.
  // A full segment moves on to the next (waiting for the GPU to finish the draws that used it),
  // so a frame is never short of space; generation() changes then.
  size_t Write(const void* data, size_t size, size_t alignment);
  void EndFrame();
  uint64_t generation() const { return generation_; }
  GLuint buffer() const { return buffer_; }
  size_t size() const { return ring_base_ + segment_size_ * kSegments; }
  // The persistent area: [kReservedBytes, kReservedBytes + persistent_size).
  static constexpr size_t kReservedBytes = 256;
  size_t persistent_size() const { return persistent_size_; }
  // Diagnostics (the stats line), reset by the caller: bytes written, segments filled mid-frame
  // (each one a wait for the GPU when its fence has not passed).
  uint64_t bytes_written = 0;
  uint64_t full_rotations = 0;
  uint64_t wait_ns = 0;  // CPU time waiting for a segment's fence

 private:
  static constexpr uint32_t kSegments = 3;
  GLenum target_ = GL_ARRAY_BUFFER;
  GLuint buffer_ = 0;
  size_t persistent_size_ = 0;
  size_t ring_base_ = 0;
  size_t segment_size_ = 0;
  uint32_t segment_ = 0;
  size_t cursor_ = 0;
  uint8_t* mapping_ = nullptr;
  std::array<GLsync, kSegments> fences_{};
  uint64_t generation_ = 0;
  void Rotate();
};

class GlesRenderer {
 public:
  GlesRenderer(GlesContext& context, GlesShaderCache& shaders, memory::Memory* memory,
               std::shared_ptr<GlesMemExportRanges> memexport_ranges);
  ~GlesRenderer();
  bool Initialize();
  void Shutdown();

  void Draw(const GlesDrawPacket& packet);
  void Clear(const GlesClearPacket& packet);
  void Resolve(const GlesResolvePacket& packet);
  void ReleaseResource(uint32_t handle);
  // A CPU lock of a GPU-written texture: its level copied into guest memory in the guest's format,
  // tiling and endianness (graphics_system.cpp ReadbackTextureToGuest). False if it cannot be.
  bool ReadbackToGuest(uint32_t handle, const TextureInfo& info, uint32_t level);
  // Draws the guest's front buffer (a resolved texture) to the window, letterboxed.
  void Present(uint32_t frontbuffer_texture, const uint32_t (&frontbuffer_fetch)[6],
               int32_t window_width, int32_t window_height);
  void EndFrame();

 private:
  struct Surface {
    GLuint texture = 0;
    uint32_t width = 0, height = 0;
    GLenum internal_format = 0;
    bool depth = false;
    xenos::TextureFormat texture_format = xenos::TextureFormat::k_8_8_8_8;
    uint32_t last_used_frame = 0;
    uint64_t key = 0;
    // Its EDRAM placement (base, size, depth) without the format: the views of the same bits.
    uint64_t placement = 0;
    uint8_t view_7e3 = 0;  // 1 the 7e3 float view, 2 the raw (unorm) view of those bits
    float exp_bias_scale = 1.0f;  // 2^RB_COLOR_INFO.color_exp_bias (32 for Halo 3's 7e3 scene)
    uint32_t samples = 1;  // the guest's MSAA (1, 2, 4), within the device's limits
    GLenum target = GL_TEXTURE_2D;  // GL_TEXTURE_2D_MULTISAMPLE with samples > 1
    uint64_t written = 0;  // write clock of its last write
    uint64_t synced = 0;   // the write clock its content matches
  };
  struct GuestTexture {
    GLuint texture = 0;
    GLenum target = GL_TEXTURE_2D;
    uint64_t generation = 0;
    std::array<GLint, 4> swizzle{GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA};
    uint32_t last_used_frame = 0;
  };
  struct ResolvedTexture {
    GLuint texture = 0;
    uint32_t width = 0, height = 0;
    GLenum internal_format = 0;
    bool depth = false;
    bool float_depth = false;  // a k_24_8_FLOAT depth (packed views encode it 20e4)
    uint64_t serial = 0;       // bumped by every resolve into it
    // Resolved from a k_8_8_8_8_GAMMA surface, which the host keeps linear: the fetch's gamma
    // decode is dropped for it (graphics_system.cpp linear_from_gamma_surface, Halo 3).
    bool linear_from_gamma = false;
    // The surface whose content the last resolve copied (the 7e3 float view when it was resolved
    // through the raw one): presented directly, as graphics_system.cpp's present from surface.
    uint64_t present_surface = 0;
    // The destination fetch's image words (NativeTextureImageFetchKey) and when it was last
    // resolved: a present whose front buffer handle was never resolved takes the newest one with
    // its fetch (graphics_system.cpp's "fetch-fallback").
    std::array<uint32_t, 6> fetch_key{};
    uint64_t resolved_at = 0;
    std::array<GLint, 4> swizzle{GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA};
  };
  // An A8R8G8B8 view of a resolved depth texture: its depth and stencil packed into bytes.
  struct PackedDepthView {
    GLuint texture = 0;
    uint32_t width = 0, height = 0;
    uint64_t serial = 0;  // the source's serial it was packed from
    std::array<GLint, 4> swizzle{GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA};
  };
  struct VertexBuffer {
    GLuint buffer = 0;
    uint32_t last_used_frame = 0;
  };

  Surface* GetSurface(const xnative::SurfaceDescriptor& descriptor, bool depth);
  // Before a surface is read or drawn into: if the other 7e3 view of its EDRAM bits was written
  // after it, that content, encoded or decoded (graphics_system.cpp Native7e3Conversion).
  void PrepareSurface(Surface& surface);
  void MarkSurfaceWritten(Surface& surface);
  // A shader copy of a rectangle: mode 0 as is, 1 float to 7e3 bits, 2 7e3 bits to float.
  void ConvertCopy(GLuint source, int32_t source_x, int32_t source_y, GLuint destination,
                   int32_t destination_x, int32_t destination_y, int32_t width, int32_t height,
                   uint32_t mode, float scale = 1.0f);
  // The same between two multisample surfaces of the same sample count, sample by sample.
  void ConvertCopyMultisample(const Surface& source, const Surface& destination, int32_t width,
                              int32_t height, uint32_t mode, float scale = 1.0f);
  // The front buffer drawn to the window with the game's gamma ramp.
  bool InitializePresentPrograms();
  GLuint convert_program_ = 0;
  GLint convert_offset_location_ = -1, convert_mode_location_ = -1, convert_scale_location_ = -1;
  GLuint present_program_ = 0;
  GLint present_viewport_location_ = -1, present_ramp_location_ = -1,
        present_use_ramp_location_ = -1;
  GLint present_unorm8_location_ = -1, present_encode_7e3_scale_location_ = -1;
  bool present_programs_failed_ = false;
  uint64_t write_clock_ = 0;
  std::unordered_map<uint64_t, uint64_t> placement_owners_;  // placement -> surface key
  // colors / depth: textures, multisample: bit i for colour i, bit 4 for the depth.
  GLuint GetFramebuffer(const std::array<GLuint, xnative::kRenderTargetCount>& colors,
                        GLuint depth, uint32_t multisample = 0);
  // Binds the draw's targets; false if it has none usable. Fills the targets' size and samples.
  bool BindTargets(const std::array<xnative::SurfaceDescriptor, xnative::kRenderTargetCount>& rts,
                   const xnative::SurfaceDescriptor& depth, uint32_t& width, uint32_t& height,
                   uint32_t& color_mask, uint32_t* samples = nullptr);
  // A resolve from a multisample surface: the guest's sample selection (an average or one sample)
  // by a shader into the destination; false if it could not be done.
  bool ResolveMultisample(const Surface& source, int32_t left, int32_t top, int32_t width,
                          int32_t height, GLuint destination, int32_t x, int32_t y,
                          uint32_t select, bool depth, float scale = 1.0f);
  bool InitializeMultisamplePrograms();
  GLuint resolve_ms_program_ = 0;        // colour: average or one sample
  GLuint resolve_depth_ms_program_ = 0;  // depth: one sample, as gl_FragDepth
  GLuint convert_ms_program_ = 0;        // 7e3 view conversion per sample
  GLint resolve_ms_offset_ = -1, resolve_ms_first_ = -1, resolve_ms_count_ = -1,
        resolve_ms_scale_ = -1;
  GLint resolve_depth_ms_offset_ = -1, resolve_depth_ms_sample_ = -1;
  GLint convert_ms_mode_ = -1, convert_ms_scale_ = -1;
  bool multisample_programs_failed_ = false;
  GuestTexture* GetGuestTexture(const GlesTextureData& data);
  // A gpu_transcode texture's levels as ETC2 / EAC (gles_transcode_cs.h): offsets[i] is where
  // data.mips[i]'s GL-sized blocks start (SIZE_MAX: not uploaded). On the GPU: into
  // transcode_destination_, bound as GL_PIXEL_UNPACK_BUFFER on return (true). Without the compute
  // program: false, and TranscodeOnCpu into transcode_cpu_.
  bool TranscodeOnGpu(const GlesTextureData& data, GLsizei levels, std::vector<size_t>& offsets);
  void TranscodeOnCpu(const GlesTextureData& data, GLsizei levels, std::vector<size_t>& offsets);
  bool InitializeTranscodeProgram();
  GLuint transcode_program_ = 0;
  GLint transcode_job_location_ = -1, transcode_source_location_ = -1,
        transcode_offsets_location_ = -1;
  bool transcode_program_failed_ = false;
  GLuint transcode_source_ = 0, transcode_destination_ = 0;
  std::vector<uint8_t> transcode_cpu_;
  uint64_t gpu_transcoded_textures_ = 0;
  GLuint GetNullTexture(TextureDimension dimension);
  GLuint GetSampler(const xenos::xe_gpu_texture_fetch_t& fetch, uint32_t forced_filters,
                    bool has_mips);
  void SetSwizzle(GLuint texture, GLenum target, std::array<GLint, 4>& current,
                  const std::array<GLint, 4>& wanted);
  GLuint GetVertexBuffer(const GlesBufferData& buffer, uint32_t stream,
                         const GlesDrawPacket& packet, const GlesProgram& program);
  GLuint GetIndexBuffer(const GlesBufferData& buffer, bool index32);
  // XPORT_GLES_GPU_TIMING=1 (GL_EXT_disjoint_timer_query): every 30th frame's GPU work timed in
  // sections (draws into one framebuffer, each resolve, clear and the present), logged when the
  // results come back with the most expensive ones.
  struct GpuSection {
    std::string label;
    uint32_t draws = 0;
    GLuint query = 0;
    // Without timer queries (Mali): the section's commands submitted (CPU), then glFinish's wait
    // (the GPU running them: a tiler starts a pass's work when it is flushed).
    double submit_ms = 0.0, finish_ms = 0.0;
  };
  bool gpu_timing_ = false;
  bool gpu_finish_timing_ = false;  // no GL_EXT_disjoint_timer_query: glFinish per section
  std::chrono::steady_clock::time_point gpu_section_start_{};
  void ReportGpuSections(const std::vector<double>& ms);
  bool gpu_profiling_frame_ = false;  // this frame's sections are being timed
  bool gpu_results_pending_ = false;  // a timed frame whose results are not read yet
  uint32_t gpu_profiled_frame_ = 0;
  std::vector<GLuint> gpu_queries_;
  std::vector<GpuSection> gpu_sections_;
  bool gpu_section_open_ = false;
  uint64_t gpu_section_key_ = 0;
  uint64_t gpu_section_serial_ = 0;  // unique keys for single-pass sections (resolves, clears)
  GLuint bound_draw_framebuffer_ = 0;  // what BindTargets bound last
  // True if a new section starts at key (the caller then names it with GpuSectionStart).
  bool GpuSectionNeeded(uint64_t key) const {
    return gpu_profiling_frame_ && !(gpu_section_open_ && key == gpu_section_key_);
  }
  void GpuSectionStart(uint64_t key, std::string label);
  void GpuSectionEnd();
  void GpuTimingEndFrame();  // closes a timed frame, reads back results, starts the next one
  // CPU time the render thread spent waiting on fences (stream rings, tiny readbacks), per 300
  // frames.
  uint64_t fence_wait_ns_ = 0;

  // One framebuffer per texture the copies read or write (resolves, ConvertCopy), its attachment
  // set once. Re-attaching textures to one shared framebuffer for every copy made the Mali driver
  // wait in glBlitFramebuffer for the GPU's earlier work with it (osup_sync_object_wait: ~40% of
  // the render thread in a simpleperf profile, ~27 resolves a frame, 2026-11-20).
  std::unordered_map<GLuint, GLuint> attachment_framebuffers_;  // texture -> framebuffer
  GLuint GetAttachmentFramebuffer(GLuint texture, GLenum target, bool depth);
  void ForgetTextureFramebuffers(GLuint texture);  // before the texture is deleted
  // XPORT_GLES_RESOLVE_COPY=shader: colour resolves through ConvertCopy instead of a blit.
  bool resolve_by_shader_ = false;

  // What ApplyFixedState last set, while nothing else changed that GL state.
  GlesFixedState applied_fixed_{};
  uint32_t applied_color_mask_ = 0;
  bool applied_depth_target_ = false, applied_stencil_target_ = false;
  GLenum applied_mode_ = 0;
  bool fixed_state_valid_ = false;
  // Every pass of the renderer's own that sets viewport, scissor, depth, stencil, blend, masks or
  // culling calls this first; the binding caches below go with it (those passes also change the
  // program, the texture units and samplers).
  void InvalidateFixedState() {
    fixed_state_valid_ = false;
    InvalidateBindings();
  }

  // GL bindings as the draws last set them: a call that would not change one is skipped (~1800
  // draws a frame each set them all again). InvalidateBindings forgets them: the renderer's own
  // passes (InvalidateFixedState), texture creation (it binds on the active unit) and programs
  // linked since (FinishProgram calls glUseProgram).
  static constexpr uint32_t kCachedUnits = 64;
  static constexpr uint32_t kCachedTargets = 6;  // 2D, 2D array, 3D, cube, buffer, other
  static constexpr GLuint kUnknownBinding = 0xFFFFFFFFu;
  GLuint bound_program_ = kUnknownBinding;
  int32_t active_unit_ = -1;
  std::array<std::array<GLuint, kCachedTargets>, kCachedUnits> bound_textures_{};
  std::array<GLuint, kCachedUnits> bound_samplers_{};
  struct UboRange {
    GLuint buffer = kUnknownBinding;
    GLintptr offset = -1;
    GLsizeiptr size = 0;
  };
  std::array<UboRange, 7> bound_ubos_{};  // bindings 0-6
  uint32_t fetch_table_offset_ = 0;  // WriteConstants: the draw's vertex fetch table (0: none)
  GLuint bound_element_buffer_ = kUnknownBinding;
  void InvalidateBindings();
  void InvalidateTextureBindings();
  void UseProgramCached(GLuint program);
  void ActiveUnitCached(GLuint unit);
  void BindTextureCached(GLuint unit, GLenum target, GLuint texture);
  void BindSamplerCached(GLuint unit, GLuint sampler);
  void BindUboCached(GLuint binding, GLuint buffer, GLintptr offset, GLsizeiptr size);
  void BindElementBufferCached(GLuint buffer);
  // Vertex attributes as BindVertexInputs last set them (the vertex array is the draws' alone).
  struct AttributeState {
    bool enabled = false;
    GLuint buffer = kUnknownBinding;
    GLintptr offset = -1;
    GLsizei stride = -1;
    GLint size = 0;
    GLenum type = 0;
    bool normalized = false;
    bool integer = false;
    GLuint relative_offset = kUnknownBinding;
    bool binding_set = false;
    int8_t constant = -1;  // the (0, 0, 0, 1) value set while disabled: its numeric kind
  };
  std::array<AttributeState, 32> attributes_{};
  // The last push constants and shared block written, reused while the same and in the same ring
  // segment (most draws repeat them).
  std::array<uint32_t, 4> last_push_{};  // PushConstants' words
  size_t last_push_offset_ = SIZE_MAX;
  uint64_t last_push_generation_ = ~uint64_t(0);
  std::vector<uint8_t> last_shared_;
  uint32_t last_shared_offset_ = 0;
  uint64_t last_shared_generation_ = ~uint64_t(0);
  std::vector<uint32_t> fetch_table_;  // WriteConstants' computed-fetch table, reused
  void ApplyFixedState(const GlesFixedState& state, uint32_t color_mask, bool depth_target,
                       bool stencil_target, GLenum primitive_mode);
  bool BindVertexInputs(const GlesDrawPacket& packet, const GlesProgram& program,
                        size_t up_offset, uint32_t up_stride);
  bool BindTextures(const GlesDrawPacket& packet, const GlesProgram& program);
  // The heap offsets of the draw's constants and tables; false if the heap is full.
  bool WriteConstants(const GlesDrawPacket& packet, uint32_t width, uint32_t height,
                      uint32_t& vertex_offset, uint32_t& pixel_offset, uint32_t& shared_offset);
  void ClearTargets(uint32_t flags, const uint32_t (&color_bits)[4], double depth,
                    uint32_t stencil, uint32_t color_mask, bool has_depth);
  // The packed view of a resolved depth texture, packed again if the depth changed since.
  PackedDepthView* GetPackedDepthView(uint32_t source_handle);
  bool InitializePackPrograms();
  GLuint pack_depth_program_ = 0;    // depth into G, B, A
  GLuint pack_stencil_program_ = 0;  // stencil into R
  GLint pack_float_location_ = -1;
  bool pack_programs_failed_ = false;
  std::unordered_map<uint32_t, PackedDepthView> packed_depth_views_;  // by source handle

  // Memory export (XenosRecomp's XcMemExport: Halo 3's GPU particle update writes its particle
  // array in place). Each guest range an exporting vertex shader names (its stream constants)
  // gets a region in the heap's persistent area: filled from guest memory when found, then written
  // only by the shaders, plus what the CPU changes in guest memory (shadow: the guest bytes as last
  // seen). Draws read the regions instead of the CPU's copy (graphics_system.cpp's design).
  struct MemExportRegion {
    uint32_t guest_base = 0;
    uint32_t bytes = 0;
    uint32_t offset = 0;  // in the heap
    std::vector<uint8_t> shadow;
    uint32_t last_used_frame = 0;
  };
  void DiscoverMemExportRegions(const std::vector<uint8_t>& vertex_constants, uint64_t hash);
  bool RedirectToRegion(uint32_t address, uint32_t size, uint32_t& offset);
  // Frame start: the CPU's writes since the last look go into the regions; old ones are released.
  void SyncMemExportRegions();
  uint32_t AllocateRegion(uint32_t bytes);  // 0 if the area is full
  void PublishRegionRanges();
  // Exports recorded since the last barrier: later reads wait for them.
  void FlushExports();

  GlesContext& context_;
  GlesShaderCache& shaders_;
  memory::Memory* memory_;
  std::shared_ptr<GlesMemExportRanges> memexport_ranges_;
  std::vector<MemExportRegion> regions_;
  bool exports_pending_ = false;
  bool float_targets_ = false;
  bool s3tc_ = false;
  uint32_t frame_ = 1;

  GlesStreamBuffer heap_;       // GL_SHADER_STORAGE_BUFFER, bound at kHeapBinding/kExportHeapBinding
  GlesStreamBuffer uniforms_;   // the push constants (GL_UNIFORM_BUFFER)
  GlesStreamBuffer vertices_;   // DrawPrimitiveUp vertices, generated indices
  GLuint vertex_array_ = 0;
  GLuint read_framebuffer_ = 0;
  GLuint draw_framebuffer_ = 0;
  GLuint empty_framebuffer_ = 0;  // no attachments: memory export draws with nothing to draw into
  // Vertex shaders without storage buffers (Mali): the heap as a texture buffer of RGBA32UI texels.
  GLuint heap_texels_ = 0;
  std::array<GLuint, 4> null_textures_{};

  std::unordered_map<uint64_t, Surface> surfaces_;
  std::unordered_map<uint64_t, GLuint> framebuffers_;
  std::unordered_map<uint32_t, GuestTexture> guest_textures_;  // by guest handle
  std::unordered_map<uint32_t, ResolvedTexture> resolved_textures_;
  std::unordered_map<uint64_t, GLuint> samplers_;
  std::unordered_map<uint64_t, VertexBuffer> vertex_buffers_;
  std::unordered_map<uint64_t, VertexBuffer> index_buffers_;
  std::vector<uint8_t> compressed_staging_;  // compressed levels cut to GL's block count

  // The heap's per-frame memo: one copy of each constant bank per frame.
  // constant_holders_ keeps the shared_ptrs alive until constant_offsets_ is cleared so the
  // allocator cannot reuse a freed vector's address mid-frame (which would cause a false hit).
  std::unordered_map<const void*, uint32_t> constant_offsets_;
  std::vector<std::shared_ptr<const void>> constant_holders_;
  uint64_t constant_offsets_generation_ = 0;  // the heap generation the memo's offsets are in
  std::unordered_map<uint64_t, uint32_t> color_output_offsets_;
  uint64_t color_output_generation_ = 0;  // the uniforms ring generation color_output_offsets_ live in
  uint32_t enabled_attributes_ = 0;
  uint32_t draw_samples_ = 1;  // the current draw's target samples
  bool guest_msaa_ = false;  // XPORT_GLES_MSAA=1: the guest's multisampled surfaces as such
  uint64_t draws_ = 0, skipped_draws_ = 0;
  // Diagnostics, logged every 300 frames with the draws: presents, presents with no resolved front
  // buffer, resolves, clears, and the front buffer's centre texel when last sampled.
  uint64_t presents_ = 0, presents_unresolved_ = 0, resolves_ = 0, clears_ = 0;
  uint64_t resolves_invalid_ = 0;  // a destination texture whose layout could not be read
  std::unordered_map<std::string, uint64_t> skip_reasons_;  // per 300 frames
  // XPORT_GLES_DUMP=<frame>: every resolve destination and the front buffer of that frame saved as
  // PNG (gles-dump/ next to the saves), each logged with its format, size and value range.
  // Resolves into tiny textures (16 texels or fewer: Halo 3's auto-exposure luminance, 1x1), which
  // the title reads straight from memory without a lock: read into a pixel pack buffer right after
  // the resolve (no wait), copied to guest memory once its fence passed, from the next frame on, in
  // order, as graphics_system.cpp RecordTinyResolveReadback / CompleteTinyResolveReadbacks. A plain
  // glReadPixels there made the CPU wait for the GPU every frame.
  //
  // A readback's plan: which image, its size and how glReadPixels returns it.
  enum class ReadbackLayout : uint8_t { kRgba8, kRgb10A2, kRgba16f, kRg16f, kR32f, kRg32f };
  struct ReadbackPlan {
    GLuint texture = 0;
    uint32_t width = 0, height = 0;
    uint32_t bytes_per_block = 0;  // guest
    ReadbackLayout layout = ReadbackLayout::kRgba8;
    size_t ReadBytes() const {
      const bool floats = layout != ReadbackLayout::kRgba8 && layout != ReadbackLayout::kRgb10A2;
      return size_t(width) * height * (floats ? 16u : 4u);
    }
  };
  enum class ReadbackStatus { kReady, kNothing, kUnsupported };
  ReadbackStatus PlanReadback(uint32_t handle, const TextureInfo& info, uint32_t level,
                              ReadbackPlan& plan);
  // glReadPixels of the plan's image into `pixels` (a pointer, or an offset into the bound
  // GL_PIXEL_PACK_BUFFER).
  void ReadPixels(const ReadbackPlan& plan, void* pixels);
  // What ReadPixels returned, into guest memory in the guest's format, tiling and endianness.
  bool WriteReadbackToGuest(uint32_t handle, const TextureInfo& info, uint32_t level,
                            const ReadbackPlan& plan, const uint8_t* pixels);
  struct TinyReadback {
    uint32_t handle = 0;
    TextureInfo info{};
    uint32_t frame = 0;
    ReadbackPlan plan{};
    GLuint buffer = 0;  // GL_PIXEL_PACK_BUFFER of plan.ReadBytes()
    GLsync fence = nullptr;
  };
  void StartTinyReadback(uint32_t handle, const TextureInfo& info);
  // The pending readbacks whose fences passed (all of them with wait), into guest memory.
  void CompleteTinyReadbacks(bool wait);
  std::vector<TinyReadback> tiny_readbacks_;
  std::vector<GLuint> free_readback_buffers_;  // 256 bytes each (16 texels of RGBA float)
  uint64_t tiny_readbacks_done_ = 0;
  uint32_t dump_frame_ = UINT32_MAX;
  uint32_t dump_count_ = 1;  // XPORT_GLES_DUMP=<frame>:<count>
  bool Dumping() const { return frame_ >= dump_frame_ && frame_ - dump_frame_ < dump_count_; }
  uint32_t dump_index_ = 0;
  std::string dump_folder_;
  // Saves the texture as PNG; returns its JSON description ({"file", "min", "max", "mean"}).
  std::string DumpTexture(GLuint texture, uint32_t width, uint32_t height, GLenum internal_format,
                          const std::string& name);

  // XPORT_GLES_CAPTURE=<frame>[:<count>] (or XPORT_GLES_DUMP): the frame capture for
  // tools/gles-frame-report.ps1. One JSON line per event in gles-dump/frame.jsonl: every draw
  // (shaders, targets, each texture it reads and where from, blend/depth, skip reason), clear,
  // resolve (with its PNG), pass end (each target's PNG when the targets change) and present.
  void CaptureEvent(const std::string& json);
  void CaptureDraw(const GlesDrawPacket& packet, const GlesProgram* program, const char* skipped);
  void CaptureEndPass(const char* why);
  // A pass is the draws and clears into one set of targets: a new set ends the open one.
  void CaptureTrackPass(const std::array<xnative::SurfaceDescriptor, xnative::kRenderTargetCount>& rts,
                        const xnative::SurfaceDescriptor& depth);
  std::string DescribeSurface(const xnative::SurfaceDescriptor& surface, bool depth);
  std::string capture_log_;
  std::vector<std::string> capture_textures_;  // the current draw's texture bindings (JSON)
  std::vector<uint64_t> capture_pass_targets_;  // surface keys of the open pass
  uint32_t capture_pass_ = 0, capture_pass_draws_ = 0, capture_draw_ = 0;
  bool capture_written_ = false;
  uint32_t last_front_buffer_ = 0;
  std::string front_sample_;
};

}  // namespace rex::graphics::gles
