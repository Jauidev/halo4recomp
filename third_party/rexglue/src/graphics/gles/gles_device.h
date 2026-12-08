#pragma once

// The guest D3D device as the OpenGL ES renderer reads it: the same fields, at the same places, as
// the Vulkan renderer (graphics_system.cpp's k*Offset constants, moved to this game's XDK by the
// slot's xd3d_device.h), and the fixed-function state decoded from them.

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <span>

#include <rex/graphics/xnative/title_commands.h>

#include "../xnative/alpha_to_coverage_util.h"
#include "../xnative/native_clip_control.h"
#include "../xnative/native_fixed_function_policy.h"
#include "xd3d_device.h"

namespace rex::graphics::gles {

using xd3d::DeviceOffset;

inline constexpr uint32_t kCompletedFrameOffset = DeviceOffset(16552);
inline constexpr uint32_t kVertexConstantsOffset = DeviceOffset(0x780);
inline constexpr uint32_t kVertexConstantsSize = 0x1000;
inline constexpr uint32_t kPixelConstantsOffset = kVertexConstantsOffset + kVertexConstantsSize;
// Halo 3 keeps all 256 pixel registers (graphics_system.cpp kPixelConstantsSize).
inline constexpr uint32_t kPixelConstantsSize = 0x1000;
inline constexpr uint32_t kVertexBooleansOffset = DeviceOffset(0x2780);
inline constexpr uint32_t kPixelBooleansOffset = DeviceOffset(0x2790);
inline constexpr uint32_t kVertexBooleansHighOffset = DeviceOffset(0x278C);
inline constexpr uint32_t kPixelBooleansHighOffset = DeviceOffset(0x279C);
inline constexpr uint32_t kLoopConstantsOffset = DeviceOffset(0x27A0);
inline constexpr uint32_t kLoopConstantCount = 32;
inline constexpr uint32_t kTextureFetchBase = DeviceOffset(0x480);
inline constexpr uint32_t kTextureFetchSize = 0x18;
inline constexpr uint32_t kRenderTargetOffset = DeviceOffset(12432);
inline constexpr uint32_t kDepthStencilOffset = DeviceOffset(12448);
inline constexpr uint32_t kResourceDataOffset = 24;
inline constexpr uint32_t kResourceSizeOffset = 28;
inline constexpr uint32_t kIndex32Flag = 0x80000000;
inline constexpr uint32_t kClipPlane0Offset = DeviceOffset(10272);
inline constexpr uint32_t kPackedWindowOffset = DeviceOffset(10432);
inline constexpr uint32_t kPackedScissorTopLeftOffset = DeviceOffset(10436);
inline constexpr uint32_t kPackedScissorBottomRightOffset = DeviceOffset(10440);
inline constexpr uint32_t kPackedColorWriteMaskOffset = DeviceOffset(10460);
inline constexpr uint32_t kBlendConstantsOffset = DeviceOffset(10464);
inline constexpr uint32_t kAlphaReferenceOffset = DeviceOffset(10500);
inline constexpr std::array<uint32_t, xnative::kRenderTargetCount> kHardwareBlendPackedOffsets = {
    DeviceOffset(10552), DeviceOffset(10584), DeviceOffset(10588), DeviceOffset(10592)};
inline constexpr uint32_t kDepthStencilPackedOffset = DeviceOffset(10548);
inline constexpr uint32_t kAlphaTestFunctionPackedOffset = DeviceOffset(10556);
inline constexpr uint32_t kClipControlPackedOffset = DeviceOffset(10564);
inline constexpr uint32_t kCullModePackedOffset = DeviceOffset(10568);
inline constexpr uint32_t kPointSizePackedOffset = DeviceOffset(10596);
inline constexpr uint32_t kPointMinMaxPackedOffset = DeviceOffset(10600);
inline constexpr uint32_t kSampleMaskOffset = DeviceOffset(10752);
inline constexpr uint32_t kDepthBiasOffset = DeviceOffset(10836);
inline constexpr uint32_t kSlopeScaledDepthBiasOffset = DeviceOffset(10832);
inline constexpr uint32_t kBackDepthBiasOffset = DeviceOffset(10844);
inline constexpr uint32_t kBackSlopeScaledDepthBiasOffset = DeviceOffset(10840);
inline constexpr uint32_t kBlendControlOffset = DeviceOffset(11844);
inline constexpr uint32_t kScissorEnableOffset = DeviceOffset(11848);
inline constexpr uint32_t kDepthEnableOffset = DeviceOffset(11868);
inline constexpr uint32_t kStencilEnableOffset = DeviceOffset(11872);
inline constexpr uint32_t kStencilReferenceOffset = DeviceOffset(10499);
inline constexpr uint32_t kStencilMaskOffset = DeviceOffset(10498);
inline constexpr uint32_t kStencilWriteMaskOffset = DeviceOffset(10497);
inline constexpr uint32_t kBackStencilReferenceOffset = DeviceOffset(10495);
inline constexpr uint32_t kBackStencilMaskOffset = DeviceOffset(10494);
inline constexpr uint32_t kBackStencilWriteMaskOffset = DeviceOffset(10493);
inline constexpr uint32_t kViewportXOffset = DeviceOffset(12640);
inline constexpr uint32_t kViewportYOffset = DeviceOffset(12644);
inline constexpr uint32_t kViewportWidthOffset = DeviceOffset(12648);
inline constexpr uint32_t kViewportHeightOffset = DeviceOffset(12652);
inline constexpr uint32_t kViewportMinDepthOffset = DeviceOffset(12656);
inline constexpr uint32_t kViewportMaxDepthOffset = DeviceOffset(12660);

// A big-endian guest word of the device (0 past its end).
inline uint32_t LoadGuestWord(std::span<const uint8_t> bytes, size_t offset) {
  if (offset + 4 > bytes.size()) return 0;
  uint32_t value;
  std::memcpy(&value, bytes.data() + offset, sizeof(value));
  return __builtin_bswap32(value);
}

inline uint8_t LoadGuestByte(std::span<const uint8_t> bytes, size_t offset) {
  return offset < bytes.size() ? bytes[offset] : 0;
}

// The fixed-function state of one draw (graphics_system.cpp DecodeFixedFunctionState).
struct GlesFixedState {
  uint32_t depth_enable = 0;
  uint32_t depth_function = 7;
  uint32_t depth_write_enable = 0;
  uint32_t clip_control = 0;
  uint32_t user_clip_plane_enable_mask = 0;
  std::array<uint32_t, 24> clip_plane_bits{};  // planes 0-5, xyzw
  uint32_t cull_mode = 0;
  uint32_t polygon_mode = 0;  // xnative::NativePolygonMode
  std::array<uint32_t, xnative::kRenderTargetCount> blend_controls{};
  std::array<float, 4> blend_constants{};
  uint32_t alpha_test_enable = 0;
  uint32_t alpha_function = 7;
  float alpha_reference = 0.0f;
  uint32_t alpha_to_mask = 0;
  uint32_t stencil_enable = 0;
  uint32_t two_sided_stencil = 0;
  uint32_t stencil_function = 7, stencil_fail = 0, stencil_pass = 0, stencil_depth_fail = 0;
  uint32_t ccw_stencil_function = 7, ccw_stencil_fail = 0, ccw_stencil_pass = 0,
           ccw_stencil_depth_fail = 0;
  uint32_t stencil_reference = 0, stencil_mask = 0xFF, stencil_write_mask = 0xFF;
  uint32_t back_stencil_reference = 0, back_stencil_mask = 0xFF, back_stencil_write_mask = 0xFF;
  uint32_t scissor_enable = 0;
  std::array<int32_t, 4> scissor{};  // left, top, right, bottom
  uint32_t depth_bias_enable = 0;
  uint32_t slope_scaled_depth_bias_bits = 0;
  uint32_t depth_bias_bits = 0;
  uint32_t color_write_mask = 0xFFFF;
  uint32_t sample_mask = 0xFFFF;  // PA_SC_AA_MASK: a nibble per pixel of the 2x2 quad
  uint32_t point_size = 0;
  uint32_t point_minmax = 0;
  std::array<uint32_t, 6> viewport_bits{};  // x, y, width, height, min z, max z (float bits)
};

inline GlesFixedState DecodeFixedState(std::span<const uint8_t> device) {
  using namespace xnative;
  GlesFixedState state;
  const uint32_t depth_stencil = LoadGuestWord(device, kDepthStencilPackedOffset);
  const uint32_t alpha_test_function = LoadGuestWord(device, kAlphaTestFunctionPackedOffset);
  const uint32_t clip_control = LoadGuestWord(device, kClipControlPackedOffset);
  const uint32_t setup_mode = LoadGuestWord(device, kCullModePackedOffset);

  state.depth_enable = LoadGuestWord(device, kDepthEnableOffset);
  state.depth_function = (depth_stencil & 0x00000070) >> 4;
  state.depth_write_enable = (depth_stencil & 0x00000004) >> 2;
  state.clip_control = clip_control;
  state.user_clip_plane_enable_mask = NativeUserClipPlaneEnableMask(clip_control);
  for (uint32_t i = 0; i < state.clip_plane_bits.size(); ++i) {
    state.clip_plane_bits[i] = LoadGuestWord(device, kClipPlane0Offset + i * 4);
  }
  state.cull_mode = setup_mode & 0x7u;
  state.polygon_mode = uint32_t(SelectNativePolygonMode(setup_mode, state.cull_mode));
  for (uint32_t target = 0; target < state.blend_controls.size(); ++target) {
    state.blend_controls[target] = LoadGuestWord(device, kHardwareBlendPackedOffsets[target]);
  }
  for (uint32_t i = 0; i < 4; ++i) {
    state.blend_constants[i] =
        std::bit_cast<float>(LoadGuestWord(device, kBlendConstantsOffset + i * 4));
  }
  state.alpha_test_enable = (alpha_test_function & 0x00000008) >> 3;
  state.alpha_function = alpha_test_function & 0x7;
  state.alpha_reference = std::bit_cast<float>(LoadGuestWord(device, kAlphaReferenceOffset));
  state.alpha_to_mask = PackNativeAlphaToMask(alpha_test_function);

  state.stencil_enable = LoadGuestWord(device, kStencilEnableOffset);
  state.two_sided_stencil = (depth_stencil & 0x00000080) >> 7;
  state.stencil_function = (depth_stencil & 0x00000700) >> 8;
  state.stencil_fail = (depth_stencil & 0x00003800) >> 11;
  state.stencil_pass = (depth_stencil & 0x0001C000) >> 14;
  state.stencil_depth_fail = (depth_stencil & 0x000E0000) >> 17;
  state.ccw_stencil_function = (depth_stencil & 0x00700000) >> 20;
  state.ccw_stencil_fail = (depth_stencil & 0x03800000) >> 23;
  state.ccw_stencil_pass = (depth_stencil & 0x1C000000) >> 26;
  state.ccw_stencil_depth_fail = (depth_stencil & 0xE0000000) >> 29;
  state.stencil_reference = LoadGuestByte(device, kStencilReferenceOffset);
  state.stencil_mask = LoadGuestByte(device, kStencilMaskOffset);
  state.stencil_write_mask = LoadGuestByte(device, kStencilWriteMaskOffset);
  state.back_stencil_reference = LoadGuestByte(device, kBackStencilReferenceOffset);
  state.back_stencil_mask = LoadGuestByte(device, kBackStencilMaskOffset);
  state.back_stencil_write_mask = LoadGuestByte(device, kBackStencilWriteMaskOffset);

  state.scissor_enable = LoadGuestWord(device, kScissorEnableOffset);
  const NativeDepthBiasFaceState front_bias = {(setup_mode & 0x00000800u) != 0,
                                               LoadGuestWord(device, kSlopeScaledDepthBiasOffset),
                                               LoadGuestWord(device, kDepthBiasOffset)};
  const NativeDepthBiasFaceState back_bias = {
      (setup_mode & 0x00001000u) != 0, LoadGuestWord(device, kBackSlopeScaledDepthBiasOffset),
      LoadGuestWord(device, kBackDepthBiasOffset)};
  const NativeDepthBiasSelection bias = SelectNativeDepthBias(state.cull_mode, front_bias, back_bias);
  // Front and back biases that differ (not representable): the front one, as most draws.
  const NativeDepthBiasFaceState selected = bias.representable ? bias.selected : front_bias;
  state.depth_bias_enable = selected.enabled ? 1u : 0u;
  state.slope_scaled_depth_bias_bits = selected.slope_bits;
  state.depth_bias_bits = selected.constant_bits;

  state.color_write_mask = LoadGuestWord(device, kPackedColorWriteMaskOffset) & 0xFFFFu;
  state.sample_mask = LoadGuestWord(device, kSampleMaskOffset) & 0xFFFFu;
  state.point_size = LoadGuestWord(device, kPointSizePackedOffset);
  state.point_minmax = LoadGuestWord(device, kPointMinMaxPackedOffset);
  state.viewport_bits = {
      NativeViewportCoordinateBits(LoadGuestWord(device, kViewportXOffset)),
      NativeViewportCoordinateBits(LoadGuestWord(device, kViewportYOffset)),
      NativeViewportCoordinateBits(LoadGuestWord(device, kViewportWidthOffset)),
      NativeViewportCoordinateBits(LoadGuestWord(device, kViewportHeightOffset)),
      LoadGuestWord(device, kViewportMinDepthOffset),
      LoadGuestWord(device, kViewportMaxDepthOffset),
  };
  const NativePackedScissorState scissor =
      DecodeNativePackedScissor(LoadGuestWord(device, kPackedScissorTopLeftOffset),
                                LoadGuestWord(device, kPackedScissorBottomRightOffset),
                                LoadGuestWord(device, kPackedWindowOffset));
  state.scissor = scissor.rectangle;
  return state;
}

// A surface object's descriptor (graphics_system.cpp CaptureSurfaceDescriptor).
inline xnative::SurfaceDescriptor ReadSurfaceDescriptor(const uint8_t* object, uint32_t handle) {
  xnative::SurfaceDescriptor descriptor;
  descriptor.handle = handle;
  if (!handle || !object) return descriptor;
  const auto load_word = [object](size_t offset) {
    uint32_t value;
    std::memcpy(&value, object + offset, sizeof(value));
    return __builtin_bswap32(value);
  };
  descriptor.flags = load_word(0);
  descriptor.base = load_word(24);
  descriptor.address = load_word(28);
  descriptor.packed_dimensions = load_word(36);
  descriptor.format = load_word(40);
  descriptor.width = (std::rotl(descriptor.packed_dimensions, 14) & 0x3FFF) + 1;
  descriptor.height = (std::rotl(descriptor.packed_dimensions, 29) & 0x7FFF) + 1;
  return descriptor;
}

}  // namespace rex::graphics::gles
