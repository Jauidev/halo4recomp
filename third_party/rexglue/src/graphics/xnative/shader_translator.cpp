#include <rex/graphics/xnative/shader_translator.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include <smolv.h>
#include <xxhash.h>

#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/platform.h>

#if REX_PLATFORM_WINDOWS
#include <windows.h>
#include <objbase.h>
#else
#include <dlfcn.h>
#endif
#include <dxcapi.h>

#if (XPORT_TITLE_ID == 0x4D5308AB || (XPORT_TITLE_ID == 0x4D5307E6 || XPORT_TITLE_ID == 0x4D530919))
#include <atomic>
#include <condition_variable>
#include <deque>
#include <thread>
#if !REX_PLATFORM_WINDOWS
#include <pthread.h>
#include <sys/resource.h>
#endif
#endif

#include "xenos_recomp_bridge.h"

namespace rex::graphics::xnative {
namespace {

// tools/shaders/xenos_shader_common.h, the header tools/shaders.py hands XenosRecomp (embedded by
// cmake/rexglue.cmake).
const char kShaderCommon[] = {
#include "xenos_shader_common.inc"
    0};

// Bump when a translation would change (XenosRecomp patches, DXC arguments), so that the disk
// entries of an older one are translated again.
constexpr uint32_t kTranslatorVersion = 30;  // 30: co-issued scalar sources read before the vector write (xcCoissue), 29: NaN vertex positions sent outside the view + mini vfetch index snapshot, 28: Xenos 16-bit vertex fetch LSB-first + declaration element endian + 32 texture slots (s0-s31), 27: declared fetch formats (specialization constants 100 + location), 26: patch fetch plan and records (specialization bit 22), 25: dense vertex indices of tessellated patches (specialization bit 21), 24: texture sizes from the shared block's texture_info (s<N>_TextureInfo) instead of a size query per fetch, 23: early exit of quads wholly discarded by a kill or an emulated clip plane, 22:3D/stacked fetches without the Z rounding nudge, the next slice read only with weight, 21: pixel shader clip/discard as OpDemoteToHelperInvocation, 20: pixel shaders defined as such (implicit LOD, getGradients) and fixed-LOD fetches, 19: 3D/stacked fetches of plain 2D or real 3D textures (sampler index bits 28-29), 18: all six user clip planes (PA_CL_UCP_0-5), 17: user clip plane emulation (SPEC_CONSTANT_CLIP_EMULATION), 16: rcp/rsq/log infinity clamps on the bits, 15: rcpf/rsqf infinite results to zero, 14: setTexLOD register LOD, 13: getGradients fetches, 2: computed vertex fetch (XcFetchVertex), 3: 256 PS constants, 4: point sprites, 5: declaration fetch, 6: memory export, 7: compact fetch/export, 8: tx_coord_denorm fetches, 9: tessellated patch inputs, 10: high boolean words (XcBoolWord), 11: 2D array fetch Z offset, 12: unconditional jumps as flags
constexpr uint32_t kDiskMagic = 0x31485358;  // "XSH1"

struct DiskHeader {
  uint32_t magic;
  uint32_t version;
  uint64_t key;
  uint64_t hash;
  uint32_t pixel;
  uint32_t spec_constants_mask;
  uint32_t used_texture_mask;
  uint32_t smolv_size;
  uint32_t vertex_fetch_slots[3];
  uint32_t padding;
  uint32_t patch_plan[32];
};

std::mutex g_mutex;
std::unordered_map<uint64_t, std::unique_ptr<RuntimeShader>> g_shaders;
std::unordered_set<uint64_t> g_failed;

std::atomic<ShaderTarget> g_target{ShaderTarget::kVulkan};

std::atomic<bool> g_vertex_texels{false};

bool GlesTarget() { return g_target.load(std::memory_order_relaxed) == ShaderTarget::kGles; }

// Replaces every occurrence of from in text with to.
void ReplaceAll(std::string& text, std::string_view from, std::string_view to) {
  if (from.empty()) return;
  size_t position = 0;
  while ((position = text.find(from, position)) != std::string::npos) {
    text.replace(position, from.size(), to);
    position += to.size();
  }
}

bool Enabled() {
  static const bool enabled = [] {
    const char* value = std::getenv("XNATIVE_RUNTIME_SHADERS");
    return !value || value[0] != '0';
  }();
  return enabled;
}

bool InStockCache(uint64_t hash) {
  // The stock cache holds Vulkan SPIR-V: the OpenGL ES renderer translates every shader itself.
  if (GlesTarget()) {
    return false;
  }
  if (StaleStockShader(hash)) {
    return false;
  }
  const ShaderCacheEntry* begin = g_shaderCacheEntries;
  const ShaderCacheEntry* end = begin + g_shaderCacheEntryCount;
  const ShaderCacheEntry* entry = std::lower_bound(
      begin, end, hash,
      [](const ShaderCacheEntry& candidate, uint64_t value) { return candidate.hash < value; });
  return entry != end && entry->hash == hash;
}

// XNATIVE_SHADER_PATCH=<file>, to see what a shader computes: "=== <hash>" lines, each followed by HLSL
// that goes at the end of that shader, where output.oC0 / output.oTexCoordN can be overwritten.
// Those shaders are translated here even if the cache has them, and never kept on disk.
const std::string* ShaderPatch(uint64_t hash) {
  static const std::unordered_map<uint64_t, std::string> patches = [] {
    std::unordered_map<uint64_t, std::string> result;
    const char* path = std::getenv("XNATIVE_SHADER_PATCH");
    if (!path || !*path) {
      return result;
    }
    FILE* file = std::fopen(path, "r");
    if (!file) {
      return result;
    }
    char line[1024];
    std::string* current = nullptr;
    while (std::fgets(line, sizeof(line), file)) {
      if (!std::strncmp(line, "=== ", 4)) {
        current = &result[std::strtoull(line + 4, nullptr, 16)];
      } else if (current) {
        current->append(line);
      }
    }
    std::fclose(file);
    return result;
  }();
  const auto found = patches.find(hash);
  return found != patches.end() ? &found->second : nullptr;
}

// XNATIVE_HLSL_DUMP=<dir>: the HLSL of every shader translated in this run, as <dir>/<hash>.hlsl
// (a cached shader is translated again when XNATIVE_SHADER_PATCH names it, even with an empty patch).
void DumpTranslatedHlsl(uint64_t hash, const std::string& hlsl) {
  static const char* folder = std::getenv("XNATIVE_HLSL_DUMP");
  if (!folder || !*folder) {
    return;
  }
  char name[32];
  std::snprintf(name, sizeof(name), "%016llX.hlsl", static_cast<unsigned long long>(hash));
  if (FILE* file = std::fopen((std::filesystem::path(folder) / name).string().c_str(), "wb")) {
    std::fwrite(hlsl.data(), 1, hlsl.size(), file);
    std::fclose(file);
  }
}

uint64_t TranslatorKey() {
  static const uint64_t key = [] {
    uint64_t value =
        XXH3_64bits_withSeed(kShaderCommon, std::strlen(kShaderCommon), kTranslatorVersion);
#if (XPORT_TITLE_ID == 0x4D5308AB || (XPORT_TITLE_ID == 0x4D5307E6 || XPORT_TITLE_ID == 0x4D530919))
    // The stock cache is rebuilt (tools/shaders.py) whenever XenosRecomp changes, so its bytes
    // stand for the translator too: disk entries an older XenosRecomp wrote are translated again.
    // On 2026-11-03 the phone kept ~350 shaders from before the 10:13 recompiler fix (same key),
    // and weapons, enemies and many materials drew wrong there while the PC drew them right.
    value ^= XXH3_64bits(g_compressedSpirvCache, g_spirvCacheCompressedSize);
#endif
    return value;
  }();
  // The GLES translations (other HLSL, other DXC arguments) never share a key with Vulkan's.
  // 3: constant banks and shared constants from uniform buffers.
  // 4: the vertex fetch table as a uniform buffer, element words in one texel read (Mali).
  constexpr uint64_t kGlesKeySalt = 0x474C455333320004ull;  // "GLES32", rewrite version 4
  constexpr uint64_t kVertexTexelSalt = 0x5654455845480001ull;  // "VTEXEH", the texel heap variant
  if (!GlesTarget()) return key;
  return key ^ kGlesKeySalt ^ (g_vertex_texels.load(std::memory_order_relaxed) ? kVertexTexelSalt : 0);
}

// $XNATIVE_SHADER_CACHE_DIR, else next to the save folder (the app's files folder on Android),
// else the user folder.
const std::filesystem::path& DiskFolder() {
  static const std::filesystem::path folder = [] {
    if (const char* value = std::getenv("XNATIVE_SHADER_CACHE_DIR"); value && *value) {
      return std::filesystem::path(value);
    }
    if (const char* save = std::getenv("XPORT_SAVE_DIR"); save && *save) {
      return std::filesystem::path(save).parent_path() / "xnative-shaders";
    }
    return rex::filesystem::GetUserFolder() / "xnative-shaders";
  }();
  return folder;
}

std::filesystem::path DiskPath(uint64_t hash) {
  char name[32];
  std::snprintf(name, sizeof(name), "%016llX.xsh", static_cast<unsigned long long>(hash));
  // GLES translations in a folder of their own, so switching renderers keeps both sets.
  // GLES translations in a folder of their own (vertex shaders reading through a texture buffer in
  // another), so switching renderers or phones keeps every set.
  if (!GlesTarget()) return DiskFolder() / name;
  return DiskFolder() / (g_vertex_texels.load(std::memory_order_relaxed) ? "gles-vtex" : "gles") / name;
}

std::unique_ptr<RuntimeShader> MakeShader(uint64_t hash, bool pixel, uint32_t spec_constants_mask,
                                          uint32_t used_texture_mask, std::vector<uint8_t> smolv,
                                          const uint32_t* vertex_fetch_slots,
                                          const uint32_t* patch_plan) {
  // As tools/shaders.py's cache: an alpha-tested pixel shader's module is also its late-Z one.
  const bool late = pixel && (spec_constants_mask & 0x702) == 0x702;
  const uint32_t size = uint32_t(smolv.size());
  auto shader = std::make_unique<RuntimeShader>(RuntimeShader{
      ShaderCacheEntry{hash, 0, 0, 0, size, 0, late ? size : 0, 0, 0, spec_constants_mask, {},
                       nullptr, used_texture_mask,
                       {vertex_fetch_slots[0], vertex_fetch_slots[1], vertex_fetch_slots[2]}},
      std::move(smolv)});
  // The patch fetch plan (the entry's fields are const: written through the aggregate's storage
  // once, before anyone else sees the shader).
  std::memcpy(const_cast<uint32_t*>(shader->entry.patchPlan), patch_plan,
              sizeof(shader->entry.patchPlan));
  std::snprintf(shader->entry.filename, sizeof(shader->entry.filename), "runtime/%016llX_%s",
                static_cast<unsigned long long>(hash), pixel ? "ps" : "vs");
  return shader;
}

std::unique_ptr<RuntimeShader> LoadFromDisk(uint64_t hash, bool pixel) {
  FILE* file = std::fopen(DiskPath(hash).string().c_str(), "rb");
  if (!file) {
    return nullptr;
  }
  DiskHeader header{};
  std::vector<uint8_t> smolv;
  bool valid = std::fread(&header, sizeof(header), 1, file) == 1 && header.magic == kDiskMagic &&
               header.version == kTranslatorVersion && header.key == TranslatorKey() &&
               header.hash == hash && header.pixel == uint32_t(pixel) && header.smolv_size;
  if (valid) {
    smolv.resize(header.smolv_size);
    valid = std::fread(smolv.data(), 1, smolv.size(), file) == smolv.size();
  }
  std::fclose(file);
  if (!valid) {
    return nullptr;
  }
  return MakeShader(hash, pixel, header.spec_constants_mask, header.used_texture_mask,
                    std::move(smolv), header.vertex_fetch_slots, header.patch_plan);
}

void SaveToDisk(const RuntimeShader& shader, bool pixel) {
  std::error_code error;
  const std::filesystem::path path = DiskPath(shader.entry.hash);
  std::filesystem::create_directories(path.parent_path(), error);
  std::filesystem::path temporary = path;
  temporary += ".tmp";
  FILE* file = std::fopen(temporary.string().c_str(), "wb");
  if (!file) {
    return;
  }
  DiskHeader header{kDiskMagic,
                          kTranslatorVersion,
                          TranslatorKey(),
                          shader.entry.hash,
                          uint32_t(pixel),
                          shader.entry.specConstantsMask,
                          shader.entry.usedTextureMask,
                          uint32_t(shader.smolv.size()),
                          {shader.entry.vertexFetchSlots[0], shader.entry.vertexFetchSlots[1],
                           shader.entry.vertexFetchSlots[2]},
                          0,
                          {}};
  std::memcpy(header.patch_plan, shader.entry.patchPlan, sizeof(header.patch_plan));
  const bool written = std::fwrite(&header, sizeof(header), 1, file) == 1 &&
                       std::fwrite(shader.smolv.data(), 1, shader.smolv.size(), file) ==
                           shader.smolv.size();
  std::fclose(file);
  if (written) {
    std::filesystem::rename(temporary, path, error);
  } else {
    std::filesystem::remove(temporary, error);
  }
}

// DXC, loaded once: dxcompiler.dll next to the exe, libdxcompiler.so in the APK.
// DXC's entry point, loaded once.
DxcCreateInstanceProc DxcCreate() {
  static const DxcCreateInstanceProc create = [] {
    DxcCreateInstanceProc proc = nullptr;
#if REX_PLATFORM_WINDOWS
    if (HMODULE module = LoadLibraryW(L"dxcompiler.dll")) {
      proc = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(module, "DxcCreateInstance"));
    }
#else
    if (void* module = dlopen("libdxcompiler.so", RTLD_NOW | RTLD_LOCAL)) {
      proc = reinterpret_cast<DxcCreateInstanceProc>(dlsym(module, "DxcCreateInstance"));
    }
#endif
    return proc;
  }();
  return create;
}

// One compiler per thread: the translation threads (TranslationThreadCount) compile at the same
// time, and an IDxcCompiler3 is not shared between threads.
IDxcCompiler3* Compiler() {
  thread_local IDxcCompiler3* compiler = [] {
    const DxcCreateInstanceProc create = DxcCreate();
    IDxcCompiler3* instance = nullptr;
    if (!create || FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&instance)))) {
      static std::atomic<bool> reported{false};
      if (!reported.exchange(true)) {
        REXLOG_ERROR("xnative: runtime shader translator unavailable (DXC did not load); shaders "
                     "missing from the cache are not drawn");
      }
      return static_cast<IDxcCompiler3*>(nullptr);
    }
    return instance;
  }();
  return compiler;
}

// HLSL to SPIR-V with tools/shaders.py's arguments (XenosRecomp's dxc_compiler.cpp), then
// SMOL-V without debug information, as the cache stores it.
bool CompileSpirv(IDxcCompiler3* compiler, const std::string& hlsl, bool pixel,
                  std::vector<uint8_t>& smolv, std::string& error) {
  const DxcBuffer source{hlsl.data(), hlsl.size(), 0};
  const wchar_t* arguments[12];
  uint32_t count = 0;
  if (GlesTarget()) {
    // OpenGL ES: the XC_GLES branch of the ABI header (RewriteHlslForGles already rewrote the
    // loads). Shader model 6.2 for ByteAddressBuffer's templated Load/Store. No Y inversion here
    // (SPIRV-Cross flips Y and remaps depth for GL's clip space) and no Vulkan extensions:
    // discard stays OpKill, which GLSL ES's discard is.
    arguments[count++] = L"-E shaderMain";
    arguments[count++] = pixel ? L"-T ps_6_2" : L"-T vs_6_2";
    arguments[count++] = L"-HV 2021";
    arguments[count++] = L"-all-resources-bound";
    arguments[count++] = L"-spirv";
    arguments[count++] = L"-fvk-use-dx-layout";
    arguments[count++] = L"-fspv-target-env=vulkan1.0";
    arguments[count++] = L"-DXC_GLES=1";
    // XPORT_GLES_DXC_O (default 0): DXC's SPIR-V optimization. -O0 legalizes only; -O1 to -O3
    // also run spirv-opt's performance passes, most of a translation's time on the phone (seconds
    // per big vertex shader), which the GLSL ES driver's own optimizer makes up for.
    static const wchar_t* const optimization = [] {
      const char* value = std::getenv("XPORT_GLES_DXC_O");
      const int level = value && *value ? std::clamp(std::atoi(value), 0, 3) : 0;
      static const wchar_t* const levels[] = {L"-O0", L"-O1", L"-O2", L"-O3"};
      return levels[level];
    }();
    arguments[count++] = optimization;
    if (!pixel && g_vertex_texels.load(std::memory_order_relaxed)) {
      arguments[count++] = L"-DXC_GLES_VERTEX_TEXEL=1";
    }
    arguments[count++] = L"-Qstrip_debug";
  } else {
  arguments[count++] = L"-E shaderMain";
  arguments[count++] = pixel ? L"-T ps_6_0" : L"-T vs_6_0";
  arguments[count++] = L"-HV 2021";
  arguments[count++] = L"-all-resources-bound";
  arguments[count++] = L"-spirv";
  arguments[count++] = L"-fvk-use-dx-layout";
  if (!pixel) {
    arguments[count++] = L"-fvk-invert-y";
  } else {
    // clip()/discard as OpDemoteToHelperInvocation, as XenosRecomp's dxc_compiler.cpp does for
    // the stock cache: after an OpKill the quad's implicit-LOD fetches are undefined.
    arguments[count++] = L"-fspv-extension=SPV_EXT_descriptor_indexing";
    arguments[count++] = L"-fspv-extension=SPV_KHR_physical_storage_buffer";
    arguments[count++] = L"-fspv-extension=SPV_EXT_demote_to_helper_invocation";
  }
  arguments[count++] = L"-Qstrip_debug";
  }

  IDxcResult* result = nullptr;
  if (FAILED(compiler->Compile(&source, arguments, count, nullptr, IID_PPV_ARGS(&result))) ||
      !result) {
    error = "DXC call failed";
    return false;
  }
  HRESULT status = E_FAIL;
  result->GetStatus(&status);
  bool compiled = false;
  if (FAILED(status)) {
    IDxcBlobUtf8* errors = nullptr;
    if (SUCCEEDED(result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr)) && errors) {
      error.assign(errors->GetStringPointer(), errors->GetStringLength());
      errors->Release();
    }
  } else {
    IDxcBlob* object = nullptr;
    if (SUCCEEDED(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), nullptr)) && object) {
      compiled = smolv::Encode(object->GetBufferPointer(), object->GetBufferSize(), smolv,
                               smolv::kEncodeFlagStripDebugInfo);
      if (!compiled) {
        error = "SMOL-V encoding failed";
      }
      object->Release();
    }
  }
  result->Release();
  return compiled;
}

#if ((XPORT_TITLE_ID == 0x4D5307E6 || XPORT_TITLE_ID == 0x4D530919))
std::mutex g_fetch_filter_mutex;
// Never destroyed, as the other tables the render thread may still read at exit.
std::unordered_map<uint64_t, ShaderFetchFilters>& FetchFilterTable() {
  static auto* table = new std::unordered_map<uint64_t, ShaderFetchFilters>();
  return *table;
}

uint32_t LoadBigEndian32(const uint8_t* bytes) {
  return (uint32_t(bytes[0]) << 24) | (uint32_t(bytes[1]) << 16) | (uint32_t(bytes[2]) << 8) |
         uint32_t(bytes[3]);
}

// The microcode walked as XenosRecomp walks it: control flow pairs (3 words for 2 instructions)
// up to the first instruction an exec runs, and in each exec the slots its sequence marks as
// fetches. Only texture fetches (opcode 1) force filters.
ShaderFetchFilters ScanFetchFilters(const uint8_t* container, uint32_t size) {
  ShaderFetchFilters result;
  if (!container || size < 0x24) return result;
  const uint32_t virtual_size = LoadBigEndian32(container + 4);
  const uint32_t shader_offset = LoadBigEndian32(container + 0x18);
  if (shader_offset > size - 8 || virtual_size > size) return result;
  const uint32_t physical_offset = LoadBigEndian32(container + shader_offset);
  const uint32_t code_bytes = LoadBigEndian32(container + shader_offset + 4);
  if (physical_offset > size - virtual_size) return result;
  const uint32_t code_start = virtual_size + physical_offset;
  const uint32_t words = std::min(code_bytes, size - code_start) / 4;
  const uint8_t* code = container + code_start;
  const auto word = [code](uint32_t index) { return LoadBigEndian32(code + size_t(index) * 4); };
  uint32_t control_flow_words = words;
  for (uint32_t pair = 0; pair + 3 <= control_flow_words; pair += 3) {
    const uint32_t w0 = word(pair), w1 = word(pair + 1), w2 = word(pair + 2);
    const uint64_t control_flow[2] = {uint64_t(w0) | (uint64_t(w1 & 0xFFFFu) << 32),
                                      uint64_t(w1 >> 16) | (uint64_t(w2) << 16)};
    for (const uint64_t instruction : control_flow) {
      // exec(_end), cond_exec(_end), cond_exec_pred(_end), cond_exec_pred_clean(_end).
      const uint32_t opcode = uint32_t(instruction >> 44) & 0xFu;
      if (!((opcode >= 1 && opcode <= 6) || opcode == 13 || opcode == 14)) continue;
      const uint32_t address = uint32_t(instruction) & 0xFFFu;
      const uint32_t count = uint32_t(instruction >> 12) & 0x7u;
      const uint32_t sequence = uint32_t(instruction >> 16) & 0xFFFu;
      control_flow_words = std::min(control_flow_words, address * 3);
      for (uint32_t i = 0; i < count; ++i) {
        const uint32_t fetch = (address + i) * 3;
        if (!((sequence >> (2 * i)) & 1u) || fetch + 3 > words) continue;
        const uint32_t f0 = word(fetch), f1 = word(fetch + 1);
        if ((f0 & 0x1Fu) != 1u) continue;
        const uint32_t slot = (f0 >> 20) & 0x1Fu;
        const uint16_t filters = uint16_t((f1 >> 12) & 0x1FFu);
        // 3 | 3 << 2 | 3 << 4 | 7 << 6: every filter from the fetch constant.
        if (filters == 0x1FFu || (result.mask & (1u << slot))) continue;
        result.mask |= 1u << slot;
        result.filters[slot] = filters;
      }
    }
  }
  return result;
}

void NoteShaderFetchFilters(uint64_t hash, const uint8_t* container, uint32_t size) {
  if (!hash || !container || !size) return;
  {
    std::lock_guard lock(g_fetch_filter_mutex);
    if (FetchFilterTable().count(hash)) return;
  }
  const ShaderFetchFilters filters = ScanFetchFilters(container, size);
  if (!filters.mask) return;
  std::lock_guard lock(g_fetch_filter_mutex);
  FetchFilterTable().emplace(hash, filters);
}

// Xcompiler (Halo 4, 2026-12-10): ShaderInterpolators (shader_translator.h).
std::mutex g_interpolator_mutex;
std::unordered_map<uint64_t, ShaderInterpolators>& InterpolatorTable() {
  static auto* table = new std::unordered_map<uint64_t, ShaderInterpolators>();
  return *table;
}

// XenosRecomp's INTERPOLATORS order (shader_recompiler.cpp): TEXCOORD0-15 at 0-15, COLOR0-1 at
// 16-17, POSITION1-3 at 18-20, COLOR2-3 at 21-22, NORMAL0 at 23.
uint8_t InterpolatorLocation(uint32_t usage, uint32_t index) {
  switch (usage) {
    case 5: return uint8_t(index);  // TexCoord (4-bit index: 0-15)
    case 10: return index == 0 ? 16 : index == 1 ? 17 : index == 2 ? 21 : index == 3 ? 22 : 0xFF;
    case 0: return index >= 1 && index <= 3 ? uint8_t(17 + index) : 0xFF;  // Position1-3
    case 3: return index == 0 ? 23 : 0xFF;                                  // Normal0
    default: return 0xFF;
  }
}

// The interpolator words of shader.h (XenosRecomp): Shader.interpolatorInfo at +0x14 of the shader
// header (count in bits 5-9); a vertex shader's after its field18 words and vertex elements
// (+0x24), a pixel shader's at +0x20. Each word: usage index bits 0-3, usage 4-7, register 8-11.
bool ScanInterpolators(const uint8_t* container, uint32_t size, bool pixel,
                       ShaderInterpolators& result) {
  if (!container || size < 0x24) return false;
  const uint32_t limit = std::min(LoadBigEndian32(container + 4), size);
  const uint32_t shader_offset = LoadBigEndian32(container + 0x18);
  // 0x20: a pixel shader header without interpolators (7 of the 774 dumped containers).
  if (shader_offset >= limit || limit - shader_offset < 0x20) return false;
  const uint8_t* shader = container + shader_offset;
  const uint32_t available = limit - shader_offset;
  const auto field = [&](uint64_t offset, uint32_t& value) {
    if (offset + 4 > available) return false;
    value = LoadBigEndian32(shader + offset);
    return true;
  };
  uint32_t info = 0;
  if (!field(0x14, info)) return false;
  const uint32_t count = (info >> 5) & 0x1Fu;
  if (count > 16) return false;
  uint64_t first = 0x20;
  if (!pixel) {
    uint32_t field18 = 0, elements = 0;
    if (!field(0x18, field18) || !field(0x1C, elements)) return false;
    first = 0x24 + 4 * (uint64_t(field18) + elements);
  }
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t value = 0;
    if (!field(first + 4 * uint64_t(i), value)) return false;
    result.location[i] = InterpolatorLocation((value >> 4) & 0xFu, value & 0xFu);
    result.reg[i] = uint8_t((value >> 8) & 0xFu);
  }
  result.count = count;
  return true;
}

void NoteShaderInterpolators(uint64_t hash, const uint8_t* container, uint32_t size, bool pixel) {
  if (!hash || !container || !size) return;
  {
    std::lock_guard lock(g_interpolator_mutex);
    if (InterpolatorTable().count(hash)) return;
  }
  ShaderInterpolators interpolators;
  if (!ScanInterpolators(container, size, pixel, interpolators)) return;
  std::lock_guard lock(g_interpolator_mutex);
  InterpolatorTable().emplace(hash, interpolators);
}
#endif

}  // namespace

#if ((XPORT_TITLE_ID == 0x4D5307E6 || XPORT_TITLE_ID == 0x4D530919))
bool FindShaderFetchFilters(uint64_t hash, ShaderFetchFilters& filters) {
  std::lock_guard lock(g_fetch_filter_mutex);
  const auto found = FetchFilterTable().find(hash);
  if (found == FetchFilterTable().end()) return false;
  filters = found->second;
  return true;
}

bool FindShaderInterpolators(uint64_t hash, ShaderInterpolators& interpolators) {
  std::lock_guard lock(g_interpolator_mutex);
  const auto found = InterpolatorTable().find(hash);
  if (found == InterpolatorTable().end()) return false;
  interpolators = found->second;
  return true;
}
#endif

void SetShaderTarget(ShaderTarget target) {
  g_target.store(target, std::memory_order_relaxed);
  REXLOG_INFO("xnative: runtime shaders translated for {}",
              target == ShaderTarget::kGles ? "OpenGL ES 3.2" : "Vulkan");
}

ShaderTarget GetShaderTarget() { return g_target.load(std::memory_order_relaxed); }

void SetGlesVertexHeapTexels(bool texels) {
  g_vertex_texels.store(texels, std::memory_order_relaxed);
  if (texels) {
    REXLOG_INFO("xnative: OpenGL ES vertex shaders read memory through a texture buffer");
  }
}

bool GetGlesVertexHeapTexels() { return g_vertex_texels.load(std::memory_order_relaxed); }

// Every "vk::RawBufferLoad[<TYPE>](g_PushConstants.<base> + OFFSET[, ALIGNMENT])" in text: make
// (TYPE, OFFSET) gives what replaces the whole call, or nothing to keep it. OFFSET is the first
// argument after "<base> + ", up to its top-level comma (parentheses balanced).
template <typename Make>
void RewriteBaseLoads(std::string& text, std::string_view base, Make make) {
  constexpr std::string_view kLoad = "vk::RawBufferLoad";
  const std::string head = "(g_PushConstants." + std::string(base) + " + ";
  std::string out;
  out.reserve(text.size());
  size_t at = 0;
  while (true) {
    const size_t found = text.find(kLoad, at);
    if (found == std::string::npos) break;
    size_t cursor = found + kLoad.size();
    std::string type;
    if (cursor < text.size() && text[cursor] == '<') {
      const size_t close = text.find('>', cursor);
      if (close == std::string::npos) break;
      type = text.substr(cursor + 1, close - cursor - 1);
      cursor = close + 1;
    }
    if (text.compare(cursor, head.size(), head) != 0) {
      out.append(text, at, cursor - at);
      at = cursor;
      continue;
    }
    const size_t offset_start = cursor + head.size();
    int depth = 1;
    size_t end = offset_start;
    size_t comma = std::string::npos;
    for (; end < text.size(); ++end) {
      const char c = text[end];
      if (c == '(') {
        ++depth;
      } else if (c == ')') {
        if (--depth == 0) break;
      } else if (c == ',' && depth == 1 && comma == std::string::npos) {
        comma = end;
      }
    }
    if (end >= text.size()) break;  // unbalanced: left as it is
    const std::string offset =
        text.substr(offset_start, (comma == std::string::npos ? end : comma) - offset_start);
    out.append(text, at, found - at);
    if (const std::optional<std::string> replacement = make(type, offset)) {
      out += *replacement;
    } else {
      out.append(text, found, end + 1 - found);
    }
    at = end + 1;
  }
  out.append(text, at, std::string::npos);
  text = std::move(out);
}

std::string RewriteHlslForGles(const std::string& hlsl) {
  std::string out;
  out.reserve(hlsl.size() + 1024);
  // XenosRecomp's "#define s<N>_Texture<dim>DescriptorIndex vk::RawBufferLoad<uint>(...)": the
  // literal slot N instead (xenos_shader_common.h's XC_GLES accessors fold on it).
  size_t start = 0;
  while (start < hlsl.size()) {
    size_t end = hlsl.find('\n', start);
    if (end == std::string::npos) end = hlsl.size();
    const std::string_view line(hlsl.data() + start, end - start);
    start = end + 1;
    constexpr std::string_view kDefine = "#define s";
    bool replaced = false;
    if (line.substr(0, kDefine.size()) == kDefine) {
      size_t digits_end = kDefine.size();
      while (digits_end < line.size() && line[digits_end] >= '0' && line[digits_end] <= '9') {
        ++digits_end;
      }
      const size_t name_end = line.find(' ', kDefine.size());
      if (digits_end > kDefine.size() && name_end != std::string_view::npos &&
          line.substr(digits_end, 8) == "_Texture") {
        const std::string_view name = line.substr(8, name_end - 8);
        constexpr std::string_view kSuffix = "DescriptorIndex";
        if (name.size() > kSuffix.size() &&
            name.substr(name.size() - kSuffix.size()) == kSuffix) {
          out += "#define ";
          out += name;
          out += ' ';
          out += line.substr(kDefine.size(), digits_end - kDefine.size());
          out += "u\n";
          replaced = true;
        }
      }
    }
    if (!replaced) {
      out += line;
      out += '\n';
    }
  }
  // No hardware clip distances (GL_EXT_clip_cull_distance is not everywhere): the renderer always
  // takes XenosRecomp's SPEC_CONSTANT_CLIP_EMULATION path (interpolators, discard in the pixel
  // shader), so the vertex outputs and the writes to them go.
  ReplaceAll(out, "\tfloat4 clipDistance : SV_ClipDistance0;\n\tfloat2 clipDistance1 : SV_ClipDistance1;\n",
             "");
  ReplaceAll(out,
             "if ((g_SpecConstants() & SPEC_CONSTANT_CLIP_EMULATION) == 0) { output.clipDistance = "
             "xcClipD0; output.clipDistance1 = xcClipD1; }",
             "");
  // The constant banks and the shared constants from their uniform buffers (xenos_shader_common.h
  // XC_GLES): whole float4 registers, and the shared block's words at any offset.
  const auto bank = [](const char* macro) {
    return [macro](const std::string& type, const std::string& offset)
               -> std::optional<std::string> {
      if (type != "float4") return std::nullopt;
      return std::string(macro) + "((" + offset + "))";
    };
  };
  RewriteBaseLoads(out, "VertexShaderConstants", bank("XC_VS_CONSTANT"));
  RewriteBaseLoads(out, "PixelShaderConstants", bank("XC_PS_CONSTANT"));
  RewriteBaseLoads(out, "SharedConstants",
                   [](const std::string& type, const std::string& offset)
                       -> std::optional<std::string> {
                     if (type == "bool") return "xc::SharedLoadBool((" + offset + "))";
                     return "xc::SharedLoad<" + (type.empty() ? std::string("uint") : type) +
                            ">((" + offset + "))";
                   });
  ReplaceAll(out, "vk::RawBufferLoad<bool>(", "xc::RawLoadBool(");
  ReplaceAll(out, "vk::RawBufferLoad<", "xc::RawLoad<");
  ReplaceAll(out, "vk::RawBufferLoad(", "xc::RawLoad<uint>(");
  ReplaceAll(out, "vk::RawBufferStore<", "xc::RawStore<");
  ReplaceAll(out, "uint64_t", "uint");
  // swapFloats' bit test (1ull << semantic index, under 32): no 64-bit integers in GLSL ES.
  ReplaceAll(out, "(1ull << ", "(1u << ");
  return out;
}

void PrepareRuntimeShader(uint64_t hash, const uint8_t* container, uint32_t size, bool pixel) {
#if ((XPORT_TITLE_ID == 0x4D5307E6 || XPORT_TITLE_ID == 0x4D530919))
  NoteShaderFetchFilters(hash, container, size);
  NoteShaderInterpolators(hash, container, size, pixel);
#endif
  const std::string* patch = ShaderPatch(hash);
  if (!Enabled() || !container || !size || (!patch && InStockCache(hash))) {
    return;
  }
  std::lock_guard lock(g_mutex);
  if (g_shaders.count(hash) || g_failed.count(hash)) {
    return;
  }
  if (auto shader = patch ? nullptr : LoadFromDisk(hash, pixel)) {
    g_shaders.emplace(hash, std::move(shader));
    return;
  }
  IDxcCompiler3* compiler = Compiler();
  if (!compiler) {
    g_failed.insert(hash);
    return;
  }

  const auto start = std::chrono::steady_clock::now();
  // A copy, so the title cannot change the container under the recompiler.
  const std::vector<uint8_t> copy(container, container + size);
  XenosRecompOutput output;
  std::vector<uint8_t> smolv;
  if (!RecompileXenosShader(copy.data(), kShaderCommon, output)) {
    REXLOG_ERROR("xnative: runtime shader translation failed for {} shader {:016X}: {}",
                 pixel ? "pixel" : "vertex", hash, output.error);
    g_failed.insert(hash);
    return;
  }
  if (output.pixel != pixel) {
    REXLOG_ERROR("xnative: runtime shader {:016X} is a {} shader registered as {}", hash,
                 output.pixel ? "pixel" : "vertex", pixel ? "pixel" : "vertex");
    g_failed.insert(hash);
    return;
  }
  if (patch) {
    const size_t end = output.hlsl.rfind(pixel ? "BRANCH if (g_SpecConstants() & SPEC_CONSTANT_ALPHA_TEST)"
                                               : "if (g_ClipPlaneEnabled)");
    if (end != std::string::npos) {
      output.hlsl.insert(end, *patch);
    }
  }
  if (GlesTarget()) {
    output.hlsl = RewriteHlslForGles(output.hlsl);
  }
  DumpTranslatedHlsl(hash, output.hlsl);
  if (!CompileSpirv(compiler, output.hlsl, pixel, smolv, output.error)) {
    REXLOG_ERROR("xnative: DXC rejected runtime {} shader {:016X}: {}", pixel ? "pixel" : "vertex",
                 hash, output.error.substr(0, 400));
    g_failed.insert(hash);
    return;
  }
  auto shader = MakeShader(hash, pixel, output.spec_constants_mask, output.used_texture_mask,
                           std::move(smolv), output.vertex_fetch_slots, output.patch_plan);
  if (!patch) {
    SaveToDisk(*shader, pixel);
  }
  const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count();
  REXLOG_INFO("xnative: translated {} shader {:016X} in {} ms ({} SMOL-V bytes)",
              pixel ? "pixel" : "vertex", hash, milliseconds, shader->smolv.size());
  g_shaders.emplace(hash, std::move(shader));
}

const RuntimeShader* FindRuntimeShader(uint64_t hash) {
  std::lock_guard lock(g_mutex);
  const auto found = g_shaders.find(hash);
  return found != g_shaders.end() ? found->second.get() : nullptr;
}

#if (XPORT_TITLE_ID == 0x4D5308AB || (XPORT_TITLE_ID == 0x4D5307E6 || XPORT_TITLE_ID == 0x4D530919))
namespace {

struct ShaderJob {
  uint64_t hash;
  bool pixel;
  std::vector<uint8_t> container;
};

// The queue of the translation thread. Never destroyed: the thread may still be translating while
// the process exits.
struct AsyncShaderState {
  std::mutex mutex;
  std::condition_variable wake;
  std::deque<ShaderJob> jobs;
  // queued or being translated; a hash leaves it after its result is in g_shaders or g_failed.
  std::unordered_set<uint64_t> pending;
  // Queued jobs a draw is waiting for, moved to the front (PrioritizeRuntimeShader).
  std::unordered_set<uint64_t> urgent;
  std::atomic<uint64_t> finished{0};
  bool started = false;
};

// XNATIVE_SHADER_THREADS: translation threads for the OpenGL ES renderer (default: half the cores,
// 1 to 4). Each runs DXC on its own; a level's few hundred new shaders take minutes on one thread
// (0.4-0.9 s each). The Vulkan renderer keeps its one thread, as before.
uint32_t TranslationThreadCount() {
  if (!GlesTarget()) return 1;
  if (const char* value = std::getenv("XNATIVE_SHADER_THREADS"); value && *value) {
    return uint32_t(std::clamp(std::atoi(value), 1, 8));
  }
  // All but two cores, at most 6, at a low priority (TranslationThread): they take what the game
  // leaves (a level's shaders arrive while it loads), the game's threads come first.
  const uint32_t cores = std::max(1u, std::thread::hardware_concurrency());
  return std::clamp(cores > 2 ? cores - 2 : 1u, 1u, 6u);
}

AsyncShaderState& AsyncShaders() {
  static AsyncShaderState* const state = new AsyncShaderState;
  return *state;
}

// PrepareRuntimeShader's translation, without its lock (only the translation threads run this one,
// each on its own job and with its own DXC instance, and PrepareRuntimeShader is not called while
// they run).
std::unique_ptr<RuntimeShader> TranslateQueuedShader(const ShaderJob& job) {
  IDxcCompiler3* compiler = Compiler();
  if (!compiler) {
    return nullptr;
  }
  const bool pixel = job.pixel;
  const std::string* patch = ShaderPatch(job.hash);
  const auto start = std::chrono::steady_clock::now();
  XenosRecompOutput output;
  std::vector<uint8_t> smolv;
  if (!RecompileXenosShader(job.container.data(), kShaderCommon, output)) {
    REXLOG_ERROR("xnative: runtime shader translation failed for {} shader {:016X}: {}",
                 pixel ? "pixel" : "vertex", job.hash, output.error);
    return nullptr;
  }
  if (output.pixel != pixel) {
    REXLOG_ERROR("xnative: runtime shader {:016X} is a {} shader registered as {}", job.hash,
                 output.pixel ? "pixel" : "vertex", pixel ? "pixel" : "vertex");
    return nullptr;
  }
  if (patch) {
    const size_t end = output.hlsl.rfind(pixel ? "BRANCH if (g_SpecConstants() & SPEC_CONSTANT_ALPHA_TEST)"
                                               : "if (g_ClipPlaneEnabled)");
    if (end != std::string::npos) {
      output.hlsl.insert(end, *patch);
    }
  }
  if (GlesTarget()) {
    output.hlsl = RewriteHlslForGles(output.hlsl);
  }
  DumpTranslatedHlsl(job.hash, output.hlsl);
  if (!CompileSpirv(compiler, output.hlsl, pixel, smolv, output.error)) {
    REXLOG_ERROR("xnative: DXC rejected runtime {} shader {:016X}: {}", pixel ? "pixel" : "vertex",
                 job.hash, output.error.substr(0, 400));
    return nullptr;
  }
  auto shader = MakeShader(job.hash, pixel, output.spec_constants_mask, output.used_texture_mask,
                           std::move(smolv), output.vertex_fetch_slots, output.patch_plan);
  if (!patch) {
    SaveToDisk(*shader, pixel);
  }
  const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count();
  REXLOG_INFO("xnative: translated {} shader {:016X} in {} ms ({} SMOL-V bytes, in the background)",
              pixel ? "pixel" : "vertex", job.hash, milliseconds, shader->smolv.size());
  return shader;
}

void TranslationThread() {
#if defined(__ANDROID__) || defined(__linux__)
  pthread_setname_np(pthread_self(), "XpShaderXlate");
#endif
#ifdef __ANDROID__
  // As the runtime's other background threads (XpTexCache, XpRetirer: nice 4): a translation never
  // preempts the game's threads, it only fills idle time.
  // OpenGL ES runs more of them (TranslationThreadCount): lower still.
  setpriority(PRIO_PROCESS, 0, GlesTarget() ? 10 : 4);
#endif
  AsyncShaderState& state = AsyncShaders();
  std::unique_lock lock(state.mutex);
  while (true) {
    state.wake.wait(lock, [&state] { return !state.jobs.empty(); });
    ShaderJob job = std::move(state.jobs.front());
    state.jobs.pop_front();
    lock.unlock();
    std::unique_ptr<RuntimeShader> shader = TranslateQueuedShader(job);
    {
      std::lock_guard shaders_lock(g_mutex);
      if (shader) {
        g_shaders.emplace(job.hash, std::move(shader));
      } else {
        g_failed.insert(job.hash);
      }
    }
    lock.lock();
    state.pending.erase(job.hash);
    state.urgent.erase(job.hash);
    state.finished.fetch_add(1, std::memory_order_release);
  }
}

}  // namespace

bool TranslateShaderToDisk(uint64_t hash, const uint8_t* container, uint32_t size, bool pixel,
                           std::string& error) {
  ShaderJob job{hash, pixel, std::vector<uint8_t>(container, container + size)};
  if (!Compiler()) {
    error = "no DXC";
    return false;
  }
  if (!TranslateQueuedShader(job)) {
    error = "translation failed (see the log)";
    return false;
  }
  return true;
}

bool ShaderOnDiskIsCurrent(uint64_t hash, bool pixel) {
  return LoadFromDisk(hash, pixel) != nullptr;
}

bool AsyncRuntimeShaders() {
  static const bool enabled = [] {
    if (const char* value = std::getenv("XNATIVE_ASYNC_SHADERS"); value && *value) {
      return value[0] == '1';
    }
#ifdef __ANDROID__
    return true;
#else
    return false;
#endif
  }();
  return enabled;
}

bool QueueRuntimeShader(uint64_t hash, const uint8_t* container, uint32_t size, bool pixel) {
#if ((XPORT_TITLE_ID == 0x4D5307E6 || XPORT_TITLE_ID == 0x4D530919))
  NoteShaderFetchFilters(hash, container, size);
  NoteShaderInterpolators(hash, container, size, pixel);
#endif
  const std::string* patch = ShaderPatch(hash);
  if (!Enabled() || !container || !size || (!patch && InStockCache(hash))) {
    return false;
  }
  AsyncShaderState& state = AsyncShaders();
  {
    std::lock_guard lock(state.mutex);
    if (state.pending.count(hash)) {
      return true;
    }
  }
  // Not pending: either never queued, or its result is already in g_shaders/g_failed (the thread
  // stores it before it leaves pending).
  {
    std::lock_guard lock(g_mutex);
    if (g_shaders.count(hash) || g_failed.count(hash)) {
      return false;
    }
  }
  // A translation kept on disk is a small file: read here, as PrepareRuntimeShader does.
  if (!patch) {
    if (auto shader = LoadFromDisk(hash, pixel)) {
      std::lock_guard lock(g_mutex);
      g_shaders.emplace(hash, std::move(shader));
      return false;
    }
  }
  std::lock_guard lock(state.mutex);
  if (!state.pending.insert(hash).second) {
    return true;
  }
  // A copy, so the title cannot change the container under the recompiler.
  state.jobs.push_back({hash, pixel, std::vector<uint8_t>(container, container + size)});
  if (!state.started) {
    state.started = true;
    const uint32_t threads = TranslationThreadCount();
    for (uint32_t i = 0; i < threads; ++i) std::thread(TranslationThread).detach();
    REXLOG_INFO("xnative: {} shader translation thread(s)", threads);
  }
  state.wake.notify_one();
  return true;
}

bool PrioritizeRuntimeShader(uint64_t hash) {
  // The OpenGL ES renderer's only: the Vulkan renderer's queue keeps its creation order.
  if (!GlesTarget()) return false;
  AsyncShaderState& state = AsyncShaders();
  std::lock_guard lock(state.mutex);
  if (!state.pending.count(hash)) return false;
  // Already moved (or being translated: not in the queue any more).
  if (!state.urgent.insert(hash).second) return true;
  const auto job = std::find_if(state.jobs.begin(), state.jobs.end(),
                                [hash](const ShaderJob& queued) { return queued.hash == hash; });
  // Being translated now: stays marked until it leaves pending.
  if (job == state.jobs.end()) return true;
  if (job != state.jobs.begin()) {
    ShaderJob moved = std::move(*job);
    state.jobs.erase(job);
    state.jobs.push_front(std::move(moved));
  }
  return true;
}

bool RuntimeShaderPending(uint64_t hash) {
  AsyncShaderState& state = AsyncShaders();
  std::lock_guard lock(state.mutex);
  return state.pending.count(hash) != 0;
}

uint64_t RuntimeShaderSerial() {
  return AsyncShaders().finished.load(std::memory_order_acquire);
}
#endif

bool StaleStockShader(uint64_t hash) {
#if __has_include(<shader/stale_stock_shaders.inc>)
  static constexpr uint64_t kStale[] = {
#include <shader/stale_stock_shaders.inc>
  };
  return std::binary_search(std::begin(kStale), std::end(kStale), hash);
#else
  (void)hash;
  return false;
#endif
}

}  // namespace rex::graphics::xnative
