#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace rex::graphics::xnative {

// Tracks commands actually emitted into one command buffer. This owns no GPU
// resources. Reset at recording boundaries and after any external draw path.
// Floating-point state is passed as bits, preserving signed zero and NaN values.
template <size_t DescriptorSetCount>
class NativeDrawStateCache {
 public:
  void Reset() { *this = {}; }

  bool UpdatePipeline(uint64_t pipeline) {
    if (!pipeline_.Update(pipeline)) {
      return false;
    }
    // Xcompiler (Halo 4, 2026-11-27, audit + code check): every pipeline bound through this cache
    // (BindCommonDrawState) declares the same seven dynamic states (graphics_system.cpp
    // CreateDrawPipeline, native_pipeline_recipe.h), and Vulkan keeps dynamic state across binds
    // of pipelines that declare it dynamic. Every other bind (resolve conversions, handoffs,
    // materialization, present, compute) calls Reset() afterwards. Clearing the values here
    // re-emitted viewport, scissor, depth bias, the three stencil states and the blend constants
    // on every pipeline change: ~16000 vkCmdSet* a frame.
    return true;
  }

  bool UpdateDescriptors(uint64_t layout,
                         const std::array<uint64_t, DescriptorSetCount>& sets) {
    return descriptors_.Update({layout, sets});
  }
  bool UpdateViewport(const std::array<uint32_t, 6>& bits) { return viewport_.Update(bits); }
  bool UpdateScissor(const std::array<int64_t, 4>& rectangle) {
    return scissor_.Update(rectangle);
  }
  bool UpdateDepthBias(const std::array<uint32_t, 3>& bits) { return depth_bias_.Update(bits); }
  bool UpdateStencil(const std::array<uint32_t, 6>& faces) { return stencil_.Update(faces); }
  bool UpdateBlendConstants(const std::array<uint32_t, 4>& bits) {
    return blend_constants_.Update(bits);
  }
  bool UpdatePushConstants(uint64_t layout, const std::array<uint64_t, 3>& addresses) {
    return push_constants_.Update({layout, addresses});
  }
  // Vertex buffer bindings are command-buffer state that survives pipeline
  // and render-pass changes; the command buffer is part of the value.
  bool UpdateVertexBuffer(uint64_t command_buffer, uint32_t binding, uint64_t buffer,
                          uint64_t offset) {
    if (binding >= vertex_buffers_.size()) return true;
    return vertex_buffers_[binding].Update({command_buffer, buffer, offset});
  }

 private:
  template <typename Value>
  struct Tracked {
    std::optional<Value> last;
    bool Update(const Value& value) {
      if (last && *last == value) {
        return false;
      }
      last = value;
      return true;
    }
  };
  template <size_t Count>
  struct LayoutValues {
    uint64_t layout;
    std::array<uint64_t, Count> values;
    bool operator==(const LayoutValues&) const = default;
  };

  Tracked<uint64_t> pipeline_;
  Tracked<LayoutValues<DescriptorSetCount>> descriptors_;
  Tracked<std::array<uint32_t, 6>> viewport_;
  Tracked<std::array<int64_t, 4>> scissor_;
  Tracked<std::array<uint32_t, 3>> depth_bias_;
  Tracked<std::array<uint32_t, 6>> stencil_;
  Tracked<std::array<uint32_t, 4>> blend_constants_;
  Tracked<LayoutValues<3>> push_constants_;
  std::array<Tracked<std::array<uint64_t, 3>>, 32> vertex_buffers_;
};

}  // namespace rex::graphics::xnative
