#pragma once

// The OpenGL ES 3.2 renderer's EGL context (rex_gles). Owned by the render thread: every call but
// RequestWindow is made from it, with the context current. Until the activity hands over its
// surface (and while it is gone) the context is current on a 1x1 pbuffer, so the renderer keeps
// consuming the game's commands without a window.

#include <EGL/egl.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

struct ANativeWindow;

namespace rex::graphics::gles {

struct GlesLimits {
  int32_t max_texture_size = 4096;
  int32_t max_texture_units = 16;           // GL_MAX_TEXTURE_IMAGE_UNITS (fragment)
  int32_t max_vertex_texture_units = 16;    // GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS
  int32_t max_vertex_storage_blocks = 0;    // GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS
  int32_t max_fragment_storage_blocks = 0;  // GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS
  int32_t max_storage_block_size = 0;       // GL_MAX_SHADER_STORAGE_BLOCK_SIZE
  int32_t max_texture_buffer_size = 0;          // GL_MAX_TEXTURE_BUFFER_SIZE (texels)
  int32_t texture_buffer_offset_alignment = 256; // GL_TEXTURE_BUFFER_OFFSET_ALIGNMENT
  int32_t uniform_buffer_alignment = 256;   // GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT
  int32_t storage_buffer_alignment = 256;   // GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT
  int32_t max_vertex_attribs = 16;
  int32_t max_draw_buffers = 4;
  int32_t max_samples = 4;
  int32_t max_color_texture_samples = 1;  // GL_MAX_COLOR_TEXTURE_SAMPLES (multisample textures)
  int32_t max_depth_texture_samples = 1;  // GL_MAX_DEPTH_TEXTURE_SAMPLES
  bool clip_cull_distance = false;    // GL_EXT_clip_cull_distance
  bool clip_control = false;          // GL_EXT_clip_control
  bool texture_compression_bptc = false;
  bool texture_compression_s3tc = false;  // GL_EXT_texture_compression_s3tc (DXT1-5)
  bool texture_compression_rgtc = false;  // GL_EXT_texture_compression_rgtc (DXN/BC5)
  bool color_buffer_float = false;        // GL_EXT_color_buffer_float (RGBA16F/R32F targets)
  bool color_buffer_half_float = false;   // GL_EXT_color_buffer_half_float
  bool buffer_storage = false;            // GL_EXT_buffer_storage (persistent mapping)
  bool disjoint_timer_query = false;      // GL_EXT_disjoint_timer_query (GPU time elapsed)
  float max_anisotropy = 1.0f;            // GL_EXT_texture_filter_anisotropic (1: none)
  std::string renderer;
  std::string vendor;
  std::string version;
};

class GlesContext {
 public:
  GlesContext() = default;
  GlesContext(const GlesContext&) = delete;
  GlesContext& operator=(const GlesContext&) = delete;
  ~GlesContext();

  // Creates the display, a 3.2 context and the pbuffer, and makes the context current on the
  // calling thread (the render thread). False if the device has no OpenGL ES 3.2.
  bool Initialize();
  void Shutdown();

  // Any thread: the window to present to next (null: the surface is gone). The render thread
  // picks it up in UpdateWindow.
  void RequestWindow(ANativeWindow* window);
  // Render thread: (re)creates the window surface if a new window was requested. True while a
  // window surface is current.
  bool UpdateWindow();
  bool HasWindow() const { return window_surface_ != EGL_NO_SURFACE; }
  int32_t window_width() const { return window_width_; }
  int32_t window_height() const { return window_height_; }
  // Presents the window surface (no-op without one). False if the surface was lost.
  bool SwapBuffers();
  void SetSwapInterval(int32_t interval);

  const GlesLimits& limits() const { return limits_; }

  // A context sharing this one's objects (programs, buffers, textures) with a 1x1 pbuffer of its
  // own, for another thread (the program compiler). Render thread, after Initialize. The other
  // thread makes it current (MakeSharedCurrent) and releases it before DestroyShared.
  struct Shared {
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;
  };
  bool CreateShared(Shared& shared);
  bool MakeSharedCurrent(const Shared& shared);  // the calling thread; release with ReleaseCurrent
  void ReleaseCurrent();
  void DestroyShared(Shared& shared);

 private:
  bool MakeCurrent(EGLSurface surface);
  void DestroyWindowSurface();
  void QueryLimits();

  EGLDisplay display_ = EGL_NO_DISPLAY;
  EGLConfig config_ = nullptr;
  EGLContext context_ = EGL_NO_CONTEXT;
  EGLSurface pbuffer_ = EGL_NO_SURFACE;
  EGLSurface window_surface_ = EGL_NO_SURFACE;
  ANativeWindow* current_window_ = nullptr;
  int32_t window_width_ = 0;
  int32_t window_height_ = 0;

  std::mutex window_mutex_;
  ANativeWindow* requested_window_ = nullptr;
  bool window_requested_ = false;

  GlesLimits limits_;
};

}  // namespace rex::graphics::gles
