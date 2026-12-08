#pragma once
// Xcompiler (Halo 4, rend67): the texture fetches of a shader with many of them, made cheaper
// without changing a value.
//
// Measured 2026-12-07: the campaign loading screen ran at 3.5 fps, its GPU frame 275 ms, of which
// 221 ms were three draws of ps 55F63E3AA294D3D0 (a 208-tap blur of a 320x180 target, 57,600
// pixels: 12 M fetches a draw, which this GPU does in a few ms). After each fetch XenosRecomp's
// SPIR-V reloads the fetch constant and the texture index from memory (3 loads x 208) and applies
// the fetch constant's gamma, sign and exponent corrections inside three conditional branches
// (637 branches): with a branch after every fetch the GPU cannot overlap the fetches. The same
// shader with the repeated loads shared and the corrections computed without branches (OpSelect)
// drew the screen in 100 ms a frame (dbgshaders test, same image), and the loading took 11.6 s
// instead of 26 s (the game loads at the pace of its frames).
//
// 1. A load of a read-only pointer (physical storage buffer, uniform, push constant, uniform
//    constant: nothing in the shader writes them) already loaded becomes OpCopyObject of the first
//    load, when that first load is in the block that defines the pointer (so it dominates every
//    later use of the pointer). Not when the shader writes any buffer memory.
// 2. An if-construct whose then-block is only pure arithmetic (OpSelectionMerge %M /
//    OpBranchConditional %c %T %M / %T: body / OpBranch %M / %M: OpPhi...) becomes the body in
//    the header block and an OpSelect per phi. Only when %M and %T are reached from nowhere else.
//    Pure: no memory access, no image operation, no integer division, no derivative.
// Applied to shaders with at least `min_samples` image sample/fetch/gather instructions.
#include <array>
#include <cstdint>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rex::graphics::xnative {

struct SpirvBranchlessFetchResult {
  std::vector<uint32_t> words;
  uint32_t samples = 0;
  uint32_t loads_shared = 0;
  uint32_t branches_removed = 0;
};

namespace spirv_branchless_detail {

constexpr uint32_t kMagic = 0x07230203u;
constexpr uint16_t kOpNop = 0, kOpExtInstImport = 11, kOpExtInst = 12, kOpTypeBool = 20,
                   kOpTypeVector = 23, kOpTypePointer = 32, kOpFunction = 54,
                   kOpFunctionCall = 57, kOpVariable = 59, kOpLoad = 61, kOpStore = 62,
                   kOpCopyMemory = 63, kOpCopyMemorySized = 64, kOpAccessChain = 65,
                   kOpInBoundsAccessChain = 66, kOpPtrAccessChain = 67, kOpCopyObject = 83,
                   kOpImageWrite = 99, kOpBitcast = 124, kOpSelect = 169, kOpPhi = 245,
                   kOpLoopMerge = 246, kOpSelectionMerge = 247, kOpLabel = 248, kOpBranch = 249,
                   kOpBranchConditional = 250, kOpSwitch = 251, kOpCompositeConstruct = 80;
constexpr uint32_t kStorageUniformConstant = 0, kStorageUniform = 2, kStorageOutput = 3,
                   kStoragePrivate = 6, kStorageFunction = 7, kStoragePushConstant = 9,
                   kStoragePhysicalStorageBuffer = 5349;

inline bool IsSample(uint16_t op) {
  // OpImageSample*Lod (87-94), OpImageFetch (95), OpImageGather (96), OpImageDrefGather (97),
  // OpImageSparseSample* (305-312) and OpImageSparseFetch/Gather (313-315).
  return (op >= 87 && op <= 97) || (op >= 305 && op <= 315);
}

inline bool IsPure(uint16_t op, const uint32_t* w, uint32_t glsl_set) {
  switch (op) {
    case kOpNop:
    case kOpCopyObject:
    case kOpBitcast:
    case kOpSelect:
    case kOpCompositeConstruct:
    case 79:  // OpVectorShuffle
    case 81:  // OpCompositeExtract
    case 82:  // OpCompositeInsert
      return true;
    case kOpExtInst: {
      // GLSL.std.450 without the ones taking pointers (Modf 35, Frexp 51) or interpolating
      // (InterpolateAt* 76-78).
      const uint32_t instruction = w[4];
      return w[3] == glsl_set && instruction != 35 && instruction != 51 &&
             !(instruction >= 76 && instruction <= 78);
    }
    default:
      break;
  }
  // Conversions (OpConvertFToU..OpFConvert), negations, add/sub/mul, float division and
  // remainders (OpFDiv 136, OpFRem 140, OpFMod 141), vector/matrix products and dot.
  if (op >= 109 && op <= 115) return true;
  if (op >= 126 && op <= 133) return true;
  if (op == 136 || op == 140 || op == 141) return true;
  if (op >= 142 && op <= 148) return true;
  // OpAny..OpIsInf, logical and comparison ops (OpLogicalEqual..OpFUnordGreaterThanEqual).
  if (op >= 154 && op <= 157) return true;
  if (op >= 164 && op <= 191) return true;
  // Shifts, bitwise ops, bit field ops and OpBitCount.
  if (op >= 194 && op <= 205) return true;
  return false;
}

struct Inst {
  size_t offset;
  uint16_t op;
  uint16_t count;
};

inline bool Parse(const std::vector<uint32_t>& words, std::vector<Inst>& out) {
  if (words.size() < 5 || words[0] != kMagic) return false;
  out.clear();
  for (size_t i = 5; i < words.size();) {
    const uint32_t count = words[i] >> 16;
    if (!count || i + count > words.size()) return false;
    out.push_back({i, uint16_t(words[i] & 0xFFFF), uint16_t(count)});
    i += count;
  }
  return true;
}

// 1: the repeated loads of read-only pointers as copies of the first. In place (an OpLoad of 4-6
// words becomes OpCopyObject of 4 and OpNop padding).
inline uint32_t ShareLoads(std::vector<uint32_t>& words, const std::vector<Inst>& insts) {
  std::unordered_map<uint32_t, uint32_t> pointer_type_class;  // OpTypePointer -> storage class
  std::unordered_map<uint32_t, uint32_t> value_type;          // result -> type
  for (const Inst& inst : insts) {
    const uint32_t* w = words.data() + inst.offset;
    if (inst.op == kOpTypePointer && inst.count >= 4) pointer_type_class[w[1]] = w[2];
    if ((inst.op == kOpVariable || inst.op == kOpAccessChain ||
         inst.op == kOpInBoundsAccessChain || inst.op == kOpPtrAccessChain ||
         inst.op == kOpBitcast || inst.op == kOpCopyObject) &&
        inst.count >= 3) {
      value_type[w[2]] = w[1];
    }
  }
  const auto storage_class = [&](uint32_t pointer) -> std::optional<uint32_t> {
    const auto type = value_type.find(pointer);
    if (type == value_type.end()) return std::nullopt;
    const auto found = pointer_type_class.find(type->second);
    if (found == pointer_type_class.end()) return std::nullopt;
    return found->second;
  };
  // Nothing may write memory a shared load reads.
  for (const Inst& inst : insts) {
    const uint32_t* w = words.data() + inst.offset;
    if (inst.op == kOpFunctionCall || inst.op == kOpCopyMemory ||
        inst.op == kOpCopyMemorySized || inst.op == kOpImageWrite ||
        (inst.op >= 227 && inst.op <= 242)) {  // atomics
      return 0;
    }
    if (inst.op == kOpStore && inst.count >= 3) {
      const auto written = storage_class(w[1]);
      if (!written || (*written != kStorageFunction && *written != kStoragePrivate &&
                       *written != kStorageOutput)) {
        return 0;
      }
    }
  }
  std::unordered_map<uint32_t, uint32_t> defined_in;  // function-local pointer -> its block
  std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> first_load;  // ptr -> type, value
  std::unordered_set<uint32_t> not_shared;
  uint32_t block = 0, shared = 0;
  for (const Inst& inst : insts) {
    uint32_t* w = words.data() + inst.offset;
    if (inst.op == kOpFunction) block = 0;
    if (inst.op == kOpLabel && inst.count >= 2) block = w[1];
    if (block && inst.count >= 3 &&
        (inst.op == kOpAccessChain || inst.op == kOpInBoundsAccessChain ||
         inst.op == kOpPtrAccessChain || inst.op == kOpBitcast || inst.op == kOpCopyObject) &&
        pointer_type_class.count(w[1])) {
      defined_in[w[2]] = block;
    }
    if (inst.op != kOpLoad || inst.count < 4 || inst.count > 6 || !block) continue;
    const uint32_t pointer = w[3];
    // No memory operands, or Aligned (2) alone.
    if (inst.count >= 5 && w[4] != 0 && w[4] != 2) {
      not_shared.insert(pointer);
      continue;
    }
    const auto klass = storage_class(pointer);
    if (!klass || (*klass != kStoragePhysicalStorageBuffer && *klass != kStorageUniform &&
                   *klass != kStoragePushConstant && *klass != kStorageUniformConstant)) {
      continue;
    }
    if (not_shared.count(pointer)) continue;
    const auto first = first_load.find(pointer);
    if (first == first_load.end()) {
      const auto definition = defined_in.find(pointer);
      if (definition == defined_in.end() || definition->second != block) {
        not_shared.insert(pointer);  // its first load may not dominate the others
        continue;
      }
      first_load.emplace(pointer, std::pair{w[1], w[2]});
      continue;
    }
    if (first->second.first != w[1]) continue;
    const uint32_t type = w[1], result = w[2], value = first->second.second;
    w[0] = uint32_t(4) << 16 | kOpCopyObject;
    w[1] = type;
    w[2] = result;
    w[3] = value;
    for (uint32_t pad = 4; pad < inst.count; ++pad) w[pad] = uint32_t(1) << 16 | kOpNop;
    ++shared;
  }
  return shared;
}

}  // namespace spirv_branchless_detail

inline std::optional<SpirvBranchlessFetchResult> MakeSpirvFetchCorrectionsBranchless(
    const std::vector<uint32_t>& in, uint32_t min_samples) {
  using namespace spirv_branchless_detail;
  std::vector<Inst> insts;
  if (!min_samples || !Parse(in, insts)) return std::nullopt;
  SpirvBranchlessFetchResult result;
  for (const Inst& inst : insts)
    if (IsSample(inst.op)) ++result.samples;
  if (result.samples < min_samples) return std::nullopt;

  std::vector<uint32_t> words = in;
  result.loads_shared = ShareLoads(words, insts);

  // Facts for the branches: types, the GLSL.std.450 set, bool vectors, label references.
  uint32_t glsl_set = 0, bool_type = 0, bound = words[3];
  std::array<uint32_t, 5> bool_vector{};  // by component count
  std::unordered_map<uint32_t, uint32_t> vector_size;  // vector type -> components
  std::unordered_set<uint32_t> scalar_types;
  std::unordered_map<uint32_t, uint32_t> label_refs;
  for (const Inst& inst : insts) {
    const uint32_t* w = words.data() + inst.offset;
    switch (inst.op) {
      case kOpExtInstImport:
        if (inst.count >= 3 &&
            std::string_view(reinterpret_cast<const char*>(w + 2)).starts_with("GLSL.std.450"))
          glsl_set = w[1];
        break;
      case kOpTypeBool:
        bool_type = w[1];
        scalar_types.insert(w[1]);
        break;
      case 21:  // OpTypeInt
      case 22:  // OpTypeFloat
        scalar_types.insert(w[1]);
        break;
      case kOpTypeVector:
        vector_size[w[1]] = w[3];
        if (w[2] == bool_type && w[3] < bool_vector.size()) bool_vector[w[3]] = w[1];
        break;
      case kOpBranch:
        ++label_refs[w[1]];
        break;
      case kOpBranchConditional:
        ++label_refs[w[2]];
        ++label_refs[w[3]];
        break;
      case kOpSelectionMerge:
        ++label_refs[w[1]];
        break;
      case kOpLoopMerge:
        ++label_refs[w[1]];
        ++label_refs[w[2]];
        break;
      case kOpSwitch:
        ++label_refs[w[2]];
        for (uint32_t k = 4; k < inst.count; k += 2) ++label_refs[w[k]];
        break;
      default:
        break;
    }
  }
  if (!bool_type) {
    if (!result.loads_shared) return std::nullopt;
    result.words = std::move(words);
    return result;
  }
  // The bool vectors a select may need, declared after OpTypeBool when missing.
  std::array<uint32_t, 5> added_bool_vector{};
  for (uint32_t n = 2; n <= 4; ++n) {
    if (!bool_vector[n]) {
      added_bool_vector[n] = bound++;
      bool_vector[n] = added_bool_vector[n];
    }
  }

  std::vector<uint32_t> out;
  out.reserve(words.size() + words.size() / 8);
  out.insert(out.end(), words.begin(), words.begin() + 5);
  std::unordered_map<uint32_t, uint32_t> merged_into;  // merge label -> block it joined
  const auto resolve = [&](uint32_t label) {
    for (auto found = merged_into.find(label); found != merged_into.end();
         found = merged_into.find(label)) {
      label = found->second;
    }
    return label;
  };
  const auto emit = [&](const Inst& inst) {
    out.insert(out.end(), words.begin() + inst.offset, words.begin() + inst.offset + inst.count);
  };
  uint32_t block = 0;
  for (size_t index = 0; index < insts.size(); ++index) {
    const Inst& inst = insts[index];
    const uint32_t* w = words.data() + inst.offset;
    if (inst.op == kOpFunction) block = 0;
    if (inst.op == kOpLabel) block = w[1];
    if (inst.op == kOpPhi) {
      // Parents that were merged into an earlier block.
      const size_t at = out.size();
      emit(inst);
      for (uint32_t k = 4; k < inst.count; k += 2) out[at + k] = resolve(out[at + k]);
      continue;
    }
    if (inst.op == kOpSelectionMerge && inst.count == 3 && block && index + 2 < insts.size()) {
      const Inst& branch = insts[index + 1];
      const uint32_t* b = words.data() + branch.offset;
      const uint32_t merge = w[1];
      bool matched = false;
      if (branch.op == kOpBranchConditional && branch.count == 4 && label_refs[merge] == 3) {
        const uint32_t condition = b[1];
        uint32_t then_block = 0;
        bool then_when_true = true;
        if (b[3] == merge) {
          then_block = b[2];
        } else if (b[2] == merge) {
          then_block = b[3];
          then_when_true = false;
        }
        const Inst& then_label = insts[index + 2];
        if (then_block && then_block != merge && label_refs[then_block] == 1 &&
            then_label.op == kOpLabel && words[then_label.offset + 1] == then_block) {
          size_t body_end = index + 3;
          bool pure = true;
          while (body_end < insts.size() && insts[body_end].op != kOpBranch) {
            const Inst& body = insts[body_end];
            if (!IsPure(body.op, words.data() + body.offset, glsl_set)) {
              pure = false;
              break;
            }
            ++body_end;
          }
          if (pure && body_end + 1 < insts.size() &&
              words[insts[body_end].offset + 1] == merge &&
              insts[body_end + 1].op == kOpLabel &&
              words[insts[body_end + 1].offset + 1] == merge) {
            // The phis of the merge block: two parents, the then-block and this block.
            size_t phi_end = body_end + 2;
            bool phis_ok = true;
            while (phi_end < insts.size() && insts[phi_end].op == kOpPhi) {
              const Inst& phi = insts[phi_end];
              const uint32_t* p = words.data() + phi.offset;
              const bool parents_ok =
                  phi.count == 7 &&
                  ((p[4] == then_block && resolve(p[6]) == block) ||
                   (p[6] == then_block && resolve(p[4]) == block));
              const bool type_ok = scalar_types.count(p[1]) ||
                                   (vector_size.count(p[1]) && vector_size[p[1]] <= 4);
              if (!parents_ok || !type_ok) {
                phis_ok = false;
                break;
              }
              ++phi_end;
            }
            if (phis_ok) {
              for (size_t k = index + 3; k < body_end; ++k) emit(insts[k]);
              for (size_t k = body_end + 2; k < phi_end; ++k) {
                const uint32_t* p = words.data() + insts[k].offset;
                const uint32_t from_then = p[4] == then_block ? p[3] : p[5];
                const uint32_t from_header = p[4] == then_block ? p[5] : p[3];
                uint32_t select_condition = condition;
                if (const auto size = vector_size.find(p[1]); size != vector_size.end()) {
                  select_condition = bound++;
                  out.push_back((3 + size->second) << 16 | kOpCompositeConstruct);
                  out.push_back(bool_vector[size->second]);
                  out.push_back(select_condition);
                  for (uint32_t c = 0; c < size->second; ++c) out.push_back(condition);
                }
                out.push_back(uint32_t(6) << 16 | kOpSelect);
                out.push_back(p[1]);
                out.push_back(p[2]);
                out.push_back(select_condition);
                out.push_back(then_when_true ? from_then : from_header);
                out.push_back(then_when_true ? from_header : from_then);
              }
              merged_into[merge] = block;
              ++result.branches_removed;
              index = phi_end - 1;
              matched = true;
            }
          }
        }
      }
      if (matched) continue;
    }
    emit(inst);
    if (inst.op == kOpTypeBool) {
      for (uint32_t n = 2; n <= 4; ++n) {
        if (!added_bool_vector[n]) continue;
        out.push_back(uint32_t(4) << 16 | kOpTypeVector);
        out.push_back(added_bool_vector[n]);
        out.push_back(bool_type);
        out.push_back(n);
      }
    }
  }
  if (!result.loads_shared && !result.branches_removed) return std::nullopt;
  if (!result.branches_removed) {
    result.words = std::move(words);
    return result;
  }
  out[3] = bound;
  result.words = std::move(out);
  return result;
}

}  // namespace rex::graphics::xnative
