#ifndef MOZC_CONVERTER_JASMINE_JASMINE_RERANKER_H_
#define MOZC_CONVERTER_JASMINE_JASMINE_RERANKER_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "converter/jasmine/jasmine_tables.h"
#include "converter/jasmine/lightgbm_model.h"

namespace mozc::jasmine {

// Thread-local or caller-owned session cache for JasmineReranker:
// - Left-context segmentation cache
// - Per-position / per-candidate 3-tier raw feature cache (Left / Near / Far)
//   with access-order LRU eviction and per-candidate L1/L2 LightGBM resume
// - 384KB direct-mapped W2V dot-product cache (0-ULP bit-exact)
// - Reusable backward Viterbi DP scratch buffers
class RerankerSessionCache {
 public:
  struct Stats {
    uint64_t cand_total = 0;
    uint64_t l1_hits = 0;
    uint64_t l2_hits = 0;
    uint64_t full_evals = 0;
    uint64_t left_hits = 0;
    uint64_t part_a_hits = 0;
    uint64_t cwn_hits = 0;
    uint64_t cwn_dec_hits = 0;
    uint64_t rctx_hits = 0;
    uint64_t lr_pool_hits = 0;
    uint64_t lr_dist_hits = 0;
  };

  RerankerSessionCache();
  ~RerankerSessionCache();
  RerankerSessionCache(RerankerSessionCache&&) noexcept;
  RerankerSessionCache& operator=(RerankerSessionCache&&) noexcept;
  RerankerSessionCache(const RerankerSessionCache&) = delete;
  RerankerSessionCache& operator=(const RerankerSessionCache&) = delete;

  void set_decision_cache_enabled(bool enabled);
  bool decision_cache_enabled() const;

  void ClearDecisionCache();
  void ClearAll();

  const Stats& stats() const;
  void ResetStats();
  size_t total_cand_entries() const;

 private:
  friend class JasmineReranker;
  struct Impl;
  Impl& EnsureImpl();
  std::unique_ptr<Impl> impl_;
};

// Backwards-compatible alias for existing callers (e.g., jasmine_parity_main).
using LeftContextCache = RerankerSessionCache;

// Pure C++ port of JasmineConversionDraftConverter.kt (Pack v2 + dynamic
// fine-grained feature plan + fast CSR backward Viterbi + 3-tier per-candidate
// cache + L1/L2 LightGBM resume + left-to-right greedy GBDT reranker).
class JasmineReranker {
 public:
  static constexpr int kMaxCandidates = 20;
  static constexpr int kMaxContext = 32;
  static constexpr int kSegMaxLen = 16;
  static constexpr int kCwordSegMaxLen = 32;
  static constexpr int kRightAlternatives = 5;
  static constexpr double kTau = 0.0;
  static constexpr int kMaxTotalCandEntries = 1024;

  struct Word {
    int32_t start = 0;        // Start position in lattice coordinate space.
    int32_t len = 0;          // Span length in lattice coordinate space.
    int32_t read_cp_len = 0;  // Reading code-point length (0 => use `len`).
    std::string surface;
    int32_t lid = 0;
    int32_t rid = 0;
    int32_t cost = 0;
  };

  struct NBestPath {
    std::vector<int32_t> word_indices;
    double margin = 0.0;
    int64_t la_gap = 0;
  };

  struct ScoredCandidate {
    int32_t word_index = -1;
    double score = 0.0;
    double margin = 0.0;
    int64_t la_gap = 0;
  };

  struct DecisionPoint {
    int32_t start_pos = 0;
    int32_t chosen_word_index = -1;
    std::vector<ScoredCandidate> candidates;
  };

  struct ConversionResult {
    std::vector<NBestPath> paths;
    std::vector<DecisionPoint> decisions;
  };

  using ConnectionCostFn = std::function<int32_t(int32_t, int32_t)>;
  // Optional trace callback invoked per decision point with flattened feature
  // matrix (`n_cands * n_features`) and raw LightGBM scores (`n_cands`).
  using TraceFn = std::function<void(size_t step, absl::Span<const double> x_flat,
                                     size_t n_cands,
                                     absl::Span<const double> scores)>;

  static absl::StatusOr<JasmineReranker> Create(const JasmineTables* tables,
                                                const LightGbmModel* model);

  // Runs fast backward Viterbi + left-to-right GBDT reranking and optionally
  // returns zero-extra-inference 1-edit N-best paths and per-decision scores.
  ConversionResult ConvertDetailed(
      absl::string_view left, int32_t reading_span_len,
      absl::Span<const Word> words, const ConnectionCostFn& connection,
      size_t n_best, bool collect_decisions,
      RerankerSessionCache* cache = nullptr,
      const TraceFn& trace = nullptr) const;

  // Returns up to `n_best` unique-surface full-sentence paths using
  // zero-extra-inference 1-edit expansion over scored decision candidates.
  // Rank 1 matches ConvertPath() identically.
  std::vector<NBestPath> ConvertNBest(
      absl::string_view left, int32_t reading_span_len,
      absl::Span<const Word> words, const ConnectionCostFn& connection,
      size_t n_best, RerankerSessionCache* cache = nullptr,
      const TraceFn& trace = nullptr) const;

  // Runs fast backward Viterbi + left-to-right GBDT reranking.
  // Returns indices into `words` forming the chosen path from 0 to
  // `reading_span_len`, or std::nullopt if no path reaches the end.
  std::optional<std::vector<int32_t>> ConvertPath(
      absl::string_view left, int32_t reading_span_len,
      absl::Span<const Word> words, const ConnectionCostFn& connection,
      RerankerSessionCache* cache = nullptr,
      const TraceFn& trace = nullptr) const;

  std::optional<std::string> ConvertToString(
      absl::string_view left, int32_t reading_span_len,
      absl::Span<const Word> words, const ConnectionCostFn& connection,
      RerankerSessionCache* cache = nullptr) const;

  std::vector<std::string> Segment(absl::string_view text) const;
  std::vector<std::string> SegmentCwords(absl::string_view text) const;

  static bool IsContent(absl::string_view w);
  static bool IsContentCword(absl::string_view w);

  size_t num_features() const { return n_features_; }
  bool has_partial_plan() const { return partial_plan_.has_value(); }

 private:
  friend class RerankerSessionCache;
  struct Cand {
    int32_t word = 0;
    int64_t la = 0;
    std::string surface;
    int32_t start = 0;
    int32_t len = 0;       // Lattice span length.
    int32_t read_len = 0;  // Reading code-point length for features.
    int32_t cost = 0;
    std::string n1;
    std::string n2;
    int32_t n1_idx = -1;
    int32_t n2_idx = -1;
    std::vector<std::string> rest;
    std::vector<std::pair<std::string, std::string>> alts;
    std::vector<int32_t> alt_first_idxs;
    std::vector<int32_t> alt_second_idxs;
  };

  struct CallMemo;
  struct CharLpContext;
  struct CandEntry;
  struct CwnTailInfo;
  struct DpResult;

  JasmineReranker(const JasmineTables* tables, const LightGbmModel* model)
      : tables_(tables), model_(model) {}

  void SegmentLeftCached(absl::string_view left, RerankerSessionCache* cache,
                         std::vector<std::string>* left_words,
                         std::vector<std::string>* left_cwords) const;

  DpResult ComputeBackwardViterbi(int32_t n, absl::Span<const Word> words,
                                  const ConnectionCostFn& connection,
                                  RerankerSessionCache* cache) const;

  void AssembleFeatures(absl::Span<CandEntry* const> entries,
                        absl::Span<const Cand> cands, size_t d0,
                        bool lrctx_empty, std::vector<double>* out_flat) const;

  void EvalLgbmPerCandidate(absl::Span<CandEntry* const> entries,
                            const double* xs_flat, double* score_buf,
                            bool use_cache, RerankerSessionCache* cache) const;

  void ComputeRawSubsets(
      absl::Span<CandEntry* const> entries, CallMemo* memo,
      absl::Span<const std::string> ctx_all, const std::string* prev,
      int32_t prev_idx, absl::Span<const Cand> cands, int32_t d0_len,
      const std::string& d0_n1, bool region_start,
      absl::Span<const std::string> left_words,
      absl::Span<const std::string> left_cwords, absl::string_view left_text,
      absl::Span<const std::string> prefix_words,
      absl::Span<const int> left_miss_idxs,
      absl::Span<const int> part_a_miss_idxs,
      absl::Span<const int> cbnd_miss_idxs,
      absl::Span<const int> cwn_full_miss_idxs,
      absl::Span<const int> cwn_decay_miss_idxs,
      absl::Span<const int> rctx_miss_idxs,
      absl::Span<const int> lr_pool_miss_idxs,
      absl::Span<const int> lr_dist_miss_idxs,
      const std::vector<CwnTailInfo>* cwn_tails, bool cwn_any_near,
      const std::vector<std::vector<std::string>>* cur_rctxs,
      absl::Span<const std::string> cur_lrctx,
      absl::Span<const std::string> cur_lr_words,
      absl::Span<const double> cur_lr_w, RerankerSessionCache* cache) const;

  void WriteRaw(absl::Span<CandEntry* const> entries, absl::Span<const int> idxs,
                absl::string_view raw_name, absl::Span<const double> vals) const;
  int FindRawSlot(absl::string_view raw_name) const;

  const JasmineTables* tables_ = nullptr;
  const LightGbmModel* model_ = nullptr;
  uint64_t instance_id_ = 0;
  size_t n_features_ = 0;
  size_t n_raw_slots_ = 0;
  absl::flat_hash_map<std::string, int> col_slot_;
  absl::flat_hash_map<std::string, int> raw_slot_;

  std::vector<int> direct_raw_src_;
  std::vector<int> direct_feat_dst_;
  std::vector<int> diff_raw_src_;
  std::vector<int> diff_feat_dst_;

  std::vector<int> part_a_cols_;
  std::vector<int> part_b_cols_;
  std::optional<LightGbmModel::PartialPlan> partial_plan_;

  // Direct/special feature slots (-1 if unused).
  int slot_la_gap_ = -1;
  int slot_same_span_ = -1;
  int slot_n_cands_ = -1;
  int slot_lag_la_no_wcost_ = -1;
  int slot_lr_d_pmi_max_zero_ = -1;
  int raw_slot_lr_pmi_max_ = -1;

  bool need_local_ = false;
  bool need_cooc_ = false;
  bool need_lnear_ = false;
  bool need_right_ = false;
  bool need_vec_w2v_ = false;
  bool need_vec_w2v_left_ = false;
  bool need_vec_w2v_right_ = false;
  bool need_vec_w2v_prev_ = false;
  bool need_vec_w2v_next_ = false;
  bool need_ngram_ = false;
  bool need_cngram_ = false;
  bool need_rfar_ = false;
  bool need_ralt_ = false;
  bool need_ralt_lp_ = false;
  bool need_ralt_clp_ = false;
  bool need_ralt_pmi_ = false;
  bool need_ralt_cos_ = false;
  bool need_lag_ = false;
  bool need_lr_n_ = false;
  bool need_lr_pmi_ = false;
  bool need_lr_cos_ = false;
  bool need_cbnd_ = false;
  bool need_mit_cand_end_ = false;
  bool need_mit_pmi_ = false;
  bool need_mit_cooc_ = false;
  bool need_mit_lnear_ = false;
  bool need_mit_right_ = false;
  bool need_mit_rfar_ = false;
  bool need_mit_ng_ = false;
  bool need_mit_ralt_sppmi_ = false;
  bool need_mit_ralt_clp_ = false;
  bool need_mit_ralt_wlp_ = false;
  bool need_mit_ng_safe_c_ = false;
  bool need_mit_ng_safe_n1_ = false;
  bool need_mit_ng_safe_n2_ = false;
  bool need_mit_cng_ = false;
  bool need_mit_lrp_ = false;
  bool need_mit_cb_ = false;
  bool need_mit_w2v_ = false;
  bool need_mit_w2v_ralt_ = false;
  bool need_mit_w2v_dist_mean_ = false;
  bool need_mit_w2v_dist_decay_ = false;
  bool need_mit_w2v_dist_ = false;
  bool need_mit_w2v_near_ = false;
  bool need_cwn_ = false;
  bool need_cwn_lr_decay_ = false;
  bool need_cwn_ralt_lp_ = false;
  bool need_cwn_ralt_sppmi_ = false;
  bool need_cwn_r2_ = false;
  bool need_ctype_ = false;
  bool need_w2v_out_ = false;
  bool need_w2v_io_ = false;
  bool need_w2v_id_ = false;
  bool need_w2v2_pool_ = false;
  bool need_w2v2_dist_ = false;
};

}  // namespace mozc::jasmine

#endif  // MOZC_CONVERTER_JASMINE_JASMINE_RERANKER_H_
