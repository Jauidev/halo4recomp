#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rex::graphics::xnative {

// Recipes are loaded once, then removed as their shaders arrive. IDs stay
// stable for the lifetime of the compiler, including retries after a full queue.
template <class Record>
class NativeMobileReplay {
 public:
  void push_back(const Record& record) {
    const auto id = static_cast<uint32_t>(records_.size());
    records_.push_back(std::make_unique<Record>(record));
    const auto& recipe = record.recipe;
    for (size_t i = 0; i < recipe.stage_count && i < recipe.shaders.size(); ++i)
      by_shader_[recipe.shaders[i].title_hash].push_back(id);
  }

  // nullptr selects a full pass (initial load, retry or descriptor change).
  // Preserve the original compilation order when multiple shaders arrive.
  const std::vector<uint32_t>& Select(const std::unordered_set<uint64_t>* hashes) {
    selected_.clear();
    if (!hashes) {
      for (uint32_t id = 0; id < records_.size(); ++id)
        if (records_[id]) selected_.push_back(id);
    } else {
      for (const auto hash : *hashes) {
        const auto found = by_shader_.find(hash);
        if (found != by_shader_.end())
          selected_.insert(selected_.end(), found->second.begin(), found->second.end());
      }
      std::sort(selected_.begin(), selected_.end());
      selected_.erase(std::unique(selected_.begin(), selected_.end()), selected_.end());
    }
    return selected_;
  }

  const Record* Get(uint32_t id) const { return records_[id].get(); }
  void Remove(uint32_t id) { records_[id].reset(); }

 private:
  std::vector<std::unique_ptr<Record>> records_;
  std::unordered_map<uint64_t, std::vector<uint32_t>> by_shader_;
  std::vector<uint32_t> selected_;
};

}  // namespace rex::graphics::xnative
