#pragma once

// The OpenGL ES 3.2 renderer (rex_gles): the native renderer's title commands
// (rex/graphics/xnative/title_commands.h, sent by the D3D hooks in rexglue_glue/xd3d) drawn with
// OpenGL ES instead of Vulkan, for devices whose Vulkan driver cannot run the game. Selected with
// XPORT_GPU_API=gles (the launcher's GPU y drivers page); rexglue_glue/graphics.cpp creates it.
//
// Threads: the game's threads submit (SubmitTitleCommand copies each command and whatever guest
// memory it needs right away, since the title reuses its memory once the call returns); one render
// thread (XpRecorder) owns the EGL context and consumes the queue in order.
//
// Pieces: gles_context (EGL), gles_shader (SPIRV-Cross, programs), gles_capture (the producer's
// copies: device state, buffers, textures), gles_renderer (GL: targets, draws, resolves, present).
// Not yet: memory export (GPU particles), tessellated water, MSAA, packed depth views, readback
// of GPU-written textures to the guest, render scaling.

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <rex/graphics/pipeline/texture/info.h>
#include <rex/graphics/xnative/title_commands.h>
#include <rex/system/interfaces/graphics.h>

struct ANativeWindow;

namespace rex::memory {
class Memory;
}

namespace rex::graphics::gles {

class GlesCapture;
class GlesContext;
class GlesMemExportRanges;
class GlesRenderer;
class GlesShaderCache;
struct GlesClearPacket;
struct GlesDrawPacket;
struct GlesResolvePacket;

class GlesGraphicsSystem final : public system::IGraphicsSystem {
 public:
  GlesGraphicsSystem();
  ~GlesGraphicsSystem() override;

  // Nothing to build: the EGL context belongs to the render thread (SetupGuestGpuWithMemory).
  X_STATUS SetupPresentation(ui::WindowedAppContext* app_context) override;
  X_STATUS SetupGuestGpu(runtime::FunctionDispatcher* function_dispatcher,
                         system::KernelState* kernel_state) override;
  // Starts the render thread and waits until it has an OpenGL ES 3.2 context. Fails if the device
  // has none (or lacks what the translated shaders need), so the caller can fall back to Vulkan.
  X_STATUS SetupGuestGpuWithMemory(memory::Memory* memory);
  bool has_presentation() const override { return true; }

  uint32_t GetTitleCommandAbi(uint32_t title_id) const override;
  bool SubmitTitleCommand(uint32_t title_id, uint32_t abi_version, const void* command,
                          size_t command_size) override;
  bool ExecuteTitleCommand(uint32_t title_id, uint32_t abi_version, const void* command,
                           size_t command_size, void* result, size_t result_size) override;
  void InitializeShaderStorage(const std::filesystem::path& cache_root, uint32_t title_id,
                               bool blocking) override;
  void Shutdown() override;

  // The activity's surface, or null when it goes away. Returns once the render thread has let go of
  // the previous one (the caller releases it right after).
  void SetNativeWindow(ANativeWindow* window);

 private:
  struct QueuedCommand {
    QueuedCommand();
    ~QueuedCommand();
    xnative::CommandType type = xnative::CommandType::kDeviceCreated;
    std::vector<uint8_t> bytes;
    // What the producer captured for the render thread (draws, clears, resolves).
    std::unique_ptr<GlesDrawPacket> draw;
    std::unique_ptr<GlesClearPacket> clear;
    std::unique_ptr<GlesResolvePacket> resolve;
    // A TextureLock of a GPU-written texture: the producer waits for the render thread's readback.
    struct LockSync {
      std::mutex mutex;
      std::condition_variable condition;
      bool done = false;
      bool succeeded = false;
      xnative::TextureLockResult result{};
    };
    std::shared_ptr<LockSync> lock_sync;
    TextureInfo lock_info{};
    // DrawPrimitiveUp: the vertices (one per index for an indexed one), copied at submission.
    std::vector<uint8_t> up_payload;
    // A DrawPrimitiveUp whose vertices the title writes after the call: set until the producer has
    // copied them (at the next command); the render thread stops before such a command.
    std::atomic<bool> payload_pending{false};
  };

  // Producer side.
  bool CopyUpPayload(const xnative::DrawPrimitiveUpCommand& draw,
                     std::vector<uint8_t>& payload) const;
  void CompleteDeferredUpPayload();
  void SignalGuestFrameComplete(uint32_t device, uint32_t frame);

  // Render thread.
  void RenderThreadMain();
  void ExecuteCommand(QueuedCommand& command);
  void ExecutePresent(const xnative::PresentCommand& present);
  void ApplyWindowRequest();

  memory::Memory* memory_ = nullptr;

  // The queue (render_mutex_).
  std::mutex render_mutex_;
  std::condition_variable render_condition_;    // the render thread waits for work
  std::condition_variable producer_condition_;  // producers wait for room
  std::deque<std::unique_ptr<QueuedCommand>> queue_;
  uint32_t queued_presents_ = 0;
  bool running_ = false;
  std::atomic<bool> stop_{false};
  std::thread render_thread_;

  // Producer serialization: commands keep their order across the game's threads.
  std::mutex submit_mutex_;
  // A DrawPrimitiveUp whose vertices the title writes after the call (payload_deferred).
  QueuedCommand* deferred_up_command_ = nullptr;
  xnative::DrawPrimitiveUpCommand deferred_up_draw_{};

  // Startup handshake.
  std::mutex startup_mutex_;
  std::condition_variable startup_condition_;
  bool startup_done_ = false;
  bool startup_ok_ = false;

  // Window handover (window_mutex_): the render thread acknowledges each request's serial.
  std::mutex window_mutex_;
  std::condition_variable window_condition_;
  ANativeWindow* window_requested_ = nullptr;
  uint64_t window_request_serial_ = 0;
  uint64_t window_applied_serial_ = 0;

  // Producer side (submit_mutex_).
  std::unique_ptr<GlesCapture> capture_;
  // The memory export regions' ranges: the render thread publishes, the producer reads.
  std::shared_ptr<GlesMemExportRanges> memexport_ranges_;

  // Render thread only.
  std::unique_ptr<GlesContext> context_;
  std::unique_ptr<GlesShaderCache> shaders_;
  std::unique_ptr<GlesRenderer> renderer_;
  uint32_t max_texture_size_ = 4096;  // also read by ExecuteTitleCommand after startup
  bool s3tc_ = false;                 // set before startup completes
  uint64_t presented_frames_ = 0;
  // The render thread's time per 300 frames: waiting for commands, in eglSwapBuffers.
  uint64_t idle_ns_ = 0;
  uint64_t swap_ns_ = 0;
  std::chrono::steady_clock::time_point stats_start_{};

  std::filesystem::path cache_root_;
};

}  // namespace rex::graphics::gles
