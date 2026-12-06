#include "converter/jasmine/lightgbm_model.h"

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "converter/jasmine/mapped_file.h"

namespace mozc::jasmine {
namespace {

constexpr double kZeroThreshold = 1e-35;

struct RawTree {
  std::vector<int32_t> feature;
  std::vector<double> threshold;
  std::vector<uint8_t> decision;
  std::vector<int32_t> left;
  std::vector<int32_t> right;
  std::vector<double> leaf;
};

bool ParseInts(absl::string_view s, std::vector<int32_t>* out) {
  out->clear();
  for (absl::string_view tok : absl::StrSplit(s, ' ', absl::SkipEmpty())) {
    int32_t v = 0;
    if (!absl::SimpleAtoi(tok, &v)) return false;
    out->push_back(v);
  }
  return true;
}

bool ParseUInt8s(absl::string_view s, std::vector<uint8_t>* out) {
  out->clear();
  for (absl::string_view tok : absl::StrSplit(s, ' ', absl::SkipEmpty())) {
    uint32_t v = 0;
    if (!absl::SimpleAtoi(tok, &v) || v > 255) return false;
    out->push_back(static_cast<uint8_t>(v));
  }
  return true;
}

bool ParseDoubles(absl::string_view s, std::vector<double>* out) {
  out->clear();
  for (absl::string_view tok : absl::StrSplit(s, ' ', absl::SkipEmpty())) {
    if (tok == "inf" || tok == "+inf") {
      out->push_back(std::numeric_limits<double>::infinity());
      continue;
    }
    if (tok == "-inf") {
      out->push_back(-std::numeric_limits<double>::infinity());
      continue;
    }
    if (tok == "nan" || tok == "NaN") {
      out->push_back(std::numeric_limits<double>::quiet_NaN());
      continue;
    }
    std::string tmp(tok);
    char* end = nullptr;
    double v = std::strtod(tmp.c_str(), &end);
    if (end == tmp.c_str() || *end != '\0') return false;
    out->push_back(v);
  }
  return true;
}

bool IsCanceled(const std::atomic<bool>* cancel) {
  return cancel != nullptr && cancel->load(std::memory_order_acquire);
}

}  // namespace

constexpr size_t kMaxModelFileBytes = 128ULL * 1024 * 1024;  // 128 MiB

absl::StatusOr<LightGbmModel> LightGbmModel::LoadFromFile(
    absl::string_view path, const std::atomic<bool>* cancel) {
  if (IsCanceled(cancel)) {
    return absl::CancelledError("LightGbmModel::LoadFromFile canceled");
  }
  auto mf_or = MappedFile::Open(path);
  if (!mf_or.ok()) return mf_or.status();
  if (mf_or->size() > kMaxModelFileBytes) {
    return absl::ResourceExhaustedError(
        absl::StrCat("LightGBM model file exceeds maximum size: ", path));
  }
  if (IsCanceled(cancel)) {
    return absl::CancelledError("LightGbmModel::LoadFromFile canceled");
  }
  absl::string_view view(reinterpret_cast<const char*>(mf_or->data()),
                         mf_or->size());
  return Parse(view, cancel);
}

absl::StatusOr<LightGbmModel> LightGbmModel::Parse(
    absl::string_view content, const std::atomic<bool>* cancel) {
  if (IsCanceled(cancel)) {
    return absl::CancelledError("LightGbmModel::Parse canceled");
  }
  LightGbmModel model;
  std::vector<RawTree> raw_trees;
  bool in_tree = false;
  std::unordered_map<std::string, absl::string_view> cur;

  auto flush = [&]() -> absl::Status {
    if (IsCanceled(cancel)) {
      return absl::CancelledError("LightGbmModel::Parse canceled");
    }
    if (!in_tree) return absl::OkStatus();
    in_tree = false;
    auto it_nl = cur.find("num_leaves");
    if (it_nl == cur.end()) {
      return absl::InvalidArgumentError("LightGBM tree missing num_leaves");
    }
    int32_t n_leaves = 0;
    if (!absl::SimpleAtoi(it_nl->second, &n_leaves) || n_leaves <= 0) {
      return absl::InvalidArgumentError("LightGBM tree has invalid num_leaves");
    }
    RawTree t;
    if (n_leaves == 1) {
      auto it_lv = cur.find("leaf_value");
      if (it_lv == cur.end()) {
        return absl::InvalidArgumentError(
            "LightGBM 1-leaf tree missing leaf_value");
      }
      if (!ParseDoubles(it_lv->second, &t.leaf) || t.leaf.size() != 1) {
        return absl::InvalidArgumentError("Failed to parse 1-leaf value");
      }
    } else {
      auto get = [&](const char* k) -> absl::StatusOr<absl::string_view> {
        auto it = cur.find(k);
        if (it == cur.end()) {
          return absl::InvalidArgumentError(
              absl::StrCat("LightGBM tree missing ", k));
        }
        return it->second;
      };
      auto sf = get("split_feature");
      auto th = get("threshold");
      auto dt = get("decision_type");
      auto lc = get("left_child");
      auto rc = get("right_child");
      auto lv = get("leaf_value");
      if (!sf.ok()) return sf.status();
      if (!th.ok()) return th.status();
      if (!dt.ok()) return dt.status();
      if (!lc.ok()) return lc.status();
      if (!rc.ok()) return rc.status();
      if (!lv.ok()) return lv.status();
      if (!ParseInts(*sf, &t.feature) || !ParseDoubles(*th, &t.threshold) ||
          !ParseUInt8s(*dt, &t.decision) || !ParseInts(*lc, &t.left) ||
          !ParseInts(*rc, &t.right) || !ParseDoubles(*lv, &t.leaf)) {
        return absl::InvalidArgumentError("Failed to parse LightGBM tree arrays");
      }
      const size_t n_nodes = t.feature.size();
      if (n_nodes == 0 || t.threshold.size() != n_nodes ||
          t.decision.size() != n_nodes || t.left.size() != n_nodes ||
          t.right.size() != n_nodes) {
        return absl::InvalidArgumentError("LightGBM tree array size mismatch");
      }
      if (t.leaf.size() != static_cast<size_t>(n_leaves)) {
        return absl::InvalidArgumentError(
            "LightGBM tree leaf_value size does not match num_leaves");
      }
    }
    raw_trees.push_back(std::move(t));
    cur.clear();
    return absl::OkStatus();
  };

  size_t pos = 0;
  const size_t n = content.size();
  while (pos < n) {
    size_t eol = content.find('\n', pos);
    if (eol == absl::string_view::npos) eol = n;
    absl::string_view line = content.substr(pos, eol - pos);
    pos = (eol < n) ? eol + 1 : n;
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    if (!in_tree && line.starts_with("feature_names=")) {
      model.feature_names_.clear();
      for (absl::string_view fn :
           absl::StrSplit(line.substr(14), ' ', absl::SkipEmpty())) {
        model.feature_names_.emplace_back(fn);
      }
    } else if (line.starts_with("Tree=")) {
      if (auto st = flush(); !st.ok()) return st;
      in_tree = true;
      cur.clear();
    } else if (line.starts_with("end of trees")) {
      if (auto st = flush(); !st.ok()) return st;
      break;
    } else if (in_tree) {
      size_t eq = line.find('=');
      if (eq != absl::string_view::npos) {
        cur[std::string(line.substr(0, eq))] = line.substr(eq + 1);
      }
    }
  }
  if (auto st = flush(); !st.ok()) return st;
  if (model.feature_names_.empty()) {
    return absl::InvalidArgumentError("LightGBM model missing feature_names");
  }

  // Flatten all trees into contiguous arrays and precompute split flags.
  // Also validate feature indices, child bounds, int32 offset limits, and
  // acyclicity (DAG) so RawScore / RawScoresFlat cannot OOB-read or hang.
  constexpr size_t kMaxIndex =
      static_cast<size_t>(std::numeric_limits<int32_t>::max());
  size_t total_nodes = 0;
  size_t total_leaves = 0;
  const size_t num_features = model.feature_names_.size();
  for (size_t ti = 0; ti < raw_trees.size(); ++ti) {
    if (IsCanceled(cancel)) {
      return absl::CancelledError("LightGbmModel::Parse canceled");
    }
    const RawTree& rt = raw_trees[ti];
    if (rt.leaf.empty()) {
      return absl::InvalidArgumentError("LightGBM tree has no leaves");
    }
    if (rt.feature.size() > kMaxIndex - total_nodes ||
        rt.leaf.size() > kMaxIndex - total_leaves) {
      return absl::InvalidArgumentError(
          "LightGBM model exceeds maximum node/leaf count");
    }
    const int32_t n_nodes = static_cast<int32_t>(rt.feature.size());
    const int32_t n_leaves = static_cast<int32_t>(rt.leaf.size());
    for (int32_t i = 0; i < n_nodes; ++i) {
      const int32_t f = rt.feature[i];
      if (f < 0 || static_cast<size_t>(f) >= num_features) {
        return absl::InvalidArgumentError(absl::StrCat(
            "LightGBM split_feature out of range in tree ", ti, ": ", f));
      }
      for (int32_t child : {rt.left[i], rt.right[i]}) {
        if (child >= 0) {
          if (child >= n_nodes) {
            return absl::InvalidArgumentError(absl::StrCat(
                "LightGBM child node index out of range in tree ", ti, ": ",
                child));
          }
        } else {
          const int64_t leaf_idx = ~static_cast<int64_t>(child);
          if (leaf_idx < 0 || leaf_idx >= static_cast<int64_t>(n_leaves)) {
            return absl::InvalidArgumentError(absl::StrCat(
                "LightGBM leaf index out of range in tree ", ti, ": ",
                leaf_idx));
          }
        }
      }
    }
    if (n_nodes > 0) {
      // Iterative 3-color DFS from root (node 0) to verify no reachable cycle.
      std::vector<uint8_t> state(static_cast<size_t>(n_nodes), 0);
      std::vector<std::pair<int32_t, uint8_t>> stack;
      stack.reserve(static_cast<size_t>(n_nodes));
      state[0] = 1;
      stack.emplace_back(0, 0);
      while (!stack.empty()) {
        auto& [u, step] = stack.back();
        if (step == 2) {
          state[u] = 2;
          stack.pop_back();
          continue;
        }
        const int32_t child = (step == 0) ? rt.left[u] : rt.right[u];
        ++step;
        if (child >= 0) {
          if (state[child] == 1) {
            return absl::InvalidArgumentError(
                absl::StrCat("LightGBM tree ", ti, " contains a cycle"));
          }
          if (state[child] == 0) {
            state[child] = 1;
            stack.emplace_back(child, 0);
          }
        }
      }
    }
    total_nodes += rt.feature.size();
    total_leaves += rt.leaf.size();
  }
  model.tree_root_.resize(raw_trees.size());
  model.tree_node_off_.resize(raw_trees.size());
  model.tree_leaf_off_.resize(raw_trees.size());
  model.all_feature_.resize(total_nodes);
  model.all_feat_flag_.resize(total_nodes);
  model.all_threshold_.resize(total_nodes);
  model.all_flag_.resize(total_nodes);
  model.all_left_.resize(total_nodes);
  model.all_right_.resize(total_nodes);
  model.all_leaf_.resize(total_leaves);

  int32_t node_off = 0;
  int32_t leaf_off = 0;
  int32_t max_nodes = 0;
  int32_t max_leaves = 0;
  bool only_simple = true;
  for (size_t ti = 0; ti < raw_trees.size(); ++ti) {
    if (IsCanceled(cancel)) {
      return absl::CancelledError("LightGbmModel::Parse canceled");
    }
    const RawTree& rt = raw_trees[ti];
    const int32_t n_nodes = static_cast<int32_t>(rt.feature.size());
    const int32_t n_leaves = static_cast<int32_t>(rt.leaf.size());
    if (n_nodes > max_nodes) max_nodes = n_nodes;
    if (n_leaves > max_leaves) max_leaves = n_leaves;
    model.tree_node_off_[ti] = node_off;
    model.tree_leaf_off_[ti] = leaf_off;
    for (int32_t li = 0; li < n_leaves; ++li) {
      model.all_leaf_[leaf_off + li] = rt.leaf[li];
    }
    if (n_nodes == 0) {
      model.tree_root_[ti] = ~leaf_off;
    } else {
      model.tree_root_[ti] = node_off;
      for (int32_t i = 0; i < n_nodes; ++i) {
        const int32_t dst = node_off + i;
        const int32_t f_idx = rt.feature[i];
        model.all_feature_[dst] = f_idx;
        const double tv = rt.threshold[i];
        model.all_threshold_[dst] = tv;
        const uint8_t d = rt.decision[i];
        const uint8_t missing_type = (d >> 2) & 3;
        const bool default_left = (d & 2) != 0;
        uint8_t fl;
        if (std::isnan(tv)) {
          only_simple = false;
          fl = kFlagFallback;
        } else if (missing_type == 1) {
          only_simple = false;
          fl = default_left ? kFlagZeroL : kFlagZeroR;
        } else if (missing_type == 2) {
          fl = default_left ? kFlagNotGt : kFlagLe;
        } else {
          fl = (0.0 <= tv) ? kFlagNotGt : kFlagLe;
        }
        model.all_flag_[dst] = fl;
        model.all_feat_flag_[dst] = (fl == kFlagLe) ? f_idx : ~f_idx;
        const int32_t lc = rt.left[i];
        const int32_t rc = rt.right[i];
        model.all_left_[dst] = (lc >= 0) ? (node_off + lc) : ~(leaf_off + ~lc);
        model.all_right_[dst] = (rc >= 0) ? (node_off + rc) : ~(leaf_off + ~rc);
      }
    }
    node_off += n_nodes;
    leaf_off += n_leaves;
  }
  model.max_nodes_per_tree_ = max_nodes;
  model.max_leaves_per_tree_ = max_leaves;
  model.simple_only_ = only_simple;
  return model;
}

std::optional<LightGbmModel::PartialPlan> LightGbmModel::CompilePartialPlan(
    absl::Span<const uint8_t> mutable_features) const {
  if (!simple_only_ || max_nodes_per_tree_ > 127 ||
      max_leaves_per_tree_ > 128 || feature_names_.size() > kFeatMask) {
    return std::nullopt;
  }
  PartialPlan plan;
  const size_t n = all_feature_.size();
  plan.packed_feat.resize(n);
  for (size_t i = 0; i < n; ++i) {
    const int32_t f = all_feature_[i];
    const bool is_not_gt = (all_flag_[i] != kFlagLe);
    const bool is_mut =
        (f >= 0 && static_cast<size_t>(f) < mutable_features.size() &&
         mutable_features[static_cast<size_t>(f)] != 0);
    uint32_t p = static_cast<uint32_t>(f);
    if (is_mut) p |= kMutBit;
    if (is_not_gt) p |= kNotGtBit;
    plan.packed_feat[i] = p;
  }
  return plan;
}

double LightGbmModel::RawScore(absl::Span<const double> x) const {
  if (x.size() < feature_names_.size()) return 0.0;
  const double* xp = x.data();
  const int32_t* roots = tree_root_.data();
  const int32_t* feat = all_feature_.data();
  const double* thr = all_threshold_.data();
  const uint8_t* flg = all_flag_.data();
  const int32_t* lft = all_left_.data();
  const int32_t* rgt = all_right_.data();
  const double* leaves = all_leaf_.data();
  const size_t n_trees = tree_root_.size();
  double sum = 0.0;
  if (simple_only_) {
    for (size_t ti = 0; ti < n_trees; ++ti) {
      int32_t node = roots[ti];
      while (node >= 0) {
        const double v = xp[feat[node]];
        const double tv = thr[node];
        const bool go_left = (flg[node] == kFlagLe) ? (v <= tv) : !(v > tv);
        node = go_left ? lft[node] : rgt[node];
      }
      sum += leaves[~node];
    }
  } else {
    for (size_t ti = 0; ti < n_trees; ++ti) {
      int32_t node = roots[ti];
      while (node >= 0) {
        const double v = xp[feat[node]];
        const double tv = thr[node];
        bool go_left;
        switch (flg[node]) {
          case kFlagLe:
            go_left = (v <= tv);
            break;
          case kFlagNotGt:
            go_left = !(v > tv);
            break;
          case kFlagZeroL:
            go_left = (std::isnan(v) || std::fabs(v) <= kZeroThreshold)
                          ? true
                          : (v <= tv);
            break;
          case kFlagZeroR:
            go_left = (std::isnan(v) || std::fabs(v) <= kZeroThreshold)
                          ? false
                          : (v <= tv);
            break;
          default:
            go_left = ((std::isnan(v) ? 0.0 : v) <= tv);
            break;
        }
        node = go_left ? lft[node] : rgt[node];
      }
      sum += leaves[~node];
    }
  }
  return sum;
}

void LightGbmModel::RawScoresFlat(const double* xs_flat, size_t stride,
                                  size_t count, double* out) const {
  for (size_t c = 0; c < count; ++c) out[c] = 0.0;
  if (xs_flat == nullptr || stride < feature_names_.size()) return;
  const int32_t* roots = tree_root_.data();
  const int32_t* feat = all_feature_.data();
  const double* thr = all_threshold_.data();
  const uint8_t* flg = all_flag_.data();
  const int32_t* lft = all_left_.data();
  const int32_t* rgt = all_right_.data();
  const double* leaves = all_leaf_.data();
  const size_t n_trees = tree_root_.size();
  if (simple_only_) {
    const int32_t* ff_arr = all_feat_flag_.data();
    for (size_t ti = 0; ti < n_trees; ++ti) {
      const int32_t root = roots[ti];
      if (root < 0) {
        const double lv = leaves[~root];
        for (size_t c = 0; c < count; ++c) out[c] += lv;
      } else {
        for (size_t c = 0; c < count; ++c) {
          const double* xp = xs_flat + c * stride;
          int32_t node = root;
          while (node >= 0) {
            const int32_t ff = ff_arr[node];
            const double tv = thr[node];
            const bool go_left =
                (ff >= 0) ? (xp[ff] <= tv) : !(xp[~ff] > tv);
            node = go_left ? lft[node] : rgt[node];
          }
          out[c] += leaves[~node];
        }
      }
    }
  } else {
    for (size_t ti = 0; ti < n_trees; ++ti) {
      const int32_t root = roots[ti];
      if (root < 0) {
        const double lv = leaves[~root];
        for (size_t c = 0; c < count; ++c) out[c] += lv;
      } else {
        for (size_t c = 0; c < count; ++c) {
          const double* xp = xs_flat + c * stride;
          int32_t node = root;
          while (node >= 0) {
            const double v = xp[feat[node]];
            const double tv = thr[node];
            bool go_left;
            switch (flg[node]) {
              case kFlagLe:
                go_left = (v <= tv);
                break;
              case kFlagNotGt:
                go_left = !(v > tv);
                break;
              case kFlagZeroL:
                go_left = (std::isnan(v) || std::fabs(v) <= kZeroThreshold)
                              ? true
                              : (v <= tv);
                break;
              case kFlagZeroR:
                go_left = (std::isnan(v) || std::fabs(v) <= kZeroThreshold)
                              ? false
                              : (v <= tv);
                break;
              default:
                go_left = ((std::isnan(v) ? 0.0 : v) <= tv);
                break;
            }
            node = go_left ? lft[node] : rgt[node];
          }
          out[c] += leaves[~node];
        }
      }
    }
  }
}

void LightGbmModel::RawScoresAndRecordBatch(
    const double* xs_flat, size_t stride, const int* idxs, size_t count,
    const PartialPlan& plan, int8_t* const* resumes_out, double* out) const {
  for (size_t m = 0; m < count; ++m) out[idxs[m]] = 0.0;
  if (xs_flat == nullptr || stride < feature_names_.size() || !simple_only_ ||
      plan.packed_feat.size() != all_feature_.size()) {
    return;
  }
  const int32_t* roots = tree_root_.data();
  const int32_t* node_offs = tree_node_off_.data();
  const int32_t* leaf_offs = tree_leaf_off_.data();
  const uint32_t* packed = plan.packed_feat.data();
  const int32_t* ff_arr = all_feat_flag_.data();
  const double* thr = all_threshold_.data();
  const int32_t* lft = all_left_.data();
  const int32_t* rgt = all_right_.data();
  const double* leaves = all_leaf_.data();
  const size_t n_trees = tree_root_.size();
  for (size_t ti = 0; ti < n_trees; ++ti) {
    const int32_t root = roots[ti];
    const int32_t l_off = leaf_offs[ti];
    if (root < 0) {
      const int32_t leaf_idx = ~root;
      const double lv = leaves[leaf_idx];
      const int8_t encoded = static_cast<int8_t>(~(leaf_idx - l_off));
      for (size_t m = 0; m < count; ++m) {
        const int c = idxs[m];
        out[c] += lv;
        resumes_out[c][ti] = encoded;
      }
    } else {
      const int32_t n_off = node_offs[ti];
      for (size_t m = 0; m < count; ++m) {
        const int c = idxs[m];
        const double* xp = xs_flat + static_cast<size_t>(c) * stride;
        int32_t node = root;
        int32_t first_mut = -1;
        while (node >= 0) {
          const uint32_t p = packed[node];
          const double tv = thr[node];
          const uint32_t f_idx = p & kFeatMask;
          const bool go_left = ((p & kNotGtBit) == 0u) ? (xp[f_idx] <= tv)
                                                       : !(xp[f_idx] > tv);
          const int32_t next_node = go_left ? lft[node] : rgt[node];
          if ((p & kMutBit) != 0u) {
            first_mut = node - n_off;
            node = next_node;
            break;
          }
          node = next_node;
        }
        while (node >= 0) {
          const int32_t ff = ff_arr[node];
          const double tv = thr[node];
          const bool go_left = (ff >= 0) ? (xp[ff] <= tv) : !(xp[~ff] > tv);
          node = go_left ? lft[node] : rgt[node];
        }
        const int32_t leaf_idx = ~node;
        out[c] += leaves[leaf_idx];
        resumes_out[c][ti] = (first_mut >= 0)
                                 ? static_cast<int8_t>(first_mut)
                                 : static_cast<int8_t>(~(leaf_idx - l_off));
      }
    }
  }
}

void LightGbmModel::RawScoresFromResumeBatch(
    const double* xs_flat, size_t stride, const int* idxs, size_t count,
    const int8_t* const* resumes, double* out) const {
  for (size_t m = 0; m < count; ++m) out[idxs[m]] = 0.0;
  if (xs_flat == nullptr || stride < feature_names_.size() || !simple_only_) {
    return;
  }
  const int32_t* node_offs = tree_node_off_.data();
  const int32_t* leaf_offs = tree_leaf_off_.data();
  const int32_t* ff_arr = all_feat_flag_.data();
  const double* thr = all_threshold_.data();
  const int32_t* lft = all_left_.data();
  const int32_t* rgt = all_right_.data();
  const double* leaves = all_leaf_.data();
  const size_t n_trees = tree_root_.size();
  for (size_t ti = 0; ti < n_trees; ++ti) {
    const int32_t n_off = node_offs[ti];
    const int32_t l_off = leaf_offs[ti];
    for (size_t m = 0; m < count; ++m) {
      const int c = idxs[m];
      const int32_t r = static_cast<int32_t>(resumes[c][ti]);
      if (r < 0) {
        out[c] += leaves[l_off + ~r];
      } else {
        const double* xp = xs_flat + static_cast<size_t>(c) * stride;
        int32_t node = n_off + r;
        while (node >= 0) {
          const int32_t ff = ff_arr[node];
          const double tv = thr[node];
          const bool go_left = (ff >= 0) ? (xp[ff] <= tv) : !(xp[~ff] > tv);
          node = go_left ? lft[node] : rgt[node];
        }
        out[c] += leaves[~node];
      }
    }
  }
}

void LightGbmModel::RawScoresBatch(const double* xs_flat, size_t stride,
                                   const int* idxs, size_t count,
                                   double* out) const {
  for (size_t m = 0; m < count; ++m) out[idxs[m]] = 0.0;
  if (xs_flat == nullptr || stride < feature_names_.size()) return;
  const int32_t* roots = tree_root_.data();
  const double* thr = all_threshold_.data();
  const int32_t* lft = all_left_.data();
  const int32_t* rgt = all_right_.data();
  const double* leaves = all_leaf_.data();
  const size_t n_trees = tree_root_.size();
  if (simple_only_) {
    const int32_t* ff_arr = all_feat_flag_.data();
    for (size_t ti = 0; ti < n_trees; ++ti) {
      const int32_t root = roots[ti];
      if (root < 0) {
        const double lv = leaves[~root];
        for (size_t m = 0; m < count; ++m) out[idxs[m]] += lv;
      } else {
        for (size_t m = 0; m < count; ++m) {
          const int c = idxs[m];
          const double* xp = xs_flat + static_cast<size_t>(c) * stride;
          int32_t node = root;
          while (node >= 0) {
            const int32_t ff = ff_arr[node];
            const double tv = thr[node];
            const bool go_left = (ff >= 0) ? (xp[ff] <= tv) : !(xp[~ff] > tv);
            node = go_left ? lft[node] : rgt[node];
          }
          out[c] += leaves[~node];
        }
      }
    }
  } else {
    const int32_t* feat = all_feature_.data();
    const uint8_t* flg = all_flag_.data();
    for (size_t ti = 0; ti < n_trees; ++ti) {
      const int32_t root = roots[ti];
      if (root < 0) {
        const double lv = leaves[~root];
        for (size_t m = 0; m < count; ++m) out[idxs[m]] += lv;
      } else {
        for (size_t m = 0; m < count; ++m) {
          const int c = idxs[m];
          const double* xp = xs_flat + static_cast<size_t>(c) * stride;
          int32_t node = root;
          while (node >= 0) {
            const double v = xp[feat[node]];
            const double tv = thr[node];
            bool go_left;
            switch (flg[node]) {
              case kFlagLe:
                go_left = (v <= tv);
                break;
              case kFlagNotGt:
                go_left = !(v > tv);
                break;
              case kFlagZeroL:
                go_left = (std::isnan(v) || std::fabs(v) <= kZeroThreshold)
                              ? true
                              : (v <= tv);
                break;
              case kFlagZeroR:
                go_left = (std::isnan(v) || std::fabs(v) <= kZeroThreshold)
                              ? false
                              : (v <= tv);
                break;
              default:
                go_left = ((std::isnan(v) ? 0.0 : v) <= tv);
                break;
            }
            node = go_left ? lft[node] : rgt[node];
          }
          out[c] += leaves[~node];
        }
      }
    }
  }
}

}  // namespace mozc::jasmine
