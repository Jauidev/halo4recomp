#pragma once

// Translated Xenos shaders on OpenGL ES 3.2 (rex_gles): the SPIR-V the runtime translator makes
// for ShaderTarget::kGles (xenos_shader_common.h's XC_GLES branch) turned into GLSL ES 3.20 by
// SPIRV-Cross, then compiled per specialization and linked per (vertex, pixel) pair.
//
// Bindings every translated shader shares (set here, read by the renderer):
// - uniform block 0: the push constants (VertexShaderConstants, PixelShaderConstants,
//   SharedConstants: byte offsets into the heap), kPushConstantsBinding;
// - storage block 0: the heap (constants, fetch tables, patch records), read only;
// - storage block 1: the same heap for memory export writes;
// - one combined sampler per (fetch constant slot, dimension) the shader fetches, assigned a texture
//   unit when the program is linked (GlesProgram::textures).

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <GLES3/gl32.h>

namespace rex::graphics::gles {

inline constexpr GLuint kPushConstantsBinding = 0;
inline constexpr GLuint kColorOutputBinding = 1;
// xenos_shader_common.h XC_GLES's cbuffers (register b2-b4, space 5): heap ranges per draw.
inline constexpr GLuint kVertexConstantsBinding = 2;
inline constexpr GLuint kPixelConstantsBinding = 3;
inline constexpr GLuint kSharedConstantsBinding = 4;
inline constexpr uint32_t kConstantsSpace = 5;
inline constexpr char kVertexConstantsBlock[] = "XcVertexConstantsBlock";
inline constexpr char kPixelConstantsBlock[] = "XcPixelConstantsBlock";
inline constexpr char kSharedConstantsBlock[] = "XcSharedConstantsBlock";
// XenosRecomp's XcFetchTableBlock (register b6, space 5, XC_GLES vertex shaders): the draw's vertex
// fetch table (320 entries and the patch records entry), the heap range the renderer wrote it to.
inline constexpr GLuint kFetchTableBinding = 6;
inline constexpr char kFetchTableBlock[] = "XcFetchTableBlock";
inline constexpr uint32_t kFetchTableBytes = 321 * 16;
inline constexpr GLuint kHeapBinding = 0;
inline constexpr GLuint kExportHeapBinding = 1;
// The heap's texture buffer in vertex shaders that read it that way (XC_GLES_VERTEX_TEXEL).
inline constexpr char kHeapTexelsName[] = "xc_vheap";
inline constexpr uint32_t kTextureSlotCount = 32;

// xenos_shader_common.h's register spaces for the slot textures.
enum class TextureDimension : uint8_t {
  k2D = 0,
  k2DArray = 1,
  k3D = 2,
  kCube = 3,
};

// A vertex shader input: its location (graphics_system.cpp's usage table) and what it reads.
struct GlesVertexInput {
  uint32_t location = 0;   // XenosRecomp's location (up to 51)
  uint32_t attribute = 0;  // the GL attribute index it was given (compact: GL may have only 16)
  uint8_t numeric = 0;     // GlesNumeric: 0 float, 1 signed, 2 unsigned
};

struct GlesShaderTexture {
  std::string name;  // the combined sampler's uniform name in the GLSL
  uint8_t slot = 0;
  TextureDimension dimension = TextureDimension::k2D;
};

// One translated shader, specialization-independent.
struct GlesShaderSource {
  uint64_t hash = 0;
  bool pixel = false;
  std::string glsl;  // without the specialization defines
  std::vector<GlesShaderTexture> textures;
  std::vector<GlesVertexInput> vertex_inputs;  // vertex shaders
  std::vector<uint32_t> spec_constant_ids;
  bool reads_heap = false;
  bool writes_heap = false;
  bool heap_texels = false;  // reads the heap through the texture buffer xc_vheap (vertex, Mali)
  bool has_color_output = false;
  uint32_t spec_constants_mask = 0;
  uint32_t used_texture_mask = 0;
};

// SPIR-V to GLSL ES 3.20. False (with error) if SPIRV-Cross refuses the module.
bool TranslateSpirvToGlsl(const std::vector<uint32_t>& spirv, uint64_t hash, bool pixel,
                          GlesShaderSource& out, std::string& error);

// A specialization's values: id -> value (ids absent here are 0).
struct GlesSpecialization {
  // 0 (g_SpecConstants) and 100 + location (declared fetch formats) in practice.
  std::vector<std::pair<uint32_t, uint32_t>> values;
  uint64_t Hash() const;
};

struct GlesProgramTexture {
  GLint unit = 0;
  uint8_t slot = 0;
  TextureDimension dimension = TextureDimension::k2D;
  bool vertex = false;
};

struct GlesProgram {
  GLuint program = 0;
  std::vector<GlesProgramTexture> textures;
  std::vector<GlesVertexInput> vertex_inputs;
  bool reads_heap = false;
  bool writes_heap = false;
  bool has_color_output = false;
  // The unit of the heap's texture buffer (vertex shaders without storage buffers), else -1.
  GLint heap_texel_unit = -1;
};

class GlesContext;

// The render thread's shaders and programs. With StartCompiler, programs are translated, compiled
// and linked on a thread of their own (a context sharing the render thread's), as the Vulkan
// renderer builds pipelines in the background: a draw whose program is not linked yet is left
// out, the render thread never waits for the driver's compiler.
class GlesShaderCache {
 public:
  GlesShaderCache() = default;
  GlesShaderCache(const GlesShaderCache&) = delete;
  GlesShaderCache& operator=(const GlesShaderCache&) = delete;
  ~GlesShaderCache();

  // Render thread, after SetDiskCache. False if no shared context: programs are then made inline.
  bool StartCompiler(GlesContext& context);

  // The linked program, or null if either stage is not ready, the program is being made (pending
  // set) or it does not compile/link (logged once per pair).
  const GlesProgram* GetProgram(uint64_t vertex_hash, const GlesSpecialization& vertex_spec,
                                uint64_t pixel_hash, const GlesSpecialization& pixel_spec,
                                bool* pending = nullptr);

  void Clear();

  // Linked programs kept on disk (glGetProgramBinary) in folder, keyed by both stages' GLSL and the
  // driver (renderer and version strings): a driver update or another translation makes new keys.
  void SetDiskCache(const std::filesystem::path& folder, const std::string& driver);

  size_t program_count() const { return programs_.size(); }

 private:
  struct ProgramJob {
    uint64_t key = 0;
    uint64_t vertex_hash = 0;
    GlesSpecialization vertex_spec;
    uint64_t pixel_hash = 0;
    GlesSpecialization pixel_spec;
  };
  enum class LinkStatus { kLinked, kNotReady, kFailed };
  struct ProgramDone {
    uint64_t key = 0;
    LinkStatus status = LinkStatus::kFailed;
    GLuint program = 0;
    const GlesShaderSource* vertex = nullptr;
    const GlesShaderSource* pixel = nullptr;
    ProgramJob job;  // what was linked (remembered in programs.list)
  };

  // Programs linked in earlier runs (programs.list next to the binaries). Each is queued to the
  // compiler (behind the draws' own) once the translator has both its stages, which the title
  // registers while a level loads: linked from the binaries before a draw asks for them.
  void LoadKnownPrograms();
  void RememberProgram(const ProgramJob& job);
  void PreloadKnownPrograms();
  std::vector<ProgramJob> preload_;              // render thread
  std::unordered_set<uint64_t> known_programs_;  // keys in programs.list
  uint32_t preload_counter_ = 0;
  std::deque<ProgramJob> background_jobs_;       // compiler_mutex_: preloads, after jobs_
  std::unordered_set<uint64_t> background_keys_;  // compiler_mutex_: their keys
  // A draw asks for a program still queued as a preload: it joins the draws' queue.
  void PromoteBackgroundJob(uint64_t key);

  // The shader's GLSL, translated from the runtime translator's SPIR-V on first use. Null while
  // the translator has no SPIR-V for it (still being translated, or failed). The thread that
  // links programs only (the compiler's, else the render thread).
  const GlesShaderSource* GetSource(uint64_t hash, bool pixel);
  // Sources, stages and program binary: a linked program on the calling thread's context.
  LinkStatus LinkProgram(const ProgramJob& job, ProgramDone& done);
  // Render thread: the program's texture units and blocks, kept under its key.
  const GlesProgram* FinishProgram(const ProgramDone& done);
  void DrainCompiled();  // render thread: programs the compiler finished
  void CompilerMain(GlesContext* context);

  // The stage's final GLSL: the translation plus the precision and specialization lines.
  static std::string StageText(const GlesShaderSource& source, const GlesSpecialization& spec);
  GLuint CompileStage(const GlesShaderSource& source, const std::string& text, uint64_t key);
  GLuint LoadProgramBinary(uint64_t key);
  void SaveProgramBinary(GLuint program, uint64_t key);

  std::filesystem::path disk_folder_;
  uint64_t driver_hash_ = 0;
  bool binaries_supported_ = false;

  // The linking thread's (see GetSource).
  std::unordered_map<uint64_t, std::unique_ptr<GlesShaderSource>> sources_;
  std::unordered_map<uint64_t, bool> failed_sources_;
  std::unordered_map<uint64_t, GLuint> stages_;   // (hash, pixel, spec) -> shader object
  // The render thread's.
  std::unordered_map<uint64_t, std::unique_ptr<GlesProgram>> programs_;
  std::unordered_map<uint64_t, bool> failed_programs_;
  std::unordered_set<uint64_t> pending_;  // queued to the compiler, not drained yet
  // Stages the translator had not finished: asked for again after this time.
  std::unordered_map<uint64_t, std::chrono::steady_clock::time_point> retry_after_;

  // The compiler thread and its queues (compiler_mutex_).
  std::thread compiler_;
  std::mutex compiler_mutex_;
  std::condition_variable compiler_condition_;
  std::deque<ProgramJob> jobs_;
  std::vector<ProgramDone> done_;
  bool compiler_stop_ = false;
  bool compiler_running_ = false;
};

}  // namespace rex::graphics::gles
