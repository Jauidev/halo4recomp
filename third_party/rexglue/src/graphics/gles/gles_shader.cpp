#include "gles_shader.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>

#ifdef __ANDROID__
#include <pthread.h>
#endif

#include <smolv.h>
#include <spirv_glsl.hpp>
#include <xxhash.h>

#include <rex/graphics/xnative/shader_translator.h>
#include <rex/logging.h>

#include "gles_context.h"

namespace rex::graphics::gles {

namespace {

// xenos_shader_common.h's XC_GLES spaces: 0-3 the slot textures, 4 the samplers, 7 the heap,
// 8 the export heap.
constexpr uint32_t kHeapSpace = 7;
constexpr uint32_t kExportHeapSpace = 8;

// The spec constant kinds the defines are written for.
enum SpecKind : uint32_t { kSpecUint = 0, kSpecInt = 1, kSpecBool = 2, kSpecFloat = 3 };

uint64_t SourceKey(uint64_t hash, bool pixel) { return hash ^ (pixel ? 0x9E3779B97F4A7C15ull : 0); }

const char* DimensionName(TextureDimension dimension) {
  switch (dimension) {
    case TextureDimension::k2D: return "2d";
    case TextureDimension::k2DArray: return "2da";
    case TextureDimension::k3D: return "3d";
    case TextureDimension::kCube: return "cube";
  }
  return "x";
}

// After "#version" and the "#extension" lines SPIRV-Cross puts first: where statements may start.
size_t HeaderEnd(const std::string& glsl) {
  size_t position = 0;
  while (position < glsl.size()) {
    size_t end = glsl.find('\n', position);
    if (end == std::string::npos) end = glsl.size();
    const std::string_view line(glsl.data() + position, end - position);
    if (!(line.rfind("#version", 0) == 0 || line.rfind("#extension", 0) == 0 || line.empty())) {
      break;
    }
    position = end + 1;
  }
  return std::min(position, glsl.size());
}

void LogShaderInfo(GLuint object, bool program, const char* what, uint64_t a, uint64_t b) {
  GLint length = 0;
  if (program) {
    glGetProgramiv(object, GL_INFO_LOG_LENGTH, &length);
  } else {
    glGetShaderiv(object, GL_INFO_LOG_LENGTH, &length);
  }
  std::string log(size_t(std::max(length, 1)), '\0');
  if (length > 0) {
    if (program) {
      glGetProgramInfoLog(object, length, nullptr, log.data());
    } else {
      glGetShaderInfoLog(object, length, nullptr, log.data());
    }
  }
  REXLOG_ERROR("gles: {} {:016X}/{:016X} failed: {}", what, a, b, log.substr(0, 1500));
}

}  // namespace

uint64_t GlesSpecialization::Hash() const {
  return values.empty() ? 0 : XXH3_64bits(values.data(), values.size() * sizeof(values[0]));
}

bool TranslateSpirvToGlsl(const std::vector<uint32_t>& spirv, uint64_t hash, bool pixel,
                          GlesShaderSource& out, std::string& error) {
  out = {};
  out.hash = hash;
  out.pixel = pixel;
  try {
    spirv_cross::CompilerGLSL compiler(spirv);
    const spirv_cross::ShaderResources resources = compiler.get_shader_resources();

    // The push constants as uniform block 0 (emit_push_constant_as_uniform_buffer).
    for (const auto& resource : resources.push_constant_buffers) {
      compiler.set_decoration(resource.id, spv::DecorationBinding, kPushConstantsBinding);
    }
    // The constant banks and the shared constants (space 5, bindings 2-4): named for the program's
    // block lookup, bound per draw by the renderer.
    for (const auto& resource : resources.uniform_buffers) {
      if (compiler.get_decoration(resource.id, spv::DecorationDescriptorSet) != kConstantsSpace) {
        continue;
      }
      const uint32_t binding = compiler.get_decoration(resource.id, spv::DecorationBinding);
      const char* name = binding == kVertexConstantsBinding  ? kVertexConstantsBlock
                         : binding == kPixelConstantsBinding ? kPixelConstantsBlock
                         : binding == kSharedConstantsBinding ? kSharedConstantsBlock
                         : binding == kFetchTableBinding      ? kFetchTableBlock
                                                              : nullptr;
      if (!name) {
        error = "unexpected uniform buffer binding " + std::to_string(binding);
        return false;
      }
      compiler.set_name(resource.base_type_id, name);
      compiler.unset_decoration(resource.id, spv::DecorationDescriptorSet);
    }
    // The heap: read through space 7, written (memory export) through space 8.
    for (const auto& resource : resources.storage_buffers) {
      const uint32_t space = compiler.get_decoration(resource.id, spv::DecorationDescriptorSet);
      const bool export_heap = space == kExportHeapSpace;
      if (!export_heap && space != kHeapSpace) {
        error = "unexpected storage buffer in space " + std::to_string(space);
        return false;
      }
      compiler.set_decoration(resource.id, spv::DecorationBinding,
                              export_heap ? kExportHeapBinding : kHeapBinding);
      compiler.unset_decoration(resource.id, spv::DecorationDescriptorSet);
      (export_heap ? out.writes_heap : out.reads_heap) = true;
    }
    // XC_GLES_VERTEX_TEXEL: the heap as a texture buffer (space 7, a usamplerBuffer in the GLSL),
    // its unit given when the program is linked.
    for (const auto& resource : resources.separate_images) {
      if (compiler.get_decoration(resource.id, spv::DecorationDescriptorSet) != kHeapSpace) continue;
      compiler.set_name(resource.id, kHeapTexelsName);
      compiler.unset_decoration(resource.id, spv::DecorationBinding);
      compiler.unset_decoration(resource.id, spv::DecorationDescriptorSet);
      out.heap_texels = true;
    }
    // The vertex inputs' locations and numeric types (the renderer picks each attribute's format
    // and float/integer read from them).
    if (!pixel) {
      // XenosRecomp's locations go up to 51 (TEXCOORD15, POSITION7...) where GL ES may have only
      // 16 attributes: renumbered 0, 1, 2... in location order.
      struct Input {
        uint32_t location;
        spirv_cross::ID id;
        spirv_cross::TypeID base_type;
      };
      std::vector<Input> inputs;
      for (const auto& resource : resources.stage_inputs) {
        if (!compiler.has_decoration(resource.id, spv::DecorationLocation)) continue;
        inputs.push_back({compiler.get_decoration(resource.id, spv::DecorationLocation),
                          resource.id, resource.base_type_id});
      }
      std::sort(inputs.begin(), inputs.end(),
                [](const Input& a, const Input& b) { return a.location < b.location; });
      for (const auto& [location, id, base_type] : inputs) {
        const spirv_cross::SPIRType& type = compiler.get_type(base_type);
        GlesVertexInput input;
        input.location = location;
        input.attribute = uint32_t(out.vertex_inputs.size());
        input.numeric = type.basetype == spirv_cross::SPIRType::Int    ? 1
                        : type.basetype == spirv_cross::SPIRType::UInt ? 2
                                                                       : 0;
        compiler.set_decoration(id, spv::DecorationLocation, input.attribute);
        out.vertex_inputs.push_back(input);
      }
    }
    // Varyings by location: the vertex shader's outputs and the pixel shader's inputs get the
    // same names (xc_v<location>), so they match by name as well as by location when linked.
    for (const auto& resource : pixel ? resources.stage_inputs : resources.stage_outputs) {
      if (compiler.has_decoration(resource.id, spv::DecorationLocation)) {
        const uint32_t location = compiler.get_decoration(resource.id, spv::DecorationLocation);
        compiler.set_name(resource.id, "xc_v" + std::to_string(location));
      }
    }

    // Float colour outputs in fragment shaders: named xc_out<location> so NativeColorOutput
    // (exp_bias scale + format clamp + NaN->0) runs after xc_shader_main() before blending.
    struct ColorOutput {
      uint32_t location;
      uint32_t vecsize;
      std::string name;
    };
    std::vector<ColorOutput> color_outputs;
    if (pixel) {
      for (const auto& resource : resources.stage_outputs) {
        if (!compiler.has_decoration(resource.id, spv::DecorationLocation)) continue;
        const uint32_t location = compiler.get_decoration(resource.id, spv::DecorationLocation);
        const spirv_cross::SPIRType& type = compiler.get_type(resource.base_type_id);
        if (location >= 4 || !type.array.empty() ||
            type.basetype != spirv_cross::SPIRType::Float || type.vecsize < 1 || type.vecsize > 4) {
          continue;
        }
        std::string name = "xc_out" + std::to_string(location);
        compiler.set_name(resource.id, name);
        color_outputs.push_back({location, type.vecsize, std::move(name)});
      }
      std::sort(color_outputs.begin(), color_outputs.end(),
                [](const ColorOutput& a, const ColorOutput& b) { return a.location < b.location; });
    }

    // One combined sampler per (slot, dimension): the slot's texture and its own sampler.
    // Fetches without a sampler (HLSL Load: texelFetch) still need a sampler type in GLSL: a dummy
    // one, combined with the slot's texture like the others.
    compiler.build_dummy_sampler_for_combined_images();
    compiler.build_combined_image_samplers();
    for (const auto& remap : compiler.get_combined_image_samplers()) {
      if (compiler.get_name(remap.image_id) == kHeapTexelsName) continue;  // never sampled
      const uint32_t space = compiler.get_decoration(remap.image_id, spv::DecorationDescriptorSet);
      const uint32_t slot = compiler.get_decoration(remap.image_id, spv::DecorationBinding);
      if (space > 3 || slot >= kTextureSlotCount) {
        error = "unexpected texture in space " + std::to_string(space) + " binding " +
                std::to_string(slot);
        return false;
      }
      GlesShaderTexture texture;
      texture.slot = uint8_t(slot);
      texture.dimension = TextureDimension(space);
      texture.name = std::string(pixel ? "xc_ptex" : "xc_vtex") + std::to_string(slot) + "_" +
                     DimensionName(texture.dimension);
      // A slot both sampled and fetched (the dummy sampler) has two combined samplers: each its
      // own name and unit, the same texture bound to both.
      const auto taken = [&](const std::string& name) {
        return std::any_of(out.textures.begin(), out.textures.end(),
                           [&](const GlesShaderTexture& t) { return t.name == name; });
      };
      const std::string base = texture.name;
      for (uint32_t variant = 1; taken(texture.name); ++variant) {
        texture.name = base + "_" + std::to_string(variant);
      }
      // Units are given per program when it is linked (glUniform1i), never by layout(binding).
      compiler.set_name(remap.combined_id, texture.name);
      compiler.unset_decoration(remap.combined_id, spv::DecorationBinding);
      compiler.unset_decoration(remap.combined_id, spv::DecorationDescriptorSet);
      out.textures.push_back(std::move(texture));
    }

    spirv_cross::CompilerGLSL::Options options = compiler.get_common_options();
    options.version = 320;
    options.es = true;
    options.separate_shader_objects = false;
    options.enable_420pack_extension = false;
    options.emit_push_constant_as_uniform_buffer = true;
    options.vertex.fixup_clipspace = true;  // D3D's [0, w] depth to GL's [-w, w]
    options.vertex.flip_vert_y = true;      // rows as the guest writes them (see the renderer)
    options.vertex.support_nonzero_base_instance = false;
    options.fragment.default_float_precision = spirv_cross::CompilerGLSL::Options::Highp;
    options.fragment.default_int_precision = spirv_cross::CompilerGLSL::Options::Highp;
    compiler.set_common_options(options);

    out.glsl = compiler.compile();

    if (pixel && !color_outputs.empty()) {
      size_t main_pos = out.glsl.find("\nvoid main()");
      if (main_pos != std::string::npos) {
        ++main_pos;
      } else if (out.glsl.rfind("void main()", 0) == 0) {
        main_pos = 0;
      }
      if (main_pos != std::string::npos) {
        out.glsl.replace(main_pos, 11, "void xc_shader_main()");
        static constexpr char kColorOutputHelpers[] =
            "struct XcColorTarget {\n"
            "  vec4 scale;\n"
            "  vec4 minimum;\n"
            "  vec4 maximum;\n"
            "};\n"
            "layout(std140, binding = 1) uniform XcColorOutputBlock {\n"
            "  XcColorTarget xc_co[4];\n"
            "};\n"
            "vec4 xc_apply_color_output(vec4 color, XcColorTarget target) {\n"
            "  vec4 scaled = color * target.scale;\n"
            "  bvec4 bounded = lessThanEqual(target.minimum, target.maximum);\n"
            "  vec4 finite = mix(scaled, vec4(0.0), isnan(scaled));\n"
            "  vec4 clamped = clamp(finite, target.minimum, target.maximum);\n"
            "  return mix(scaled, clamped, bounded);\n"
            "}\n";
        out.glsl.insert(main_pos, kColorOutputHelpers);
        std::string wrapper = "\nvoid main() {\n  xc_shader_main();\n";
        for (const ColorOutput& output : color_outputs) {
          switch (output.vecsize) {
            case 4:
              wrapper += "  " + output.name + " = xc_apply_color_output(" + output.name +
                         ", xc_co[" + std::to_string(output.location) + "]);\n";
              break;
            case 3:
              wrapper += "  " + output.name + " = xc_apply_color_output(vec4(" + output.name +
                         ", 0.0), xc_co[" + std::to_string(output.location) + "]).xyz;\n";
              break;
            case 2:
              wrapper += "  " + output.name + " = xc_apply_color_output(vec4(" + output.name +
                         ", 0.0, 0.0), xc_co[" + std::to_string(output.location) + "]).xy;\n";
              break;
            default:
              wrapper += "  " + output.name + " = xc_apply_color_output(vec4(" + output.name +
                         ", 0.0, 0.0, 0.0), xc_co[" + std::to_string(output.location) + "]).x;\n";
              break;
          }
        }
        wrapper += "}\n";
        out.glsl += wrapper;
        out.has_color_output = true;
      }
    }

    for (const auto& constant : compiler.get_specialization_constants()) {
      const spirv_cross::SPIRConstant& value = compiler.get_constant(constant.id);
      const spirv_cross::SPIRType& type = compiler.get_type(value.constant_type);
      uint32_t kind = kSpecUint;
      if (type.basetype == spirv_cross::SPIRType::Int) {
        kind = kSpecInt;
      } else if (type.basetype == spirv_cross::SPIRType::Boolean) {
        kind = kSpecBool;
      } else if (type.basetype == spirv_cross::SPIRType::Float) {
        kind = kSpecFloat;
      }
      out.spec_constant_ids.push_back(constant.constant_id | (kind << 24));
    }
  } catch (const std::exception& exception) {
    error = exception.what();
    return false;
  }
  return true;
}

GlesShaderCache::~GlesShaderCache() { Clear(); }

bool GlesShaderCache::StartCompiler(GlesContext& context) {
  if (compiler_running_) return true;
  if (const char* value = std::getenv("XPORT_GLES_ASYNC_PROGRAMS"); value && *value == '0') {
    REXLOG_INFO("gles: programs linked on the render thread (XPORT_GLES_ASYNC_PROGRAMS=0)");
    return false;
  }
  {
    std::lock_guard lock(compiler_mutex_);
    compiler_stop_ = false;
  }
  // The shared context is made here (render thread), made current on the compiler's thread.
  auto shared = std::make_shared<GlesContext::Shared>();
  if (!context.CreateShared(*shared)) return false;
  compiler_running_ = true;
  compiler_ = std::thread([this, &context, shared] {
#ifdef __ANDROID__
    pthread_setname_np(pthread_self(), "XpGlesCompiler");
#endif
    if (!context.MakeSharedCurrent(*shared)) {
      REXLOG_WARN("gles: the compiler's context could not be made current ({:#x})", eglGetError());
      std::lock_guard lock(compiler_mutex_);
      compiler_stop_ = true;
      // Everything queued so far comes back not ready: the render thread links it itself.
      for (const ProgramJob& job : jobs_) done_.push_back({job.key, LinkStatus::kNotReady});
      jobs_.clear();
      background_jobs_.clear();
      background_keys_.clear();
    } else {
      CompilerMain(&context);
      // Its objects (stages) go with this context's thread: shared objects stay alive in the other.
      for (auto& [key, stage] : stages_) {
        if (stage) glDeleteShader(stage);
      }
      stages_.clear();
      context.ReleaseCurrent();
    }
    context.DestroyShared(*shared);
  });
  REXLOG_INFO("gles: programs are linked on a compiler thread");
  return true;
}

void GlesShaderCache::CompilerMain(GlesContext* context) {
  (void)context;
  while (true) {
    ProgramJob job;
    {
      std::unique_lock lock(compiler_mutex_);
      compiler_condition_.wait(lock, [this] {
        return compiler_stop_ || !jobs_.empty() || !background_jobs_.empty();
      });
      if (compiler_stop_) return;
      // The draws' programs first, then the preloads.
      std::deque<ProgramJob>& queue = !jobs_.empty() ? jobs_ : background_jobs_;
      job = std::move(queue.front());
      queue.pop_front();
      background_keys_.erase(job.key);
    }
    ProgramDone done;
    done.key = job.key;
    done.status = LinkProgram(job, done);
    done.job = job;
    if (done.status == LinkStatus::kLinked) {
      // Linked before the render thread uses it (objects another context changed are only
      // guaranteed complete once the changing context finished).
      glFinish();
    }
    std::lock_guard lock(compiler_mutex_);
    done_.push_back(done);
  }
}

void GlesShaderCache::DrainCompiled() {
  // At most 48 a call: a burst of preloads (each made current, its units set) spread over frames.
  constexpr size_t kMaximumPerDrain = 48;
  std::vector<ProgramDone> done;
  {
    std::lock_guard lock(compiler_mutex_);
    if (done_.empty()) return;
    if (done_.size() <= kMaximumPerDrain) {
      done.swap(done_);
    } else {
      done.assign(done_.begin(), done_.begin() + kMaximumPerDrain);
      done_.erase(done_.begin(), done_.begin() + kMaximumPerDrain);
    }
  }
  for (const ProgramDone& result : done) {
    pending_.erase(result.key);
    switch (result.status) {
      case LinkStatus::kLinked:
        FinishProgram(result);
        break;
      case LinkStatus::kFailed:
        failed_programs_.emplace(result.key, true);
        break;
      case LinkStatus::kNotReady:
        // A stage the translator has not finished: asked for again in a while.
        retry_after_[result.key] = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
        break;
    }
  }
}

void GlesShaderCache::Clear() {
  if (compiler_running_) {
    {
      std::lock_guard lock(compiler_mutex_);
      compiler_stop_ = true;
    }
    compiler_condition_.notify_all();
    if (compiler_.joinable()) compiler_.join();
    compiler_running_ = false;
    // Linked but never drained.
    for (const ProgramDone& done : done_) {
      if (done.program) glDeleteProgram(done.program);
    }
    done_.clear();
    jobs_.clear();
    background_jobs_.clear();
    background_keys_.clear();
    pending_.clear();
  }
  for (auto& [key, program] : programs_) {
    if (program && program->program) glDeleteProgram(program->program);
  }
  for (auto& [key, stage] : stages_) {
    if (stage) glDeleteShader(stage);
  }
  programs_.clear();
  stages_.clear();
  sources_.clear();
  failed_sources_.clear();
  failed_programs_.clear();
  retry_after_.clear();
}

const GlesShaderSource* GlesShaderCache::GetSource(uint64_t hash, bool pixel) {
  const uint64_t key = SourceKey(hash, pixel);
  if (const auto found = sources_.find(key); found != sources_.end()) return found->second.get();
  if (failed_sources_.count(key)) return nullptr;
  const xnative::RuntimeShader* shader = xnative::FindRuntimeShader(hash);
  if (!shader || shader->smolv.empty()) return nullptr;  // not translated (yet)

  const size_t spirv_size =
      smolv::GetDecodedBufferSize(shader->smolv.data(), shader->smolv.size());
  std::vector<uint32_t> spirv((spirv_size + 3) / 4);
  std::string error;
  auto source = std::make_unique<GlesShaderSource>();
  if (!spirv_size || !smolv::Decode(shader->smolv.data(), shader->smolv.size(), spirv.data(),
                                    spirv.size() * 4)) {
    error = "SMOL-V decoding failed";
  } else if (TranslateSpirvToGlsl(spirv, hash, pixel, *source, error)) {
    source->spec_constants_mask = shader->entry.specConstantsMask;
    source->used_texture_mask = shader->entry.usedTextureMask;
    const GlesShaderSource* result = source.get();
    sources_.emplace(key, std::move(source));
    return result;
  }
  REXLOG_ERROR("gles: {} shader {:016X} not converted to GLSL ES: {}", pixel ? "pixel" : "vertex",
               hash, error.substr(0, 600));
  failed_sources_.emplace(key, true);
  return nullptr;
}

std::string GlesShaderCache::StageText(const GlesShaderSource& source,
                                       const GlesSpecialization& spec) {
  std::string text = source.glsl;
  std::string prologue;
  // ES gives sampler3D and sampler2DArray no default precision, and the 2D/cube default is lowp:
  // every fetch at full precision.
  prologue +=
      "precision highp float;\nprecision highp int;\nprecision highp sampler2D;\n"
      "precision highp sampler2DArray;\nprecision highp sampler3D;\nprecision highp samplerCube;\n";
  for (const uint32_t packed : source.spec_constant_ids) {
    const uint32_t id = packed & 0xFFFFFFu;
    const uint32_t kind = packed >> 24;
    uint32_t value = 0;
    for (const auto& [spec_id, spec_value] : spec.values) {
      if (spec_id == id) value = spec_value;
    }
    char line[96];
    switch (kind) {
      case kSpecInt:
        std::snprintf(line, sizeof(line), "#define SPIRV_CROSS_CONSTANT_ID_%u %d\n", id,
                      int32_t(value));
        break;
      case kSpecBool:
        std::snprintf(line, sizeof(line), "#define SPIRV_CROSS_CONSTANT_ID_%u %s\n", id,
                      value ? "true" : "false");
        break;
      case kSpecFloat: {
        float f;
        std::memcpy(&f, &value, sizeof(f));
        std::snprintf(line, sizeof(line), "#define SPIRV_CROSS_CONSTANT_ID_%u %.9g\n", id,
                      double(f));
        break;
      }
      default:
        std::snprintf(line, sizeof(line), "#define SPIRV_CROSS_CONSTANT_ID_%u %uu\n", id, value);
        break;
    }
    prologue += line;
  }
  text.insert(HeaderEnd(text), prologue);
  return text;
}

GLuint GlesShaderCache::CompileStage(const GlesShaderSource& source, const std::string& text,
                                     uint64_t key) {
  if (const auto found = stages_.find(key); found != stages_.end()) return found->second;
  const GLuint shader = glCreateShader(source.pixel ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
  const char* text_pointer = text.c_str();
  const GLint text_length = GLint(text.size());
  glShaderSource(shader, 1, &text_pointer, &text_length);
  glCompileShader(shader);
  GLint compiled = GL_FALSE;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
  if (!compiled) {
    LogShaderInfo(shader, false, source.pixel ? "pixel shader compile" : "vertex shader compile",
                  source.hash, key);
    // The text the driver refused, next to the program binaries' folder (gles-failed/), to read.
    if (!disk_folder_.empty()) {
      const std::filesystem::path folder = disk_folder_.parent_path() / "gles-failed";
      std::error_code error;
      std::filesystem::create_directories(folder, error);
      char name[48];
      std::snprintf(name, sizeof(name), "%016llX.%s", static_cast<unsigned long long>(source.hash),
                    source.pixel ? "frag" : "vert");
      if (FILE* file = std::fopen((folder / name).string().c_str(), "wb")) {
        std::fwrite(text.data(), 1, text.size(), file);
        std::fclose(file);
      }
    }
    glDeleteShader(shader);
    stages_.emplace(key, 0);
    return 0;
  }
  stages_.emplace(key, shader);
  return shader;
}

void GlesShaderCache::SetDiskCache(const std::filesystem::path& folder, const std::string& driver) {
  GLint formats = 0;
  glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &formats);
  binaries_supported_ = formats > 0 && !folder.empty();
  if (!binaries_supported_) {
    REXLOG_INFO("gles: no program binaries ({} formats): programs are compiled every run",
                formats);
    return;
  }
  disk_folder_ = folder;
  driver_hash_ = XXH3_64bits(driver.data(), driver.size());
  std::error_code error;
  std::filesystem::create_directories(disk_folder_, error);
  REXLOG_INFO("gles: program binaries in {}", disk_folder_.string());
  LoadKnownPrograms();
}

namespace {
constexpr uint32_t kProgramBinaryMagic = 0x50424C47;  // "GLBP"
struct ProgramBinaryHeader {
  uint32_t magic;
  uint32_t format;
  uint32_t size;
  uint32_t padding;
  uint64_t key;
};
}  // namespace

GLuint GlesShaderCache::LoadProgramBinary(uint64_t key) {
  if (!binaries_supported_) return 0;
  char name[32];
  std::snprintf(name, sizeof(name), "%016llX.glp", static_cast<unsigned long long>(key));
  FILE* file = std::fopen((disk_folder_ / name).string().c_str(), "rb");
  if (!file) return 0;
  ProgramBinaryHeader header{};
  std::vector<uint8_t> binary;
  bool valid = std::fread(&header, sizeof(header), 1, file) == 1 &&
               header.magic == kProgramBinaryMagic && header.key == key && header.size &&
               header.size < (64u << 20);
  if (valid) {
    binary.resize(header.size);
    valid = std::fread(binary.data(), 1, binary.size(), file) == binary.size();
  }
  std::fclose(file);
  if (!valid) return 0;
  const GLuint program = glCreateProgram();
  glProgramBinary(program, header.format, binary.data(), GLsizei(binary.size()));
  GLint linked = GL_FALSE;
  glGetProgramiv(program, GL_LINK_STATUS, &linked);
  if (!linked) {
    // Another driver build refused it: compiled and stored again.
    glDeleteProgram(program);
    return 0;
  }
  return program;
}

void GlesShaderCache::SaveProgramBinary(GLuint program, uint64_t key) {
  if (!binaries_supported_) return;
  GLint length = 0;
  glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &length);
  if (length <= 0) return;
  std::vector<uint8_t> binary(static_cast<size_t>(length));
  GLenum format = 0;
  GLsizei written = 0;
  glGetProgramBinary(program, length, &written, &format, binary.data());
  if (written <= 0) return;
  char name[32];
  std::snprintf(name, sizeof(name), "%016llX.glp", static_cast<unsigned long long>(key));
  const std::filesystem::path path = disk_folder_ / name;
  std::filesystem::path temporary = path;
  temporary += ".tmp";
  FILE* file = std::fopen(temporary.string().c_str(), "wb");
  if (!file) return;
  const ProgramBinaryHeader header{kProgramBinaryMagic, format, uint32_t(written), 0, key};
  const bool ok = std::fwrite(&header, sizeof(header), 1, file) == 1 &&
                  std::fwrite(binary.data(), 1, size_t(written), file) == size_t(written);
  std::fclose(file);
  std::error_code error;
  if (ok) {
    std::filesystem::rename(temporary, path, error);
  } else {
    std::filesystem::remove(temporary, error);
  }
}

const GlesProgram* GlesShaderCache::GetProgram(uint64_t vertex_hash,
                                               const GlesSpecialization& vertex_spec,
                                               uint64_t pixel_hash,
                                               const GlesSpecialization& pixel_spec,
                                               bool* pending) {
  if (pending) *pending = false;
  if (compiler_running_) {
    DrainCompiled();
    if ((++preload_counter_ & 255u) == 0 && !preload_.empty()) PreloadKnownPrograms();
  }
  uint64_t key_words[4] = {vertex_hash, vertex_spec.Hash(), pixel_hash, pixel_spec.Hash()};
  const uint64_t key = XXH3_64bits(key_words, sizeof(key_words));
  if (const auto found = programs_.find(key); found != programs_.end()) return found->second.get();
  if (failed_programs_.count(key)) return nullptr;
  if (const auto retry = retry_after_.find(key); retry != retry_after_.end()) {
    if (std::chrono::steady_clock::now() < retry->second) {
      if (pending) *pending = true;
      return nullptr;
    }
    retry_after_.erase(retry);
  }

  ProgramJob job{key, vertex_hash, vertex_spec, pixel_hash, pixel_spec};
  if (compiler_running_) {
    if (pending) *pending = true;
    if (pending_.count(key)) {
      PromoteBackgroundJob(key);
      return nullptr;
    }
    bool queued = false;
    {
      std::lock_guard lock(compiler_mutex_);
      if (!compiler_stop_) {
        jobs_.push_back(std::move(job));
        queued = true;
      }
    }
    if (queued) {
      pending_.insert(key);
      compiler_condition_.notify_one();
      return nullptr;
    }
    // The compiler thread could not start its context: linked here.
    if (pending) *pending = false;
    job = ProgramJob{key, vertex_hash, vertex_spec, pixel_hash, pixel_spec};
  }
  ProgramDone done;
  done.key = key;
  done.status = LinkProgram(job, done);
  done.job = job;
  switch (done.status) {
    case LinkStatus::kLinked:
      return FinishProgram(done);
    case LinkStatus::kFailed:
      failed_programs_.emplace(key, true);
      return nullptr;
    case LinkStatus::kNotReady:
      return nullptr;  // retried on the next draw
  }
  return nullptr;
}

GlesShaderCache::LinkStatus GlesShaderCache::LinkProgram(const ProgramJob& job, ProgramDone& done) {
  const uint64_t vertex_hash = job.vertex_hash, pixel_hash = job.pixel_hash;
  const GlesSpecialization& vertex_spec = job.vertex_spec;
  const GlesSpecialization& pixel_spec = job.pixel_spec;
  const GlesShaderSource* vertex = GetSource(vertex_hash, false);
  // No pixel shader (depth-only passes: shadow maps): an empty fragment shader.
  static const GlesShaderSource kDepthOnly = [] {
    GlesShaderSource source;
    source.pixel = true;
    source.glsl = "#version 320 es\nvoid main() {}\n";
    return source;
  }();
  const GlesShaderSource* pixel = pixel_hash ? GetSource(pixel_hash, true) : &kDepthOnly;
  if (!vertex || !pixel) return LinkStatus::kNotReady;

  const std::string vertex_text = StageText(*vertex, vertex_spec);
  const std::string pixel_text = StageText(*pixel, pixel_spec);
  // XPORT_GLES_DUMP_GLSL=all | <hash>[,<hash>...] (diagnostic, for Arm's Mali Offline Compiler):
  // the stages' final text as the driver compiles it, into native-cache/gles-glsl/
  // <shader hash>_<specialization hash>.vert/.frag, and the program's pair in programs.txt.
  static const std::string dump_list = [] {
    const char* value = std::getenv("XPORT_GLES_DUMP_GLSL");
    return std::string(value ? value : "");
  }();
  if (!dump_list.empty() && !disk_folder_.empty()) {
    const std::filesystem::path folder = disk_folder_.parent_path() / "gles-glsl";
    const auto dump = [&](uint64_t hash, const GlesSpecialization& spec, bool is_pixel,
                          const std::string& text) -> std::string {
      char name[64];
      std::snprintf(name, sizeof(name), "%016llX_%016llX.%s", static_cast<unsigned long long>(hash),
                    static_cast<unsigned long long>(spec.Hash()), is_pixel ? "frag" : "vert");
      if (dump_list != "all" && dump_list.find(std::string(name, 16)) == std::string::npos) {
        return name;
      }
      std::error_code ignored;
      std::filesystem::create_directories(folder, ignored);
      if (!std::filesystem::exists(folder / name, ignored)) {
        if (FILE* file = std::fopen((folder / name).string().c_str(), "wb")) {
          std::fwrite(text.data(), 1, text.size(), file);
          std::fclose(file);
        }
      }
      return name;
    };
    const std::string vertex_name = dump(vertex_hash, vertex_spec, false, vertex_text);
    const std::string pixel_name =
        pixel_hash ? dump(pixel_hash, pixel_spec, true, pixel_text) : std::string("-");
    if (FILE* file = std::fopen((folder / "programs.txt").string().c_str(), "ab")) {
      std::fprintf(file, "%016llX %s %s\n", static_cast<unsigned long long>(job.key),
                   vertex_name.c_str(), pixel_name.c_str());
      std::fclose(file);
    }
  }
  const uint64_t vertex_key = XXH3_64bits(vertex_text.data(), vertex_text.size());
  const uint64_t pixel_key = XXH3_64bits(pixel_text.data(), pixel_text.size()) ^ 1u;
  const uint64_t binary_words[3] = {vertex_key, pixel_key, driver_hash_};
  const uint64_t binary_key = XXH3_64bits(binary_words, sizeof(binary_words));

  // A program linked in an earlier run, else compiled, linked and kept for the next one.
  GLuint program = LoadProgramBinary(binary_key);
  if (!program) {
    const GLuint vertex_stage = CompileStage(*vertex, vertex_text, vertex_key);
    const GLuint pixel_stage = CompileStage(*pixel, pixel_text, pixel_key);
    if (!vertex_stage || !pixel_stage) return LinkStatus::kFailed;
    program = glCreateProgram();
    if (binaries_supported_) {
      glProgramParameteri(program, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    }
    glAttachShader(program, vertex_stage);
    glAttachShader(program, pixel_stage);
    glLinkProgram(program);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) {
      LogShaderInfo(program, true, "program link", vertex_hash, pixel_hash);
      glDeleteProgram(program);
      return LinkStatus::kFailed;
    }
    glDetachShader(program, vertex_stage);
    glDetachShader(program, pixel_stage);
    SaveProgramBinary(program, binary_key);
  }
  done.program = program;
  done.vertex = vertex;
  done.pixel = pixel;
  return LinkStatus::kLinked;
}

namespace {
constexpr uint32_t kProgramListMagic = 0x4C504C47;  // "GLPL"
constexpr char kProgramListName[] = "programs.list";

void WriteSpecialization(FILE* file, const GlesSpecialization& spec) {
  const uint32_t count = uint32_t(spec.values.size());
  std::fwrite(&count, sizeof(count), 1, file);
  if (count) std::fwrite(spec.values.data(), sizeof(spec.values[0]), count, file);
}

bool ReadSpecialization(FILE* file, GlesSpecialization& spec) {
  uint32_t count = 0;
  if (std::fread(&count, sizeof(count), 1, file) != 1 || count > 256) return false;
  spec.values.resize(count);
  return !count || std::fread(spec.values.data(), sizeof(spec.values[0]), count, file) == count;
}
}  // namespace

// programs.list: the magic, then records {vertex hash, pixel hash, vertex specialization, pixel
// specialization}, each specialization a count and its (id, value) pairs. Appended as programs
// link; a torn last record (a crash mid-write) ends the reading.
void GlesShaderCache::LoadKnownPrograms() {
  preload_.clear();
  known_programs_.clear();
  if (disk_folder_.empty()) return;
  if (const char* value = std::getenv("XPORT_GLES_PRELOAD_PROGRAMS"); value && *value == '0') {
    return;
  }
  FILE* file = std::fopen((disk_folder_ / kProgramListName).string().c_str(), "rb");
  if (!file) return;
  uint32_t magic = 0;
  if (std::fread(&magic, sizeof(magic), 1, file) == 1 && magic == kProgramListMagic) {
    while (true) {
      ProgramJob job;
      if (std::fread(&job.vertex_hash, sizeof(job.vertex_hash), 1, file) != 1 ||
          std::fread(&job.pixel_hash, sizeof(job.pixel_hash), 1, file) != 1 ||
          !ReadSpecialization(file, job.vertex_spec) || !ReadSpecialization(file, job.pixel_spec)) {
        break;
      }
      const uint64_t key_words[4] = {job.vertex_hash, job.vertex_spec.Hash(), job.pixel_hash,
                                     job.pixel_spec.Hash()};
      job.key = XXH3_64bits(key_words, sizeof(key_words));
      if (known_programs_.insert(job.key).second) preload_.push_back(std::move(job));
    }
  }
  std::fclose(file);
  REXLOG_INFO("gles: {} programs from earlier runs to link ahead of their draws", preload_.size());
}

void GlesShaderCache::RememberProgram(const ProgramJob& job) {
  if (disk_folder_.empty() || !job.key || !known_programs_.insert(job.key).second) return;
  const std::filesystem::path path = disk_folder_ / kProgramListName;
  std::error_code error;
  const bool fresh = !std::filesystem::exists(path, error) || std::filesystem::file_size(path, error) == 0;
  FILE* file = std::fopen(path.string().c_str(), "ab");
  if (!file) return;
  if (fresh) std::fwrite(&kProgramListMagic, sizeof(kProgramListMagic), 1, file);
  std::fwrite(&job.vertex_hash, sizeof(job.vertex_hash), 1, file);
  std::fwrite(&job.pixel_hash, sizeof(job.pixel_hash), 1, file);
  WriteSpecialization(file, job.vertex_spec);
  WriteSpecialization(file, job.pixel_spec);
  std::fclose(file);
}

void GlesShaderCache::PreloadKnownPrograms() {
  // Those whose stages the translator has now (a level's shaders, registered while it loads).
  const auto translated = [](uint64_t hash) {
    const xnative::RuntimeShader* shader = xnative::FindRuntimeShader(hash);
    return shader && !shader->smolv.empty();
  };
  std::vector<ProgramJob> ready;
  std::erase_if(preload_, [&](ProgramJob& job) {
    if (programs_.count(job.key) || failed_programs_.count(job.key) || pending_.count(job.key)) {
      return true;
    }
    if (!translated(job.vertex_hash) || (job.pixel_hash && !translated(job.pixel_hash))) {
      return false;
    }
    pending_.insert(job.key);
    ready.push_back(std::move(job));
    return true;
  });
  if (ready.empty()) return;
  {
    std::lock_guard lock(compiler_mutex_);
    for (ProgramJob& job : ready) {
      background_keys_.insert(job.key);
      background_jobs_.push_back(std::move(job));
    }
  }
  compiler_condition_.notify_one();
}

void GlesShaderCache::PromoteBackgroundJob(uint64_t key) {
  std::lock_guard lock(compiler_mutex_);
  if (!background_keys_.erase(key)) return;
  const auto found = std::find_if(background_jobs_.begin(), background_jobs_.end(),
                                  [key](const ProgramJob& job) { return job.key == key; });
  if (found == background_jobs_.end()) return;
  jobs_.push_back(std::move(*found));
  background_jobs_.erase(found);
}

const GlesProgram* GlesShaderCache::FinishProgram(const ProgramDone& done) {
  RememberProgram(done.job);
  const uint64_t key = done.key;
  const GLuint program = done.program;
  const GlesShaderSource* vertex = done.vertex;
  const GlesShaderSource* pixel = done.pixel;
  auto result = std::make_unique<GlesProgram>();
  result->program = program;
  result->vertex_inputs = vertex->vertex_inputs;
  result->reads_heap = vertex->reads_heap || pixel->reads_heap;
  result->writes_heap = vertex->writes_heap || pixel->writes_heap;
  result->has_color_output = pixel->has_color_output;
  // Texture units: the vertex shader's samplers first, then the pixel shader's.
  glUseProgram(program);
  GLint unit = 0;
  for (const GlesShaderSource* stage : {vertex, pixel}) {
    for (const GlesShaderTexture& texture : stage->textures) {
      const GLint location = glGetUniformLocation(program, texture.name.c_str());
      if (location < 0) continue;  // optimized out by the driver
      glUniform1i(location, unit);
      result->textures.push_back({unit, texture.slot, texture.dimension, !stage->pixel});
      ++unit;
    }
  }
  // The heap's texture buffer after the textures.
  if (vertex->heap_texels) {
    const GLint location = glGetUniformLocation(program, kHeapTexelsName);
    if (location >= 0) {
      glUniform1i(location, unit);
      result->heap_texel_unit = unit;
      ++unit;
    }
  }
  // The push constants and colour-output blocks (explicitly bound for drivers that ignore layout).
  GLint block_count = 0;
  glGetProgramiv(program, GL_ACTIVE_UNIFORM_BLOCKS, &block_count);
  const GLuint color_output_block = glGetUniformBlockIndex(program, "XcColorOutputBlock");
  const GLuint vertex_constants_block = glGetUniformBlockIndex(program, kVertexConstantsBlock);
  const GLuint pixel_constants_block = glGetUniformBlockIndex(program, kPixelConstantsBlock);
  const GLuint shared_constants_block = glGetUniformBlockIndex(program, kSharedConstantsBlock);
  const GLuint fetch_table_block = glGetUniformBlockIndex(program, kFetchTableBlock);
  for (GLint block = 0; block < block_count; ++block) {
    const GLuint index = GLuint(block);
    glUniformBlockBinding(program, index,
                          index == color_output_block       ? kColorOutputBinding
                          : index == vertex_constants_block ? kVertexConstantsBinding
                          : index == pixel_constants_block  ? kPixelConstantsBinding
                          : index == shared_constants_block ? kSharedConstantsBinding
                          : index == fetch_table_block      ? kFetchTableBinding
                                                            : kPushConstantsBinding);
  }
  const GlesProgram* pointer = result.get();
  programs_.emplace(key, std::move(result));
  return pointer;
}

}  // namespace rex::graphics::gles
