#include "gles_context.h"

#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>

#ifdef __ANDROID__
#include <android/native_window.h>
#endif

#include <algorithm>
#include <cstring>

#include <rex/logging.h>

#ifndef EGL_CONTEXT_MAJOR_VERSION
#define EGL_CONTEXT_MAJOR_VERSION 0x3098
#endif
#ifndef EGL_CONTEXT_MINOR_VERSION
#define EGL_CONTEXT_MINOR_VERSION 0x30FB
#endif
#ifndef EGL_OPENGL_ES3_BIT
#define EGL_OPENGL_ES3_BIT 0x00000040
#endif

namespace rex::graphics::gles {

namespace {

bool HasExtension(const char* extensions, const char* name) {
  if (!extensions || !name) return false;
  const size_t length = std::strlen(name);
  for (const char* at = extensions; (at = std::strstr(at, name)) != nullptr; at += length) {
    const bool starts = at == extensions || at[-1] == ' ';
    const bool ends = at[length] == ' ' || at[length] == '\0';
    if (starts && ends) return true;
  }
  return false;
}

int32_t GetInteger(GLenum name) {
  GLint value = 0;
  glGetIntegerv(name, &value);
  return value;
}

}  // namespace

GlesContext::~GlesContext() { Shutdown(); }

bool GlesContext::Initialize() {
  display_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (display_ == EGL_NO_DISPLAY) {
    REXLOG_ERROR("gles: eglGetDisplay failed");
    return false;
  }
  EGLint major = 0, minor = 0;
  if (!eglInitialize(display_, &major, &minor)) {
    REXLOG_ERROR("gles: eglInitialize failed ({:#x})", eglGetError());
    display_ = EGL_NO_DISPLAY;
    return false;
  }
  if (!eglBindAPI(EGL_OPENGL_ES_API)) {
    REXLOG_ERROR("gles: eglBindAPI(OpenGL ES) failed ({:#x})", eglGetError());
    Shutdown();
    return false;
  }
  // RGBA8 for the window: the renderer draws into its own framebuffers and only copies the guest's
  // front buffer to the window, so it needs neither depth nor stencil there.
  const EGLint config_attributes[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                                      EGL_SURFACE_TYPE,    EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
                                      EGL_RED_SIZE,        8,
                                      EGL_GREEN_SIZE,      8,
                                      EGL_BLUE_SIZE,       8,
                                      EGL_ALPHA_SIZE,      8,
                                      EGL_DEPTH_SIZE,      0,
                                      EGL_STENCIL_SIZE,    0,
                                      EGL_NONE};
  EGLint config_count = 0;
  if (!eglChooseConfig(display_, config_attributes, &config_, 1, &config_count) ||
      config_count < 1) {
    REXLOG_ERROR("gles: no RGBA8 OpenGL ES 3 EGL config ({:#x})", eglGetError());
    Shutdown();
    return false;
  }
  const EGLint context_attributes[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2,
                                       EGL_NONE};
  context_ = eglCreateContext(display_, config_, EGL_NO_CONTEXT, context_attributes);
  if (context_ == EGL_NO_CONTEXT) {
    REXLOG_ERROR("gles: the device has no OpenGL ES 3.2 context ({:#x})", eglGetError());
    Shutdown();
    return false;
  }
  const EGLint pbuffer_attributes[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
  pbuffer_ = eglCreatePbufferSurface(display_, config_, pbuffer_attributes);
  if (pbuffer_ == EGL_NO_SURFACE || !MakeCurrent(pbuffer_)) {
    REXLOG_ERROR("gles: the pbuffer could not be made current ({:#x})", eglGetError());
    Shutdown();
    return false;
  }
  QueryLimits();
  REXLOG_INFO("gles: EGL {}.{}, {} / {} / {}", major, minor, limits_.vendor, limits_.renderer,
              limits_.version);
  REXLOG_INFO(
      "gles: max texture {}, units {} (vertex {}), storage blocks vertex {} fragment {} ({} bytes), "
      "clip distance {}, clip control {}, S3TC {}, RGTC {}, BPTC {}, float targets {}, "
      "buffer storage {}, MSAA textures {}x colour {}x depth",
      limits_.max_texture_size, limits_.max_texture_units, limits_.max_vertex_texture_units,
      limits_.max_vertex_storage_blocks, limits_.max_fragment_storage_blocks,
      limits_.max_storage_block_size, limits_.clip_cull_distance, limits_.clip_control,
      limits_.texture_compression_s3tc, limits_.texture_compression_rgtc,
      limits_.texture_compression_bptc, limits_.color_buffer_float, limits_.buffer_storage,
      limits_.max_color_texture_samples, limits_.max_depth_texture_samples);
  REXLOG_INFO("gles: texture buffers up to {} texels (offset alignment {})",
              limits_.max_texture_buffer_size, limits_.texture_buffer_offset_alignment);
  // The translated shaders read their constants from a storage buffer; vertex shaders on a GPU with
  // none there (Mali) from a texture buffer of the same memory instead (the renderer checks its size).
  if (limits_.max_fragment_storage_blocks < 1 ||
      (limits_.max_vertex_storage_blocks < 1 && limits_.max_texture_buffer_size < 1)) {
    REXLOG_ERROR("gles: the device has no storage buffers in fragment shaders, or no way for vertex "
                 "shaders to read memory");
    Shutdown();
    return false;
  }
  return true;
}

void GlesContext::QueryLimits() {
  limits_.max_texture_size = GetInteger(GL_MAX_TEXTURE_SIZE);
  limits_.max_texture_units = GetInteger(GL_MAX_TEXTURE_IMAGE_UNITS);
  limits_.max_vertex_texture_units = GetInteger(GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS);
  limits_.max_vertex_storage_blocks = GetInteger(GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS);
  limits_.max_fragment_storage_blocks = GetInteger(GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS);
  limits_.max_storage_block_size = GetInteger(GL_MAX_SHADER_STORAGE_BLOCK_SIZE);
  limits_.max_texture_buffer_size = GetInteger(GL_MAX_TEXTURE_BUFFER_SIZE);
  limits_.texture_buffer_offset_alignment = std::max(1, GetInteger(GL_TEXTURE_BUFFER_OFFSET_ALIGNMENT));
  limits_.uniform_buffer_alignment = GetInteger(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT);
  limits_.storage_buffer_alignment = GetInteger(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT);
  limits_.max_vertex_attribs = GetInteger(GL_MAX_VERTEX_ATTRIBS);
  limits_.max_draw_buffers = GetInteger(GL_MAX_DRAW_BUFFERS);
  limits_.max_samples = GetInteger(GL_MAX_SAMPLES);
  limits_.max_color_texture_samples = std::max(1, GetInteger(GL_MAX_COLOR_TEXTURE_SAMPLES));
  limits_.max_depth_texture_samples = std::max(1, GetInteger(GL_MAX_DEPTH_TEXTURE_SAMPLES));
  if (limits_.uniform_buffer_alignment < 1) limits_.uniform_buffer_alignment = 256;
  if (limits_.storage_buffer_alignment < 1) limits_.storage_buffer_alignment = 256;
  const auto text = [](GLenum name) {
    const auto* value = reinterpret_cast<const char*>(glGetString(name));
    return std::string(value ? value : "");
  };
  limits_.vendor = text(GL_VENDOR);
  limits_.renderer = text(GL_RENDERER);
  limits_.version = text(GL_VERSION);
  // GL_EXTENSIONS through glGetStringi (the joined string is not in core ES 3).
  std::string joined;
  const GLint count = GetInteger(GL_NUM_EXTENSIONS);
  for (GLint i = 0; i < count; ++i) {
    if (const auto* name = reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, GLuint(i)))) {
      joined += name;
      joined += ' ';
    }
  }
  const char* extensions = joined.c_str();
  limits_.clip_cull_distance = HasExtension(extensions, "GL_EXT_clip_cull_distance");
  limits_.clip_control = HasExtension(extensions, "GL_EXT_clip_control");
  limits_.texture_compression_s3tc = HasExtension(extensions, "GL_EXT_texture_compression_s3tc") ||
                                     HasExtension(extensions, "GL_EXT_texture_compression_dxt1");
  limits_.texture_compression_rgtc = HasExtension(extensions, "GL_EXT_texture_compression_rgtc");
  limits_.texture_compression_bptc = HasExtension(extensions, "GL_EXT_texture_compression_bptc");
  limits_.color_buffer_float = HasExtension(extensions, "GL_EXT_color_buffer_float");
  limits_.color_buffer_half_float = HasExtension(extensions, "GL_EXT_color_buffer_half_float");
  limits_.buffer_storage = HasExtension(extensions, "GL_EXT_buffer_storage");
  if (HasExtension(extensions, "GL_EXT_disjoint_timer_query")) {
    // A timer with no bits measures nothing.
    GLint bits = 0;
    glGetQueryiv(GL_TIME_ELAPSED_EXT, GL_QUERY_COUNTER_BITS_EXT, &bits);
    while (glGetError() != GL_NO_ERROR) {
    }
    limits_.disjoint_timer_query = bits > 0;
    REXLOG_INFO("gles: GL_EXT_disjoint_timer_query, {} bits", bits);
  }
  if (HasExtension(extensions, "GL_EXT_texture_filter_anisotropic")) {
    GLfloat anisotropy = 1.0f;
    glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &anisotropy);
    limits_.max_anisotropy = std::max(1.0f, anisotropy);
  }
}

bool GlesContext::CreateShared(Shared& shared) {
  if (display_ == EGL_NO_DISPLAY || context_ == EGL_NO_CONTEXT) return false;
  const EGLint context_attributes[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 2,
                                       EGL_NONE};
  shared.context = eglCreateContext(display_, config_, context_, context_attributes);
  if (shared.context == EGL_NO_CONTEXT) {
    REXLOG_WARN("gles: no shared context ({:#x})", eglGetError());
    return false;
  }
  const EGLint pbuffer_attributes[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
  shared.surface = eglCreatePbufferSurface(display_, config_, pbuffer_attributes);
  if (shared.surface == EGL_NO_SURFACE) {
    REXLOG_WARN("gles: no pbuffer for the shared context ({:#x})", eglGetError());
    eglDestroyContext(display_, shared.context);
    shared.context = EGL_NO_CONTEXT;
    return false;
  }
  return true;
}

bool GlesContext::MakeSharedCurrent(const Shared& shared) {
  return eglMakeCurrent(display_, shared.surface, shared.surface, shared.context) == EGL_TRUE;
}

void GlesContext::ReleaseCurrent() {
  eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
}

void GlesContext::DestroyShared(Shared& shared) {
  if (shared.surface != EGL_NO_SURFACE) eglDestroySurface(display_, shared.surface);
  if (shared.context != EGL_NO_CONTEXT) eglDestroyContext(display_, shared.context);
  shared = {};
}

bool GlesContext::MakeCurrent(EGLSurface surface) {
  return eglMakeCurrent(display_, surface, surface, context_) == EGL_TRUE;
}

void GlesContext::RequestWindow(ANativeWindow* window) {
  std::lock_guard lock(window_mutex_);
  requested_window_ = window;
  window_requested_ = true;
}

void GlesContext::DestroyWindowSurface() {
  if (window_surface_ == EGL_NO_SURFACE) return;
  MakeCurrent(pbuffer_);
  eglDestroySurface(display_, window_surface_);
  window_surface_ = EGL_NO_SURFACE;
  current_window_ = nullptr;
  window_width_ = window_height_ = 0;
}

bool GlesContext::UpdateWindow() {
  ANativeWindow* window = nullptr;
  bool requested = false;
  {
    std::lock_guard lock(window_mutex_);
    requested = window_requested_;
    window = requested_window_;
    window_requested_ = false;
  }
  if (requested && window != current_window_) {
    DestroyWindowSurface();
    if (window) {
#ifdef __ANDROID__
      // The surface's buffers in the config's format (RGBA8).
      EGLint format = 0;
      eglGetConfigAttrib(display_, config_, EGL_NATIVE_VISUAL_ID, &format);
      ANativeWindow_setBuffersGeometry(window, 0, 0, format);
#endif
      window_surface_ = eglCreateWindowSurface(
          display_, config_, reinterpret_cast<EGLNativeWindowType>(window), nullptr);
      if (window_surface_ == EGL_NO_SURFACE || !MakeCurrent(window_surface_)) {
        REXLOG_ERROR("gles: the window surface could not be created ({:#x})", eglGetError());
        if (window_surface_ != EGL_NO_SURFACE) {
          eglDestroySurface(display_, window_surface_);
          window_surface_ = EGL_NO_SURFACE;
        }
        MakeCurrent(pbuffer_);
      } else {
        current_window_ = window;
        REXLOG_INFO("gles: presenting to the activity's surface");
      }
    }
  }
  if (window_surface_ != EGL_NO_SURFACE) {
    // Window surfaces follow the window's size: read it every frame.
    EGLint width = 0, height = 0;
    eglQuerySurface(display_, window_surface_, EGL_WIDTH, &width);
    eglQuerySurface(display_, window_surface_, EGL_HEIGHT, &height);
    window_width_ = width;
    window_height_ = height;
  }
  return window_surface_ != EGL_NO_SURFACE;
}

bool GlesContext::SwapBuffers() {
  if (window_surface_ == EGL_NO_SURFACE) return true;
  if (eglSwapBuffers(display_, window_surface_)) return true;
  const EGLint error = eglGetError();
  REXLOG_WARN("gles: eglSwapBuffers failed ({:#x}), dropping the window surface", error);
  DestroyWindowSurface();
  return false;
}

void GlesContext::SetSwapInterval(int32_t interval) {
  if (display_ != EGL_NO_DISPLAY) eglSwapInterval(display_, interval);
}

void GlesContext::Shutdown() {
  if (display_ == EGL_NO_DISPLAY) return;
  eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  if (window_surface_ != EGL_NO_SURFACE) eglDestroySurface(display_, window_surface_);
  if (pbuffer_ != EGL_NO_SURFACE) eglDestroySurface(display_, pbuffer_);
  if (context_ != EGL_NO_CONTEXT) eglDestroyContext(display_, context_);
  eglTerminate(display_);
  window_surface_ = pbuffer_ = EGL_NO_SURFACE;
  context_ = EGL_NO_CONTEXT;
  display_ = EGL_NO_DISPLAY;
  current_window_ = nullptr;
}

}  // namespace rex::graphics::gles
