#pragma once

// Xenos shaders the SPIR-V cache lacks, translated while the game runs (Xcompiler): the same
// XenosRecomp and DXC that make the cache offline (tools/shaders.py), with the same arguments, so
// a translated shader is the module the cache would have held. DXC is loaded on first use
// (dxcompiler.dll next to the exe, libdxcompiler.so in the APK); without it, or with
// XNATIVE_RUNTIME_SHADERS=0, a shader missing from the cache is still a cache miss.
// Translations are kept on disk ($XNATIVE_SHADER_CACHE_DIR, else <user folder>/xnative-shaders),
// so each shader is translated once.

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <shader/shader_cache.h>

namespace rex::graphics::xnative {

struct RuntimeShader {
  // spirvOffset/lateSpirvOffset are offsets into smolv.
  ShaderCacheEntry entry;
  std::vector<uint8_t> smolv;
};

// What the translations are for. kGles (the OpenGL ES 3.2 renderer, rex_gles): the stock cache's
// SPIR-V (buffer device addresses, descriptor indexing, demote) is unusable there, so every shader
// is translated from the guest's container, with xenos_shader_common.h's XC_GLES branch: constants
// and fetch tables read from one storage buffer at 32-bit offsets, each texture fetch bound to its
// fetch constant's slot, plain discard. The SPIR-V then goes through SPIRV-Cross (rex_gles). Set
// once, before the first shader is prepared; translations of each target have their own disk folder.
enum class ShaderTarget : uint32_t {
  kVulkan,
  kGles,
};
void SetShaderTarget(ShaderTarget target);
ShaderTarget GetShaderTarget();
// kGles on a GPU with no storage buffers in vertex shaders (Mali): vertex shaders read the heap
// through a texture buffer (xenos_shader_common.h XC_GLES_VERTEX_TEXEL) and cannot export memory.
// Set with the target, before the first shader is prepared (its own keys and disk folder).
void SetGlesVertexHeapTexels(bool texels);
bool GetGlesVertexHeapTexels();

// The XC_GLES rewrite of XenosRecomp's HLSL (exposed for tools): vk::RawBufferLoad/Store to
// xc::RawLoad/RawStore, uint64_t to uint, s<N>_Texture<dim>DescriptorIndex to the literal N.
std::string RewriteHlslForGles(const std::string& hlsl);

// Called by the D3D hook with the guest's shader container (header, constant table and microcode,
// big-endian) before D3D sees it. Translates the shader when neither the cache nor an earlier
// translation has it. hash is the canonical hash the renderer looks shaders up by.
void PrepareRuntimeShader(uint64_t hash, const uint8_t* container, uint32_t size, bool pixel);

// The translation of a shader the cache lacks, or nullptr.
const RuntimeShader* FindRuntimeShader(uint64_t hash);

#if ((XPORT_TITLE_ID == 0x4D5307E6 || XPORT_TITLE_ID == 0x4D530919))
// Halo 3: the filters a shader's tfetch instructions force on each fetch constant (their mag, min,
// mip and aniso fields; the console takes the constant's only where they say "use fetch const").
// 11353 of the 36347 (shader, constant) pairs force one, always the same per pair: the water's
// fetch of its GPU-made wave map asks for linear while the map's constant says point, so the
// ripples came out in blocks. Read from the microcode by PrepareRuntimeShader/QueueRuntimeShader,
// stock-cache shaders included.
struct ShaderFetchFilters {
  uint32_t mask = 0;  // fetch constants with a forced filter
  // Per fetch constant: mag bits 0-1, min 2-3, mip 4-5 (3 = the constant's), aniso 6-8 (7 = the
  // constant's), as bits 12-20 of the instruction's second word.
  std::array<uint16_t, 32> filters{};
};
bool FindShaderFetchFilters(uint64_t hash, ShaderFetchFilters& filters);

// Xcompiler (Halo 4, 2026-12-10): a shader's interpolator declarations, from its container, as
// XenosRecomp's interpolator locations (INTERPOLATORS in shader_recompiler.cpp; 0xFF: a usage
// with none). Vertex shader: location[i] holds what export register i writes. Pixel shader:
// interpolator i reads location[i] into register reg[i]. XenosRecomp links the two stages by
// these semantics; the console's interpolators go by register (VS export r -> PS register r),
// which matters when a pixel shader declares a semantic its vertex shader does not: Halo 4's
// screen distortion pass (vs D8D00C7E98E9D81B writes TEXCOORD0, ps 354A3039BC256EAE reads
// TEXCOORD1) got zeros, sampled one texel of the scene copy and turned the world one flat colour.
// Read by PrepareRuntimeShader/QueueRuntimeShader, stock-cache shaders included.
struct ShaderInterpolators {
  uint32_t count = 0;
  std::array<uint8_t, 16> location{};
  std::array<uint8_t, 16> reg{};
};
bool FindShaderInterpolators(uint64_t hash, ShaderInterpolators& interpolators);
#endif

#if (XPORT_TITLE_ID == 0x4D5308AB || (XPORT_TITLE_ID == 0x4D5307E6 || XPORT_TITLE_ID == 0x4D530919))
// Gears of War 3: shaders the cache lacks are translated on a thread of their own (XpShaderXlate)
// instead of in the D3D hook, where each took 40-100 ms of the game's render thread (phone,
// 2026-11-03: six at once when a zone streamed in froze the game ~0.35 s). Their draws are skipped
// until the translation is done, as draws whose pipeline is still compiling are. On by default on
// Android; XNATIVE_ASYNC_SHADERS=0/1 overrides.
bool AsyncRuntimeShaders();

// As PrepareRuntimeShader, but a shader that has to be translated is queued: true while it waits
// or is being translated (the caller registers it once RuntimeShaderPending says it is done).
bool QueueRuntimeShader(uint64_t hash, const uint8_t* container, uint32_t size, bool pixel);
bool RuntimeShaderPending(uint64_t hash);
// A draw needs this queued shader now (the title bound it): translated next, ahead of the level's
// others. False if it is not pending.
bool PrioritizeRuntimeShader(uint64_t hash);

// How many queued translations have finished (succeeded or failed), to tell cheaply whether any
// pending one may be done.
uint64_t RuntimeShaderSerial();

// Tools (tools/gles-shader-cache: the OpenGL ES cache built on the PC): the container translated
// for the current target, as a translation thread does, and written to the disk cache
// ($XNATIVE_SHADER_CACHE_DIR). False with error set when XenosRecomp or DXC fails. Any thread.
bool TranslateShaderToDisk(uint64_t hash, const uint8_t* container, uint32_t size, bool pixel,
                           std::string& error);
// The disk cache already has this shader for the current translator, target and key.
bool ShaderOnDiskIsCurrent(uint64_t hash, bool pixel);
#endif

// Xcompiler (Halo 4, 2026-12-10): a stock cache shader compiled with an older
// xenos_shader_common.h than the one it needs (the game's data/shader/stale_stock_shaders.inc):
// it is translated at run time from the game's microcode instead of taken from the stock cache.
bool StaleStockShader(uint64_t hash);

}  // namespace rex::graphics::xnative
