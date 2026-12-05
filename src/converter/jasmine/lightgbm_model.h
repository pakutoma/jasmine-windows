#ifndef MOZC_CONVERTER_JASMINE_LIGHTGBM_MODEL_H_
#define MOZC_CONVERTER_JASMINE_LIGHTGBM_MODEL_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"

namespace mozc::jasmine {

// Pure C++ LightGBM text model evaluator (numerical splits + missing handling;
// identical 0-ULP semantics to LightGbmModel.kt / kkcgo lgbm.go).
//
// All trees are packed into contiguous flat arrays with precomputed missing
// split flags (FLAG_LE / FLAG_NOT_GT / FLAG_ZERO_L / FLAG_ZERO_R /
// FLAG_FALLBACK) to minimize pointer chasing and branch overhead.
class LightGbmModel {
 public:
  // Precompiled plan for L2 partial tree-resume evaluation when only a subset
  // of feature columns may change across consecutive candidate evaluations.
  struct PartialPlan {
    // bit31 = FLAG_NOT_GT, bit30 = is_mutable_node, bit0..29 = feature_idx.
    std::vector<uint32_t> packed_feat;
  };

  LightGbmModel() = default;

  static absl::StatusOr<LightGbmModel> LoadFromFile(
      absl::string_view path, const std::atomic<bool>* cancel = nullptr);
  static absl::StatusOr<LightGbmModel> Parse(
      absl::string_view content, const std::atomic<bool>* cancel = nullptr);

  const std::vector<std::string>& feature_names() const {
    return feature_names_;
  }
  size_t tree_count() const { return tree_root_.size(); }

  // Builds a 1-byte-per-tree resume plan when `mutable_features[f] != 0` marks
  // all columns that may vary between L2 cache hits. Returns std::nullopt if
  // the model is not simple_only or exceeds 1-byte node/leaf limits (127 / 128).
  std::optional<PartialPlan> CompilePartialPlan(
      absl::Span<const uint8_t> mutable_features) const;

  // Raw margin score for a single candidate (sum over all trees).
  double RawScore(absl::Span<const double> x) const;

  // Batch evaluation over `count` candidates stored contiguously in `xs_flat`
  // with row stride `stride` (tree-outer loop for L1/L2 cache locality;
  // 0-ULP bit-identical to calling RawScore per candidate).
  void RawScoresFlat(const double* xs_flat, size_t stride, size_t count,
                     double* out) const;

  // Evaluates the selected candidate indices `idxs[0..count-1]` from root and
  // records per-tree 1-byte resume positions into `resumes_out[idx][ti]`
  // (>= 0: local node index of first mutable split; < 0: ~local_leaf_index for
  // trees whose path touched no mutable feature).
  void RawScoresAndRecordBatch(const double* xs_flat, size_t stride,
                               const int* idxs, size_t count,
                               const PartialPlan& plan,
                               int8_t* const* resumes_out, double* out) const;

  // Resumes evaluation for `idxs[0..count-1]` from previously recorded
  // `resumes[idx][ti]`. Trees that hit an invariant leaf skip traversal
  // completely. Tree sum order is strictly 0..tree_count-1 (0-ULP bit-exact).
  void RawScoresFromResumeBatch(const double* xs_flat, size_t stride,
                                const int* idxs, size_t count,
                                const int8_t* const* resumes,
                                double* out) const;

  // Evaluates a subset of candidates `idxs[0..count-1]` without a PartialPlan.
  void RawScoresBatch(const double* xs_flat, size_t stride, const int* idxs,
                      size_t count, double* out) const;

 private:
  static constexpr uint8_t kFlagLe = 0;
  static constexpr uint8_t kFlagNotGt = 1;
  static constexpr uint8_t kFlagZeroL = 2;
  static constexpr uint8_t kFlagZeroR = 3;
  static constexpr uint8_t kFlagFallback = 4;
  static constexpr uint32_t kNotGtBit = 1u << 31;
  static constexpr uint32_t kMutBit = 1u << 30;
  static constexpr uint32_t kFeatMask = (1u << 30) - 1u;

  std::vector<std::string> feature_names_;
  // >= 0: root index into all_feature_; < 0: single-leaf tree (~leaf_idx).
  std::vector<int32_t> tree_root_;
  std::vector<int32_t> tree_node_off_;
  std::vector<int32_t> tree_leaf_off_;
  int32_t max_nodes_per_tree_ = 0;
  int32_t max_leaves_per_tree_ = 0;
  std::vector<int32_t> all_feature_;
  // For simple_only_: >= 0 means FLAG_LE(feat), < 0 means FLAG_NOT_GT(~feat).
  std::vector<int32_t> all_feat_flag_;
  std::vector<double> all_threshold_;
  std::vector<uint8_t> all_flag_;
  // >= 0: absolute node index; < 0: ~absolute_leaf_index.
  std::vector<int32_t> all_left_;
  std::vector<int32_t> all_right_;
  std::vector<double> all_leaf_;
  bool simple_only_ = true;
};

}  // namespace mozc::jasmine

#endif  // MOZC_CONVERTER_JASMINE_LIGHTGBM_MODEL_H_
