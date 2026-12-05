#include "converter/jasmine/jasmine_reranker.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"

namespace mozc::jasmine {
namespace {

constexpr int kCharN = 4;
constexpr uint32_t kBosChar = 0x02;
constexpr uint32_t kEosChar = 0x03;
const double kBackoff = std::log(0.4);
const double kFloor = std::log(1e-10);
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

constexpr int kScriptNone = 0;
constexpr int kScriptKanji = 1;
constexpr int kScriptHira = 2;
constexpr int kScriptKata = 3;
constexpr int kScriptLatin = 4;
constexpr int kScriptDigit = 5;
constexpr int kScriptSym = 6;

constexpr int32_t kDpPosIdLimit = 8192;
constexpr size_t kMaxDecisionCacheEntries = 128;
constexpr size_t kMaxCandsPerPos = 64;
constexpr size_t kDotCacheSize = 32768;
constexpr uint32_t kDotCacheMask = static_cast<uint32_t>(kDotCacheSize - 1);
constexpr int kDotTagInIn = 0;
constexpr int kDotTagInOut = 1;
constexpr int kDotTagInRawOutRaw = 2;
constexpr int kDotTagOutOut = 3;
constexpr int32_t kUninitId = -2;

inline uint32_t MixHash64(uint64_t k) {
  const uint64_t h = (k ^ (k >> 32)) * 0x9E3779B97F4A7C15ULL;
  return static_cast<uint32_t>(h ^ (h >> 32));
}

inline bool SameDoubleVal(double a, double b) {
  return a == b || (std::isnan(a) && std::isnan(b));
}

inline bool EqualIntPrefix(const int32_t* a, const int32_t* b, int len) {
  for (int i = 0; i < len; ++i) {
    if (a[i] != b[i]) return false;
  }
  return true;
}

inline bool IsAsciiLatin(uint32_t cp) {
  return (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z');
}

inline uint32_t NumClassCp(uint32_t cp) {
  if ((cp >= '0' && cp <= '9') || (cp >= 0xFF10 && cp <= 0xFF19)) {
    return '0';
  }
  return cp;
}

inline uint32_t DecodeNextCp(absl::string_view s, size_t* i) {
  const uint8_t c0 = static_cast<uint8_t>(s[*i]);
  if (c0 < 0x80) {
    ++(*i);
    return c0;
  }
  if ((c0 & 0xE0) == 0xC0 && *i + 1 < s.size()) {
    const uint32_t cp =
        ((c0 & 0x1Fu) << 6) | (static_cast<uint8_t>(s[*i + 1]) & 0x3Fu);
    *i += 2;
    return cp;
  }
  if ((c0 & 0xF0) == 0xE0 && *i + 2 < s.size()) {
    const uint32_t cp = ((c0 & 0x0Fu) << 12) |
                        ((static_cast<uint8_t>(s[*i + 1]) & 0x3Fu) << 6) |
                        (static_cast<uint8_t>(s[*i + 2]) & 0x3Fu);
    *i += 3;
    return cp;
  }
  if ((c0 & 0xF8) == 0xF0 && *i + 3 < s.size()) {
    const uint32_t cp = ((c0 & 0x07u) << 18) |
                        ((static_cast<uint8_t>(s[*i + 1]) & 0x3Fu) << 12) |
                        ((static_cast<uint8_t>(s[*i + 2]) & 0x3Fu) << 6) |
                        (static_cast<uint8_t>(s[*i + 3]) & 0x3Fu);
    *i += 4;
    return cp;
  }
  ++(*i);
  return 0xFFFDu;
}

// Decodes the code point ending immediately before byte index `*end` and
// decrements `*end` to the start byte of that code point.
inline uint32_t DecodePrevCp(absl::string_view s, size_t* end) {
  size_t p = *end;
  if (p == 0) return 0;
  --p;
  while (p > 0 && (static_cast<uint8_t>(s[p]) & 0xC0u) == 0x80u) {
    --p;
  }
  size_t tmp = p;
  const uint32_t cp = DecodeNextCp(s, &tmp);
  *end = p;
  return cp;
}

inline int32_t LastCodePointRaw(absl::string_view left_text,
                                absl::Span<const std::string> prefix_words) {
  for (size_t i = prefix_words.size(); i > 0; --i) {
    if (!prefix_words[i - 1].empty()) {
      return static_cast<int32_t>(LastCodePoint(prefix_words[i - 1]));
    }
  }
  if (!left_text.empty()) {
    return static_cast<int32_t>(LastCodePoint(left_text));
  }
  return -1;
}

inline uint32_t LastCodePointNumClass(
    absl::string_view left_text, absl::Span<const std::string> prefix_words) {
  const int32_t cp = LastCodePointRaw(left_text, prefix_words);
  return (cp >= 0) ? NumClassCp(static_cast<uint32_t>(cp)) : kBosChar;
}

inline int RuneScript(uint32_t r) {
  if ((r >= 0x4E00 && r <= 0x9FFF) || (r >= 0x3400 && r <= 0x4DBF) ||
      (r >= 0xF900 && r <= 0xFAFF) || r == 0x3005 /*々*/ ||
      r == 0x3006 /*〆*/ || r == 0x3007 /*〇*/) {
    return kScriptKanji;
  }
  if (r >= 0x3040 && r <= 0x309F) return kScriptHira;
  if ((r >= 0x30A0 && r <= 0x30FF && r != 0x30FB /*・*/) ||
      (r >= 0xFF66 && r <= 0xFF9F)) {
    return kScriptKata;
  }
  if ((r >= 'A' && r <= 'Z') || (r >= 'a' && r <= 'z') ||
      (r >= 0xFF21 && r <= 0xFF3A) || (r >= 0xFF41 && r <= 0xFF5A)) {
    return kScriptLatin;
  }
  if ((r >= '0' && r <= '9') || (r >= 0xFF10 && r <= 0xFF19)) {
    return kScriptDigit;
  }
  return kScriptSym;
}

void CharKindBasic(absl::string_view s, double* kanji, double* kata,
                   double* hira) {
  *kanji = 0.0;
  *kata = 1.0;
  *hira = 1.0;
  for (size_t i = 0; i < s.size();) {
    const uint32_t cp = DecodeNextCp(s, &i);
    if (cp >= 0x4E00 && cp <= 0x9FFF) *kanji = 1.0;
    if (!(cp >= 0x30A0 && cp <= 0x30FF)) *kata = 0.0;
    if (!(cp >= 0x3040 && cp <= 0x309F)) *hira = 0.0;
  }
}

inline double Nz(double v) { return std::isnan(v) ? 0.0 : v; }

double NanMax(absl::Span<const double> xs) {
  double m = kNaN;
  for (double x : xs) {
    if (!std::isnan(x) && (std::isnan(m) || x > m)) m = x;
  }
  return m;
}

double MeanOf(absl::Span<const double> xs) {
  if (xs.empty()) return kNaN;
  double s = 0.0;
  for (double x : xs) s += x;
  return s / static_cast<double>(xs.size());
}

inline float DotF32(const float* a, const float* b, size_t n) {
  float s = 0.0f;
  for (size_t i = 0; i < n; ++i) s += a[i] * b[i];
  return s;
}

inline float DotF32(absl::Span<const float> a, absl::Span<const float> b) {
  return DotF32(a.data(), b.data(), a.size());
}

std::vector<float> MeanUnit1(absl::Span<const float> v1) {
  std::vector<float> m(v1.begin(), v1.end());
  float s = 0.0f;
  for (float v : m) s += v * v;
  const float d =
      std::max(static_cast<float>(std::sqrt(static_cast<double>(s))), 1e-8f);
  for (float& v : m) v = v / d;
  return m;
}

std::vector<float> MeanUnit2(absl::Span<const float> v1,
                             absl::Span<const float> v2) {
  const size_t n = v1.size();
  std::vector<float> m(n);
  for (size_t i = 0; i < n; ++i) m[i] = (v1[i] + v2[i]) / 2.0f;
  float s = 0.0f;
  for (float v : m) s += v * v;
  const float d =
      std::max(static_cast<float>(std::sqrt(static_cast<double>(s))), 1e-8f);
  for (float& v : m) v = v / d;
  return m;
}

std::vector<float> MeanRaw2(absl::Span<const float> v1,
                            absl::Span<const float> v2, size_t dim) {
  std::vector<float> m(dim);
  constexpr float kInv = 1.0f / 2.0f;
  for (size_t i = 0; i < dim; ++i) m[i] = (v1[i] + v2[i]) * kInv;
  return m;
}

bool MeanUnitInto(absl::Span<const absl::Span<const float>> rows,
                  std::vector<float>* out) {
  if (rows.empty()) return false;
  const size_t dim = rows[0].size();
  out->assign(dim, 0.0f);
  float* m = out->data();
  for (const auto& r : rows) {
    const float* rp = r.data();
    for (size_t i = 0; i < dim; ++i) m[i] += rp[i];
  }
  const float inv = static_cast<float>(rows.size());
  for (size_t i = 0; i < dim; ++i) m[i] = m[i] / inv;
  float s = 0.0f;
  for (size_t i = 0; i < dim; ++i) s += m[i] * m[i];
  const float d =
      std::max(static_cast<float>(std::sqrt(static_cast<double>(s))), 1e-8f);
  for (size_t i = 0; i < dim; ++i) m[i] = m[i] / d;
  return true;
}

bool DecayUnitInto(absl::Span<const absl::Span<const float>> rows,
                   absl::Span<const float> ws, size_t dim,
                   std::vector<float>* out) {
  if (rows.empty()) return false;
  out->assign(dim, 0.0f);
  float* m = out->data();
  for (size_t idx = 0; idx < rows.size(); ++idx) {
    const float wt = ws[idx];
    const float* rp = rows[idx].data();
    for (size_t i = 0; i < dim; ++i) m[i] += wt * rp[i];
  }
  float s = 0.0f;
  for (size_t i = 0; i < dim; ++i) s += m[i] * m[i];
  const float d =
      std::max(static_cast<float>(std::sqrt(static_cast<double>(s))), 1e-8f);
  for (size_t i = 0; i < dim; ++i) m[i] = m[i] / d;
  return true;
}

bool MeanRawInto(absl::Span<const absl::Span<const float>> rows, size_t dim,
                 std::vector<float>* out) {
  if (rows.empty()) return false;
  if (rows.size() == 1) {
    out->assign(rows[0].begin(), rows[0].end());
    return true;
  }
  out->assign(dim, 0.0f);
  float* m = out->data();
  for (const auto& r : rows) {
    const float* rp = r.data();
    for (size_t i = 0; i < dim; ++i) m[i] += rp[i];
  }
  const float inv = 1.0f / static_cast<float>(rows.size());
  for (size_t i = 0; i < dim; ++i) m[i] *= inv;
  return true;
}

bool DecayRawInto(absl::Span<const absl::Span<const float>> rows,
                  absl::Span<const float> ws, size_t dim,
                  std::vector<float>* out) {
  if (rows.empty()) return false;
  out->assign(dim, 0.0f);
  float* m = out->data();
  float wsum = 0.0f;
  for (size_t idx = 0; idx < rows.size(); ++idx) {
    const float wt = ws[idx];
    wsum += wt;
    const float* rp = rows[idx].data();
    for (size_t i = 0; i < dim; ++i) m[i] += wt * rp[i];
  }
  if (!(wsum > 0.0f)) return false;
  const float inv = 1.0f / wsum;
  for (size_t i = 0; i < dim; ++i) m[i] *= inv;
  return true;
}

// Returns true for far-context (Part B) features that may vary on an L2 cache
// hit while Part A (Left + Near + cwnR12) stays invariant.
bool IsPartBFeature(absl::string_view name) {
  if (absl::StartsWith(name, "rfar.")) return true;
  if (name == "cwn.lr_dir_sppmi_decay" || name == "cwn.d_lr_dir_sppmi_decay") {
    return true;
  }
  if (absl::StartsWith(name, "lr.")) {
    return !absl::EndsWith(name, "_near");
  }
  if (absl::StrContains(name, ".rcos_") ||
      absl::StrContains(name, ".d_rcos_") ||
      absl::StrContains(name, ".rdot_") ||
      absl::StrContains(name, ".d_rdot_")) {
    return true;
  }
  return false;
}

// ---- Feature column sets ----

const absl::flat_hash_set<std::string>& CoocBaseCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "cooc.pmi_max",     "cooc.pmi_mean",   "cooc.pmi_max_n2",
      "cooc.n_pairs",     "cooc.log_n_max",  "cooc.d_pmi_max",
      "cooc.d_pmi_mean",  "cooc.d_pmi_max_n2", "cooc.d_n_pairs",
      "cooc.d_log_n_max",
  };
  return *s;
}
const absl::flat_hash_set<std::string>& LnearBaseCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "lnear.pmi_max", "lnear.n_pairs", "lnear.d_pmi_max", "lnear.d_n_pairs",
  };
  return *s;
}
const absl::flat_hash_set<std::string>& RightBaseCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "right.pmi_max", "right.n_pairs", "right.d_pmi_max", "right.d_n_pairs",
  };
  return *s;
}
const absl::flat_hash_set<std::string>& NgramBaseCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "ngram.lp_c",       "ngram.lp_n1",       "ngram.lp_n2",
      "ngram.lp_mean",    "ngram.d_lp_mean",   "ngram.lp_c_minus_d0",
      "ngram.d_lp_n1",    "ngram.d_lp_n2",     "ngram.log_tri_c",
      "ngram.log_tri_n1", "ngram.log_tri_n2",  "ngram.d_log_tri_c",
      "ngram.d_log_tri_n1", "ngram.d_log_tri_n2", "ngram.n_terms",
  };
  return *s;
}
const absl::flat_hash_set<std::string>& CngramBaseCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "cngram.lp_first",       "cngram.lp_word_mean",
      "cngram.lp_next_first",  "cngram.lp_next_mean",
      "cngram.lp_window_mean", "cngram.lp_window_sum",
      "cngram.d_lp_first",     "cngram.d_lp_word_mean",
      "cngram.d_lp_next_first", "cngram.d_lp_next_mean",
      "cngram.d_lp_window_mean", "cngram.d_lp_window_sum",
  };
  return *s;
}
const absl::flat_hash_set<std::string>& RfarBaseCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "rfar.pmi_max",     "rfar.pmi_mean",   "rfar.pmi_max_n2",
      "rfar.n_pairs",     "rfar.log_n_max",  "rfar.n_words",
      "rfar.d_pmi_max",   "rfar.d_pmi_mean", "rfar.d_pmi_max_n2",
      "rfar.d_n_pairs",   "rfar.d_log_n_max",
  };
  return *s;
}
const absl::flat_hash_set<std::string>& LrPmiCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "lr.pmi_max",      "lr.d_pmi_max",      "lr.d_pmi_max_zero",
      "lr.pmi_2nd",      "lr.d_pmi_2nd",      "lr.pmi_pos_2nd",
      "lr.d_pmi_pos_2nd", "lr.pmi_top2_sum",  "lr.d_pmi_top2_sum",
      "lr.pmi_pos_sum",  "lr.d_pmi_pos_sum",
  };
  return *s;
}
const absl::flat_hash_set<std::string>& LrCosBaseCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "lr.cos_max",     "lr.d_cos_max",     "lr.cos_2nd",     "lr.d_cos_2nd",
      "lr.cos_top2_sum", "lr.d_cos_top2_sum", "lr.cos_pos_sum",
      "lr.d_cos_pos_sum",
  };
  return *s;
}
const absl::flat_hash_set<std::string>& CbndBaseCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "cbnd.left_lp",       "cbnd.d_left_lp",       "cbnd.left_rev_lp",
      "cbnd.d_left_rev_lp", "cbnd.left_pmi",        "cbnd.d_left_pmi",
      "cbnd.left_pmi_zero", "cbnd.d_left_pmi_zero", "cbnd.right_lp",
      "cbnd.d_right_lp",    "cbnd.right_rev_lp",    "cbnd.d_right_rev_lp",
      "cbnd.right_pmi",     "cbnd.d_right_pmi",     "cbnd.right_pmi_zero",
      "cbnd.d_right_pmi_zero", "cbnd.both_lp_sum",  "cbnd.d_both_lp_sum",
      "cbnd.both_pmi_sum",  "cbnd.d_both_pmi_sum",
  };
  return *s;
}
const absl::flat_hash_set<std::string>& MitPmiCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "cooc.sppmi_max",       "cooc.d_sppmi_max",     "cooc.sppmi_mean",
      "cooc.d_sppmi_mean",    "cooc.sppmi_decay_sum", "cooc.d_sppmi_decay_sum",
      "lnear.sppmi_max",      "lnear.d_sppmi_max",    "right.sppmi_max",
      "right.d_sppmi_max",    "rfar.sppmi_max",       "rfar.d_sppmi_max",
      "rfar.sppmi_mean",      "rfar.d_sppmi_mean",    "rfar.sppmi_decay_sum",
      "rfar.d_sppmi_decay_sum",
  };
  return *s;
}
const absl::flat_hash_set<std::string>& MitNgCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "ralt.sppmi_max",       "ralt.d_sppmi_max",    "ralt.sppmi_gain",
      "ralt.clp_max_full",    "ralt.d_clp_max_full", "ralt.clp_gain_z",
      "ralt.wlp_max",         "ralt.d_wlp_max",      "ralt.lp_max_eos",
      "ralt.d_lp_max_eos",    "ralt.lp_gain_z",      "ngram.lp_c_safe",
      "ngram.lp_c_safe_minus_d0", "ngram.lp_mean_safe", "ngram.d_lp_mean_safe",
      "ngram.lp_n1_eos",      "ngram.d_lp_n1_eos",   "ngram.lp_chain_eos",
      "ngram.d_lp_chain_eos", "ngram.log_tri_n1_eos", "ngram.d_log_tri_n1_eos",
  };
  return *s;
}
const absl::flat_hash_set<std::string>& MitCngCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "cngram.lp_next_first_eos", "cngram.d_lp_next_first_eos",
      "cngram.lp_next_mean_eos",  "cngram.d_lp_next_mean_eos",
  };
  return *s;
}
const absl::flat_hash_set<std::string>& MitLrpCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "lr.sppmi_max",      "lr.d_sppmi_max",      "lr.sppmi_top2_sum",
      "lr.d_sppmi_top2_sum", "lr.sppmi_pos_sum",  "lr.d_sppmi_pos_sum",
      "lr.sppmi_mean",     "lr.d_sppmi_mean",     "lr.sppmi_decay_sum",
      "lr.d_sppmi_decay_sum", "lr.fpmi_mean",     "lr.d_fpmi_mean",
      "lr.fpmi_min",       "lr.d_fpmi_min",
  };
  return *s;
}
const absl::flat_hash_set<std::string>& MitCbCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "cbnd.left_sppmi",  "cbnd.d_left_sppmi",  "cbnd.right_sppmi",
      "cbnd.d_right_sppmi", "cbnd.both_sppmi_sum", "cbnd.d_both_sppmi_sum",
  };
  return *s;
}
const absl::flat_hash_set<std::string>& MitW2vCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "ralt.cos_gain_z",    "lr.cos_mean",       "lr.d_cos_mean",
      "lr.cos_decay_mean",  "lr.d_cos_decay_mean", "lr.cos_near",
      "lr.d_cos_near",
  };
  return *s;
}
const absl::flat_hash_set<std::string>& CwnCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "cwn.is_cw",          "cwn.d_is_cw",        "cwn.lp_c",
      "cwn.d_lp_c",         "cwn.l_gain",         "cwn.d_l_gain",
      "cwn.l_sppmi2",       "cwn.d_l_sppmi2",     "cwn.l_sppmi3",
      "cwn.d_l_sppmi3",     "cwn.log_bi_lc",      "cwn.d_log_bi_lc",
      "cwn.log_tri_lc",     "cwn.d_log_tri_lc",   "cwn.lp_r1_eos",
      "cwn.d_lp_r1_eos",    "cwn.r_gain_eos",     "cwn.d_r_gain_eos",
      "cwn.r_sppmi2_eos",   "cwn.d_r_sppmi2_eos", "cwn.r_sppmi_real",
      "cwn.d_r_sppmi_real", "cwn.bridge_sppmi3",  "cwn.d_bridge_sppmi3",
      "cwn.log_bi_cr1",     "cwn.d_log_bi_cr1",   "cwn.chain_lp_mean",
      "cwn.d_chain_lp_mean", "cwn.ctx_pll",       "cwn.d_ctx_pll",
      "cwn.both_sppmi_sum", "cwn.d_both_sppmi_sum", "cwn.lr_dir_sppmi_decay",
      "cwn.d_lr_dir_sppmi_decay", "cwn.ralt_lp_max", "cwn.d_ralt_lp_max",
      "cwn.ralt_lp_gain",   "cwn.ralt_sppmi_max", "cwn.d_ralt_sppmi_max",
      "cwn.ralt_sppmi_gain",
  };
  return *s;
}
const absl::flat_hash_set<std::string>& CtypeCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "ctype.d_kanji",      "ctype.d_kata",       "ctype.d_hira",
      "ctype.all_kanji",    "ctype.d_all_kanji",  "ctype.kanji_hira",
      "ctype.d_kanji_hira", "ctype.has_kata",     "ctype.d_has_kata",
      "ctype.has_latin",    "ctype.d_has_latin",  "ctype.has_digit",
      "ctype.d_has_digit",  "ctype.has_sym",      "ctype.d_has_sym",
      "ctype.kanji_ratio",  "ctype.d_kanji_ratio", "ctype.hira_ratio",
      "ctype.d_hira_ratio", "ctype.kata_ratio",   "ctype.d_kata_ratio",
      "ctype.n_scripts",    "ctype.d_n_scripts",  "ctype.l_same_script",
      "ctype.d_l_same_script", "ctype.l_kanji_kanji", "ctype.d_l_kanji_kanji",
      "ctype.l_hira_hira",  "ctype.d_l_hira_hira", "ctype.l_kata_kata",
      "ctype.d_l_kata_kata", "ctype.l_hira_kanji", "ctype.d_l_hira_kanji",
      "ctype.r_same_script", "ctype.d_r_same_script", "ctype.r_kanji_kanji",
      "ctype.d_r_kanji_kanji", "ctype.r_hira_hira", "ctype.d_r_hira_hira",
      "ctype.r_kata_kata",  "ctype.d_r_kata_kata", "ctype.r_kanji_hira",
      "ctype.d_r_kanji_hira", "ctype.alnum_split", "ctype.d_alnum_split",
  };
  return *s;
}
const absl::flat_hash_set<std::string>& W2vOutCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "vec_w2vo.cos_mean",   "vec_w2vo.cos_max",    "vec_w2vo.rcos_mean",
      "vec_w2vo.rcos_max",   "vec_w2vo.cos_prev",   "vec_w2vo.cos_next",
      "vec_w2vo.d_cos_mean", "vec_w2vo.d_cos_max",  "vec_w2vo.d_rcos_mean",
      "vec_w2vo.d_rcos_max", "vec_w2vo.d_cos_prev", "vec_w2vo.d_cos_next",
      "ralt.coso_max",       "ralt.d_coso_max",     "ralt.coso_gain_z",
      "lr.coso_max",         "lr.d_coso_max",       "lr.coso_top2_sum",
      "lr.d_coso_top2_sum",  "lr.coso_pos_sum",     "lr.d_coso_pos_sum",
      "lr.coso_mean",        "lr.d_coso_mean",      "lr.coso_decay_mean",
      "lr.d_coso_decay_mean", "lr.coso_near",       "lr.d_coso_near",
  };
  return *s;
}
const absl::flat_hash_set<std::string>& W2vIoCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "vec_w2vio.cos_mean",   "vec_w2vio.cos_max",    "vec_w2vio.rcos_mean",
      "vec_w2vio.rcos_max",   "vec_w2vio.cos_prev",   "vec_w2vio.cos_next",
      "vec_w2vio.d_cos_mean", "vec_w2vio.d_cos_max",  "vec_w2vio.d_rcos_mean",
      "vec_w2vio.d_rcos_max", "vec_w2vio.d_cos_prev", "vec_w2vio.d_cos_next",
      "ralt.cosio_max",       "ralt.d_cosio_max",     "ralt.cosio_gain_z",
      "lr.cosio_max",         "lr.d_cosio_max",       "lr.cosio_top2_sum",
      "lr.d_cosio_top2_sum",  "lr.cosio_pos_sum",     "lr.d_cosio_pos_sum",
      "lr.cosio_mean",        "lr.d_cosio_mean",      "lr.cosio_decay_mean",
      "lr.d_cosio_decay_mean", "lr.cosio_near",       "lr.d_cosio_near",
  };
  return *s;
}
const absl::flat_hash_set<std::string>& W2vIdCols() {
  static const auto* s = new absl::flat_hash_set<std::string>{
      "vec_w2vid.dot_mean",   "vec_w2vid.dot_max",    "vec_w2vid.rdot_mean",
      "vec_w2vid.rdot_max",   "vec_w2vid.dot_prev",   "vec_w2vid.dot_next",
      "vec_w2vid.d_dot_mean", "vec_w2vid.d_dot_max",  "vec_w2vid.d_rdot_mean",
      "vec_w2vid.d_rdot_max", "vec_w2vid.d_dot_prev", "vec_w2vid.d_dot_next",
      "ralt.dotio_max",       "ralt.d_dotio_max",     "ralt.dotio_gain_z",
      "lr.dotio_max",         "lr.d_dotio_max",       "lr.dotio_top2_sum",
      "lr.d_dotio_top2_sum",  "lr.dotio_pos_sum",     "lr.d_dotio_pos_sum",
      "lr.dotio_mean",        "lr.d_dotio_mean",      "lr.dotio_decay_mean",
      "lr.d_dotio_decay_mean", "lr.dotio_near",       "lr.d_dotio_near",
  };
  return *s;
}

const absl::flat_hash_set<std::string>& SupportedFeatures() {
  static const auto* s = []() {
    auto* set = new absl::flat_hash_set<std::string>{
        "mozc.la_gap",       "mozc.read_len",     "mozc.surf_len",
        "mozc.same_span",    "mozc.region_start", "mozc.n_cands",
        "mozc.n_left",       "mozc.kanji",        "mozc.kata",
        "mozc.hira",         "local.log_uni",     "local.log_df",
        "local.bi_prev",     "local.bi_next",     "local.d_log_uni",
        "local.d_log_df",    "local.d_bi_prev",   "local.d_bi_next",
        "vec_w2v.cos_mean",  "vec_w2v.cos_max",   "vec_w2v.rcos_mean",
        "vec_w2v.rcos_max",  "vec_w2v.cos_prev",  "vec_w2v.cos_next",
        "vec_w2v.d_cos_mean", "vec_w2v.d_cos_max", "vec_w2v.d_rcos_mean",
        "vec_w2v.d_rcos_max", "vec_w2v.d_cos_prev", "vec_w2v.d_cos_next",
        "ralt.lp_max",       "ralt.clp_max",      "ralt.pmi_max",
        "ralt.d_lp_max",     "ralt.d_clp_max",    "ralt.d_pmi_max",
        "ralt.lp_gain",      "ralt.clp_gain",     "ralt.pmi_gain",
        "ralt.cos_max",      "ralt.d_cos_max",    "ralt.cos_gain",
        "lag.la_no_wcost",   "lr.n_words",        "mozc.cand_end",
        "mozc.d_cand_end",
    };
    for (const auto* sub :
         {&CoocBaseCols(), &LnearBaseCols(), &RightBaseCols(), &NgramBaseCols(),
          &CngramBaseCols(), &RfarBaseCols(), &LrPmiCols(), &LrCosBaseCols(),
          &CbndBaseCols(), &MitPmiCols(), &MitNgCols(), &MitCngCols(),
          &MitLrpCols(), &MitCbCols(), &MitW2vCols(), &CwnCols(), &CtypeCols(),
          &W2vOutCols(), &W2vIoCols(), &W2vIdCols()}) {
      set->insert(sub->begin(), sub->end());
    }
    return set;
  }();
  return *s;
}

// ---- Low-level table stat helpers ----

inline double WordUniCount(const JasmineTables& t, int32_t id) {
  if (id == t.BOS() || id == t.EOS()) return static_cast<double>(t.N());
  if (id >= 0 && id < t.V()) return static_cast<double>(t.Uni(id));
  return 0.0;
}

double WordLogpVal(const JasmineTables& t, int32_t a, int32_t b, int32_t w,
                   double* out_tri) {
  if (w < 0 || a < 0 || b < 0) {
    *out_tri = 0.0;
    return kNaN;
  }
  int64_t tri_buf[3];
  t.WordTriAndBiCounts(a, b, w, tri_buf);
  const double num0 = static_cast<double>(tri_buf[0]);
  *out_tri = num0;
  const double den0 = static_cast<double>(tri_buf[1]);
  if (num0 > 0.0 && den0 > 0.0) return std::log(std::min(num0, den0) / den0);
  const double num1 = static_cast<double>(tri_buf[2]);
  const double den1 = WordUniCount(t, b);
  if (num1 > 0.0 && den1 > 0.0) {
    return kBackoff + std::log(std::min(num1, den1) / den1);
  }
  const double num2 = WordUniCount(t, w);
  const double den2 = static_cast<double>(t.tokens());
  if (num2 > 0.0 && den2 > 0.0) {
    return 2.0 * kBackoff + std::log(std::min(num2, den2) / den2);
  }
  return kFloor;
}

double WordLogpSafeVal(const JasmineTables& t, int32_t a, int32_t b, int32_t w,
                       double* out_tri) {
  if (w < 0) {
    *out_tri = 0.0;
    return 2.0 * kBackoff + kFloor;
  }
  double lp = 2.0 * kBackoff + kFloor;
  int64_t tri_buf[3];
  t.WordTriAndBiCounts(a, b, w, tri_buf);
  const double top =
      (a >= 0 && b >= 0) ? static_cast<double>(tri_buf[0]) : 0.0;
  *out_tri = top;
  if (a >= 0 && b >= 0) {
    const double den0 = static_cast<double>(tri_buf[1]);
    if (top > 0.0 && den0 > 0.0) return std::log(std::min(top, den0) / den0);
  }
  if (b >= 0) {
    const double num1 = static_cast<double>(tri_buf[2]);
    const double den1 = WordUniCount(t, b);
    if (num1 > 0.0 && den1 > 0.0) {
      return kBackoff + std::log(std::min(num1, den1) / den1);
    }
  }
  const double num2 = WordUniCount(t, w);
  const double den2 = static_cast<double>(t.tokens());
  if (num2 > 0.0 && den2 > 0.0) {
    lp = 2.0 * kBackoff + std::log(std::min(num2, den2) / den2);
  }
  return lp;
}

double CwordLogp2Id(const JasmineTables& t, int32_t id2, int32_t id1,
                    int32_t id_w, int64_t tri_buf[3]) {
  t.CwnTriAndBiCounts(id2, id1, id_w, tri_buf);
  const double num3 = static_cast<double>(tri_buf[0]);
  const double den3 = static_cast<double>(tri_buf[1]);
  if (num3 > 0.0 && den3 > 0.0) return std::log(std::min(num3, den3) / den3);
  const double num2 = static_cast<double>(tri_buf[2]);
  const double den2 = static_cast<double>(t.Cwn1Count(id1));
  if (num2 > 0.0 && den2 > 0.0) {
    return kBackoff + std::log(std::min(num2, den2) / den2);
  }
  const double num1 = static_cast<double>(t.Cwn1Count(id_w));
  const double tot = static_cast<double>(t.cwn_total());
  if (num1 > 0.0 && tot > 0.0) {
    return 2.0 * kBackoff + std::log(std::min(num1, tot) / tot);
  }
  return kFloor;
}

inline double CwordSppmiFrom(double c12, double c1, double c2, double tot) {
  if (c12 <= 0.0 || c1 <= 0.0 || c2 <= 0.0 || tot <= 0.0) return 0.0;
  const double p = std::log(c12 * tot / (c1 * c2));
  return (p > 0.0) ? (c12 / (c12 + 2.0)) * p : 0.0;
}

inline double CharCountCp(const JasmineTables& t, uint32_t cp1) {
  const int32_t id1 = t.CharId(cp1);
  return (id1 < 0) ? 0.0 : static_cast<double>(t.CharCount1(id1));
}

inline double CharCountCp2(const JasmineTables& t, uint32_t cp1, uint32_t cp2) {
  const int32_t id1 = t.CharId(cp1);
  const int32_t id2 = t.CharId(cp2);
  return (id1 < 0 || id2 < 0) ? 0.0
                              : static_cast<double>(t.CharCount2(id1, id2));
}

std::array<double, 4> CharPairStats(const JasmineTables& t, uint32_t c1,
                                    uint32_t c2) {
  const double char_t = static_cast<double>(t.char_total());
  const double n12 = CharCountCp2(t, c1, c2);
  const double n1 = CharCountCp(t, c1);
  const double n2 = CharCountCp(t, c2);
  double lp;
  if (n12 > 0.0 && n1 > 0.0) {
    lp = std::log(std::min(n12, n1) / n1);
  } else if (c2 != kEosChar && n2 > 0.0 && char_t > 0.0) {
    lp = kBackoff + std::log(std::min(n2, char_t) / char_t);
  } else {
    lp = kFloor;
  }
  double rev_lp;
  if (n12 > 0.0 && n2 > 0.0) {
    rev_lp = std::log(std::min(n12, n2) / n2);
  } else if (c1 != kBosChar && n1 > 0.0 && char_t > 0.0) {
    rev_lp = kBackoff + std::log(std::min(n1, char_t) / char_t);
  } else {
    rev_lp = kFloor;
  }
  double pmi = kNaN;
  double pmi_zero = kNaN;
  if (c1 != kBosChar && c2 != kEosChar && n1 > 0.0 && n2 > 0.0 &&
      char_t > 0.0) {
    if (n12 > 0.0) {
      pmi = std::log(n12 * char_t / (n1 * n2));
      pmi_zero = pmi;
    } else {
      pmi = kNaN;
      pmi_zero = 0.0;
    }
  }
  return {lp, rev_lp, pmi, pmi_zero};
}

double CharSppmi(const JasmineTables& t, uint32_t c1, uint32_t c2) {
  const double char_t = static_cast<double>(t.char_total());
  const double n12 = CharCountCp2(t, c1, c2);
  const double n1 = CharCountCp(t, c1);
  const double n2 = CharCountCp(t, c2);
  if (n12 > 0.0 && n1 > 0.0 && n2 > 0.0 && char_t > 0.0) {
    const double p = std::log(n12 * char_t / (n1 * n2));
    if (p > 0.0) return (n12 / (n12 + 2.0)) * p;
  }
  return 0.0;
}

std::vector<int32_t> SurfaceToCharIds(const JasmineTables& t,
                                      absl::string_view s) {
  std::vector<int32_t> out;
  if (s.empty()) return out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    const uint32_t cp = DecodeNextCp(s, &i);
    out.push_back(t.CharId(NumClassCp(cp)));
  }
  return out;
}

std::vector<int32_t> BuildCharCtxIdsFast(
    const JasmineTables& t, absl::string_view left_text,
    absl::Span<const std::string> prefix_words) {
  constexpr size_t kMaxCtx = kCharN - 1;
  int32_t rev[kMaxCtx];
  size_t count = 0;
  for (size_t pi = prefix_words.size(); pi > 0 && count < kMaxCtx; --pi) {
    const std::string& w = prefix_words[pi - 1];
    size_t idx = w.size();
    while (idx > 0 && count < kMaxCtx) {
      const uint32_t cp = DecodePrevCp(w, &idx);
      rev[count++] = t.CharId(NumClassCp(cp));
    }
  }
  if (count < kMaxCtx) {
    size_t idx = left_text.size();
    while (idx > 0 && count < kMaxCtx) {
      const uint32_t cp = DecodePrevCp(left_text, &idx);
      rev[count++] = t.CharId(NumClassCp(cp));
    }
  }
  if (count < kMaxCtx) {
    std::vector<int32_t> out(1 + count);
    out[0] = t.CharId(kBosChar);
    for (size_t i = 0; i < count; ++i) out[1 + i] = rev[count - 1 - i];
    return out;
  }
  std::vector<int32_t> out(kMaxCtx);
  for (size_t i = 0; i < kMaxCtx; ++i) out[i] = rev[kMaxCtx - 1 - i];
  return out;
}

std::vector<int32_t> ConcatTailCtx(absl::Span<const int32_t> ctx_ids,
                                   absl::Span<const int32_t> add_ids) {
  constexpr size_t kMaxCtx = kCharN - 1;
  const size_t total = ctx_ids.size() + add_ids.size();
  const size_t keep = std::min(kMaxCtx, total);
  std::vector<int32_t> out(keep);
  const size_t start = total - keep;
  for (size_t i = 0; i < keep; ++i) {
    const size_t p = start + i;
    out[i] = (p < ctx_ids.size()) ? ctx_ids[p] : add_ids[p - ctx_ids.size()];
  }
  return out;
}

uint64_t PackTailCtx(absl::Span<const int32_t> ctx) {
  uint64_t key = static_cast<uint64_t>(ctx.size()) << 54;
  if (!ctx.empty()) {
    key |= (static_cast<uint64_t>(ctx[0] + 1) & 0x3FFFFULL) << 36;
  }
  if (ctx.size() >= 2) {
    key |= (static_cast<uint64_t>(ctx[1] + 1) & 0x3FFFFULL) << 18;
  }
  if (ctx.size() >= 3) {
    key |= (static_cast<uint64_t>(ctx[2] + 1) & 0x3FFFFULL);
  }
  return key;
}

std::vector<double> CharLogpIds(const JasmineTables& t,
                                absl::Span<const int32_t> ctx_ids,
                                absl::Span<const int32_t> ids1,
                                absl::Span<const int32_t> ids2) {
  const size_t n1 = ids1.size();
  const size_t n2 = ids2.size();
  const size_t body_len = n1 + n2;
  if (body_len == 0) return {};
  const size_t ctx_len = ctx_ids.size();
  std::vector<int32_t> ids(ctx_len + body_len);
  if (ctx_len > 0) std::copy(ctx_ids.begin(), ctx_ids.end(), ids.begin());
  if (n1 > 0) std::copy(ids1.begin(), ids1.end(), ids.begin() + ctx_len);
  if (n2 > 0) std::copy(ids2.begin(), ids2.end(), ids.begin() + ctx_len + n1);

  const double char_t = static_cast<double>(t.char_total());
  std::vector<double> out(body_len);
  for (size_t i = 0; i < body_len; ++i) {
    const size_t end = ctx_len + i;
    double lp = kFloor;
    for (int n = kCharN; n >= 1; --n) {
      if (end + 1 < static_cast<size_t>(n)) continue;
      const size_t s = end + 1 - static_cast<size_t>(n);
      const double num = static_cast<double>(t.CharCount(ids, s, end + 1));
      if (num > 0.0) {
        const double den =
            (n > 1) ? static_cast<double>(t.CharCount(ids, s, end)) : char_t;
        if (den > 0.0) {
          lp = (kCharN - n) * kBackoff + std::log(std::min(num, den) / den);
          break;
        }
      }
    }
    out[i] = lp;
  }
  return out;
}

std::pair<double, double> Pmi(const JasmineTables& t, int32_t ci, double dfc,
                              double n_doc, absl::string_view w) {
  const int32_t a = t.Id(w);
  const double nn = static_cast<double>(t.Pair(ci, a));
  const double d_a = (a >= 0) ? static_cast<double>(t.Df(a)) : 0.0;
  const double p = (nn > 0.0 && dfc > 0.0 && d_a > 0.0)
                       ? std::log(nn * n_doc / (dfc * d_a))
                       : kNaN;
  return {p, nn};
}

struct PairStatRes {
  double sppmi = 0.0;
  double fpmi = kNaN;
  bool has_w = false;
};

PairStatRes PairStats(const JasmineTables& t, int32_t ci, double dfc,
                      double n_doc, absl::string_view w) {
  const int32_t a = t.Id(w);
  const double nn = static_cast<double>(t.Pair(ci, a));
  const double d_a = (a >= 0) ? static_cast<double>(t.Df(a)) : 0.0;
  double sppmi = 0.0;
  if (nn > 0.0 && dfc > 0.0 && d_a > 0.0) {
    const double p = std::log(nn * n_doc / (dfc * d_a));
    if (p > 0.0) sppmi = (nn / (nn + 2.0)) * p;
  }
  if (dfc <= 0.0 || d_a <= 0.0 || (ci >= 0 && ci == a)) {
    return {sppmi, kNaN, false};
  }
  const double e = dfc * d_a / n_doc;
  double fpmi;
  if (nn > 0.0 && nn > e) {
    fpmi = (nn / (nn + 2.0)) * std::log(nn / e);
  } else if (e > 0.5) {
    fpmi = std::min(0.0, std::max(-6.0, std::log((nn + 0.5) / e)));
  } else {
    fpmi = 0.0;
  }
  return {sppmi, fpmi, true};
}

struct SurfCharLp {
  std::vector<double> lps;
  double sum = 0.0;
  std::vector<int32_t> tail_ctx;
  uint64_t tail_ctx_key = 0;
};

struct CandKey {
  std::string surface;
  int32_t len = 0;
  int32_t read_len = 0;
  int32_t occ = 0;

  bool operator==(const CandKey& o) const {
    return len == o.len && read_len == o.read_len && occ == o.occ &&
           surface == o.surface;
  }

  template <typename H>
  friend H AbslHashValue(H h, const CandKey& k) {
    return H::combine(std::move(h), k.surface, k.len, k.read_len, k.occ);
  }
};

struct AltsEntry {
  std::vector<std::pair<std::string, std::string>> pairs;
  std::vector<int32_t> first_idxs;
  std::vector<int32_t> second_idxs;
};

}  // namespace

// ---- Internal structs of JasmineReranker ----

struct JasmineReranker::CwnTailInfo {
  bool r1_empty = true;
  int32_t r1_eos_id = -1;
  int32_t r2_eos_id = -1;
  std::array<int32_t, 8> near_r_ids = {};
  int near_r_len = 0;
};

struct JasmineReranker::DpResult {
  std::vector<int64_t> g;
  std::vector<int32_t> next;
  std::vector<std::vector<int32_t>> valid_by_start;
};

struct JasmineReranker::CandEntry {
  explicit CandEntry(size_t n_raw_slots, size_t n_features)
      : raw(n_raw_slots, 0.0), last_x(n_features, 0.0) {}

  bool has_left = false;
  double left_lp_c = kNaN;
  double left_lp_c_safe = 0.0;
  std::optional<SurfCharLp> left_surf_char;
  uint32_t cbnd_last_cp = 0;
  bool cbnd_last_cp_valid = false;
  double cbnd_left_lp = kNaN;
  double cbnd_left_pmi_zero = kNaN;
  double cbnd_left_sppmi = kNaN;
  int ctype_cl_script = kScriptNone;
  bool ctype_left_alnum = false;
  double cwn_left_lp_c = 0.0;
  double cwn_left_gain = 0.0;
  double cwn_left_sppmi_max = 0.0;

  bool has_part_a = false;
  std::string n1;
  std::string n2;
  std::vector<std::pair<std::string, std::string>> alts;

  bool has_cbnd = false;
  int64_t cbnd_next_cp = std::numeric_limits<int64_t>::min();

  bool has_cwn_r12 = false;
  bool cwn_r1_empty = true;
  int32_t cwn_r1_eos_id = -1;
  int32_t cwn_r2_eos_id = -1;

  bool has_cwn_decay = false;
  std::array<int32_t, 8> cwn_near_r_ids = {};
  int cwn_near_r_len = -1;
  bool cwn_any_near = false;
  bool cwn_is_cw = false;
  int32_t cwn_cw_id = -1;
  double cwn_cw_c1 = 0.0;
  double cwn_left_decay_sum = 0.0;

  bool has_rctx = false;
  std::vector<std::string> rctx;

  bool has_lr_pool = false;
  std::vector<std::string> lrctx;

  bool has_lr_dist = false;
  std::vector<std::string> lr_words;
  std::vector<double> lr_w;

  std::vector<double> raw;

  bool has_last_eval = false;
  std::vector<double> last_x;
  double last_score = 0.0;
  std::vector<int8_t> lgbm_resume;
};

struct BackwardDpScratch {
  int32_t dp_stamp = 0;
  std::vector<int32_t> dp_lid_stamp;
  std::vector<int32_t> dp_lid_slot;
  std::vector<int32_t> dp_rid_stamp;
  std::vector<int64_t> dp_rid_best;
  std::vector<int32_t> dp_rid_arg;
  std::vector<int32_t> dp_rep_lid;
  std::vector<int64_t> dp_rep_tail;
  std::vector<int32_t> dp_rep_idx;

  BackwardDpScratch()
      : dp_lid_stamp(kDpPosIdLimit, 0),
        dp_lid_slot(kDpPosIdLimit, 0),
        dp_rid_stamp(kDpPosIdLimit, 0),
        dp_rid_best(kDpPosIdLimit, 0),
        dp_rid_arg(kDpPosIdLimit, -1) {
    dp_rep_lid.reserve(64);
    dp_rep_tail.reserve(64);
    dp_rep_idx.reserve(64);
  }

  int32_t NextDpStamp() {
    if (dp_stamp >= std::numeric_limits<int32_t>::max() - 1) {
      std::fill(dp_lid_stamp.begin(), dp_lid_stamp.end(), 0);
      std::fill(dp_rid_stamp.begin(), dp_rid_stamp.end(), 0);
      dp_stamp = 1;
      return 1;
    }
    return ++dp_stamp;
  }
};

struct RerankerSessionCache::Impl {
  struct PosCache {
    std::vector<std::string> prefix_words;
    bool region_start = false;
    absl::flat_hash_map<CandKey, std::unique_ptr<JasmineReranker::CandEntry>>
        by_cand;
  };

  // Left-context segmentation cache.
  bool left_initialized = false;
  std::string last_left;
  std::vector<std::string> left_words;
  std::vector<std::string> left_cwords;

  // Per-position / per-candidate 3-tier decision cache (access-order LRU).
  bool decision_cache_enabled = true;
  bool decision_cache_left_valid = false;
  std::string decision_cache_left;
  uint64_t bound_reranker_id = 0;
  std::list<int32_t> pos_lru;
  absl::flat_hash_map<
      int32_t, std::pair<std::unique_ptr<PosCache>, std::list<int32_t>::iterator>>
      pos_cand_cache;
  size_t total_cand_entries = 0;

  // 384KB direct-mapped W2V dot-product cache (0-ULP bit-exact).
  std::vector<uint64_t> dot_cache_keys;
  std::vector<float> dot_cache_vals;

  // Reusable backward Viterbi DP buffers.
  BackwardDpScratch dp;

  Stats stats;

  Impl()
      : dot_cache_keys(kDotCacheSize, 0ULL),
        dot_cache_vals(kDotCacheSize, 0.0f) {}

  void ClearPosCache() {
    pos_cand_cache.clear();
    pos_lru.clear();
    total_cand_entries = 0;
  }

  void ClearDecisionCache() {
    ClearPosCache();
    decision_cache_left_valid = false;
    decision_cache_left.clear();
    std::fill(dot_cache_keys.begin(), dot_cache_keys.end(), 0ULL);
  }

  void ClearAll() {
    left_initialized = false;
    last_left.clear();
    left_words.clear();
    left_cwords.clear();
    bound_reranker_id = 0;
    ClearDecisionCache();
  }

  bool EvictOldestPosExcept(int32_t keep_pos) {
    for (auto it = pos_lru.begin(); it != pos_lru.end(); ++it) {
      if (*it != keep_pos) {
        const int32_t evict_pos = *it;
        auto map_it = pos_cand_cache.find(evict_pos);
        if (map_it != pos_cand_cache.end()) {
          total_cand_entries -= map_it->second.first->by_cand.size();
          pos_cand_cache.erase(map_it);
        }
        pos_lru.erase(it);
        return true;
      }
    }
    return false;
  }

  float DotCached(int tag, int32_t id_a, int32_t id_b, absl::Span<const float> a,
                  absl::Span<const float> b) {
    constexpr int32_t kMaxCachedId = (1 << 21);
    if (!decision_cache_enabled || id_a < 0 || id_b < 0 ||
        id_a >= kMaxCachedId || id_b >= kMaxCachedId) {
      return DotF32(a, b);
    }
    int32_t k_a = id_a;
    int32_t k_b = id_b;
    if ((tag == kDotTagInIn || tag == kDotTagOutOut) && id_a > id_b) {
      k_a = id_b;
      k_b = id_a;
    }
    const uint64_t key =
        (static_cast<uint64_t>(tag + 1) << 42) |
        (static_cast<uint64_t>(static_cast<uint32_t>(k_a)) << 21) |
        static_cast<uint64_t>(static_cast<uint32_t>(k_b));
    const uint32_t slot = MixHash64(key) & kDotCacheMask;
    if (dot_cache_keys[slot] == key) return dot_cache_vals[slot];
    const float v = DotF32(a, b);
    dot_cache_keys[slot] = key;
    dot_cache_vals[slot] = v;
    return v;
  }
};

RerankerSessionCache::RerankerSessionCache() = default;
RerankerSessionCache::~RerankerSessionCache() = default;
RerankerSessionCache::RerankerSessionCache(RerankerSessionCache&&) noexcept =
    default;
RerankerSessionCache& RerankerSessionCache::operator=(
    RerankerSessionCache&&) noexcept = default;

RerankerSessionCache::Impl& RerankerSessionCache::EnsureImpl() {
  if (!impl_) impl_ = std::make_unique<Impl>();
  return *impl_;
}

void RerankerSessionCache::set_decision_cache_enabled(bool enabled) {
  EnsureImpl().decision_cache_enabled = enabled;
}

bool RerankerSessionCache::decision_cache_enabled() const {
  return impl_ ? impl_->decision_cache_enabled : true;
}

void RerankerSessionCache::ClearDecisionCache() {
  if (impl_) impl_->ClearDecisionCache();
}

void RerankerSessionCache::ClearAll() {
  if (impl_) impl_->ClearAll();
}

const RerankerSessionCache::Stats& RerankerSessionCache::stats() const {
  static const Stats kEmptyStats{};
  return impl_ ? impl_->stats : kEmptyStats;
}

void RerankerSessionCache::ResetStats() {
  if (impl_) impl_->stats = Stats{};
}

size_t RerankerSessionCache::total_cand_entries() const {
  return impl_ ? impl_->total_cand_entries : 0;
}

// Per-call memo sharing word IDs, vectors, char IDs, and tail aggregations.
struct JasmineReranker::CallMemo {
  const JasmineTables& tables;
  absl::Span<const Word> words;
  absl::Span<const int32_t> next;
  bool need_cwn_lr_decay = false;
  absl::Span<const float> sym_sign;

  std::vector<int32_t> w_id;
  std::vector<uint8_t> w_content;  // 0=uninit, 1=false, 2=true
  std::vector<uint8_t> w_char_ids_done;
  std::vector<std::vector<int32_t>> w_char_ids;

  std::vector<uint8_t> w_vec_done;
  std::vector<std::shared_ptr<const VecEntry>> w_vec_entry;

  std::vector<uint8_t> rest_done;
  std::vector<std::vector<std::string>> rest_memo;
  std::vector<uint8_t> rctx_done;
  std::vector<std::vector<std::string>> rctx_memo;
  std::vector<std::vector<int32_t>> rctx_idx_memo;
  std::vector<uint8_t> cwn_tail_done;
  std::vector<CwnTailInfo> cwn_tail_memo;

  std::vector<uint8_t> rv_in_unit_mean_state;
  std::vector<std::vector<float>> rv_in_unit_mean_memo;
  std::vector<uint8_t> rv_out_unit_mean_state;
  std::vector<std::vector<float>> rv_out_unit_mean_memo;
  std::vector<uint8_t> rv_out_raw_mean_state;
  std::vector<std::vector<float>> rv_out_raw_mean_memo;

  absl::flat_hash_map<uint64_t, std::optional<std::vector<float>>>
      pair_in_unit_mean;
  absl::flat_hash_map<uint64_t, std::optional<std::vector<float>>>
      pair_out_unit_mean;
  absl::flat_hash_map<uint64_t, std::optional<std::vector<float>>>
      pair_out_raw_mean;

  absl::flat_hash_map<std::string, int32_t> str_id;
  absl::flat_hash_map<std::string, std::shared_ptr<const VecEntry>>
      str_vec_entry;

  std::array<int32_t, 1> eos_char_id_arr = {};
  bool eos_char_id_done = false;

  CallMemo(const JasmineTables& t, absl::Span<const Word> w,
           absl::Span<const int32_t> nx, bool cwn_decay)
      : tables(t),
        words(w),
        next(nx),
        need_cwn_lr_decay(cwn_decay),
        sym_sign(t.vec_sym_sign()),
        w_id(w.size(), kUninitId),
        w_content(w.size(), 0) {}

  absl::Span<const int32_t> EosCharIdArr() {
    if (!eos_char_id_done) {
      eos_char_id_arr[0] = tables.CharId(kEosChar);
      eos_char_id_done = true;
    }
    return eos_char_id_arr;
  }

  int32_t IdOfWord(int32_t idx) {
    if (idx < 0) return -1;
    int32_t& slot = w_id[idx];
    if (slot != kUninitId) return slot;
    slot = tables.Id(words[idx].surface);
    return slot;
  }

  int32_t IdOfStr(absl::string_view s) {
    auto it = str_id.find(s);
    if (it != str_id.end()) return it->second;
    const int32_t id = tables.Id(s);
    str_id.emplace(std::string(s), id);
    return id;
  }

  bool IsContentWord(int32_t idx) {
    uint8_t& st = w_content[idx];
    if (st != 0) return st == 2;
    const bool res = JasmineReranker::IsContent(words[idx].surface);
    st = res ? 2 : 1;
    return res;
  }

  absl::Span<const int32_t> CharIdsOfWord(int32_t idx) {
    if (idx < 0) return {};
    if (w_char_ids_done.empty()) {
      w_char_ids_done.assign(words.size(), 0);
      w_char_ids.resize(words.size());
    }
    if (!w_char_ids_done[idx]) {
      w_char_ids[idx] = SurfaceToCharIds(tables, words[idx].surface);
      w_char_ids_done[idx] = 1;
    }
    return w_char_ids[idx];
  }

  const VecEntry* VecEntryOfWord(int32_t idx) {
    if (idx < 0) return nullptr;
    if (w_vec_done.empty()) {
      w_vec_done.assign(words.size(), 0);
      w_vec_entry.resize(words.size());
    }
    if (!w_vec_done[idx]) {
      w_vec_entry[idx] = tables.GetVecEntry(IdOfWord(idx));
      w_vec_done[idx] = 1;
    }
    return w_vec_entry[idx].get();
  }

  const VecEntry* VecEntryOfStr(absl::string_view s) {
    auto it = str_vec_entry.find(s);
    if (it != str_vec_entry.end()) return it->second.get();
    auto entry = tables.GetVecEntry(IdOfStr(s));
    const VecEntry* ptr = entry.get();
    str_vec_entry.emplace(std::string(s), std::move(entry));
    return ptr;
  }

  absl::Span<const float> InUnitOfWord(int32_t idx) {
    const VecEntry* e = VecEntryOfWord(idx);
    return e ? e->in_unit() : absl::Span<const float>{};
  }
  absl::Span<const float> OutUnitOfWord(int32_t idx) {
    const VecEntry* e = VecEntryOfWord(idx);
    return e ? e->out_unit(sym_sign) : absl::Span<const float>{};
  }
  absl::Span<const float> OutRawOfWord(int32_t idx) {
    const VecEntry* e = VecEntryOfWord(idx);
    return e ? e->out_raw(sym_sign) : absl::Span<const float>{};
  }
  absl::Span<const float> InRawOfWord(int32_t idx) {
    const VecEntry* e = VecEntryOfWord(idx);
    return e ? e->in_raw() : absl::Span<const float>{};
  }
  absl::Span<const float> InUnitOfStr(absl::string_view s) {
    const VecEntry* e = VecEntryOfStr(s);
    return e ? e->in_unit() : absl::Span<const float>{};
  }
  absl::Span<const float> OutUnitOfStr(absl::string_view s) {
    const VecEntry* e = VecEntryOfStr(s);
    return e ? e->out_unit(sym_sign) : absl::Span<const float>{};
  }
  absl::Span<const float> OutRawOfStr(absl::string_view s) {
    const VecEntry* e = VecEntryOfStr(s);
    return e ? e->out_raw(sym_sign) : absl::Span<const float>{};
  }

  const std::vector<std::string>& RestFrom(int32_t n1_idx) {
    static const std::vector<std::string>* kEmpty =
        new std::vector<std::string>();
    if (n1_idx < 0) return *kEmpty;
    if (rest_done.empty()) {
      rest_done.assign(words.size(), 0);
      rest_memo.resize(words.size());
    }
    if (!rest_done[n1_idx]) {
      auto& out = rest_memo[n1_idx];
      for (int32_t k = n1_idx; k >= 0; k = next[k]) {
        out.push_back(words[k].surface);
      }
      rest_done[n1_idx] = 1;
    }
    return rest_memo[n1_idx];
  }

  const std::vector<std::string>& RctxFrom(int32_t n1_idx) {
    static const std::vector<std::string>* kEmpty =
        new std::vector<std::string>();
    if (n1_idx < 0) return *kEmpty;
    if (rctx_done.empty()) {
      rctx_done.assign(words.size(), 0);
      rctx_memo.resize(words.size());
      rctx_idx_memo.resize(words.size());
    }
    if (!rctx_done[n1_idx]) {
      auto& lst = rctx_memo[n1_idx];
      auto& idxs = rctx_idx_memo[n1_idx];
      for (int32_t k = n1_idx; k >= 0; k = next[k]) {
        if (IsContentWord(k)) {
          lst.push_back(words[k].surface);
          idxs.push_back(k);
          if (static_cast<int>(idxs.size()) == kMaxContext) break;
        }
      }
      rctx_done[n1_idx] = 1;
    }
    return rctx_memo[n1_idx];
  }

  absl::Span<const int32_t> RctxWordIdxsFrom(int32_t n1_idx) {
    if (n1_idx < 0) return {};
    if (rctx_done.empty() || !rctx_done[n1_idx]) {
      RctxFrom(n1_idx);
    }
    return rctx_idx_memo[n1_idx];
  }

  absl::Span<const float> RvInUnitMean(int32_t n1_idx) {
    if (n1_idx < 0) return {};
    if (rv_in_unit_mean_state.empty()) {
      rv_in_unit_mean_state.assign(words.size(), 0);
      rv_in_unit_mean_memo.resize(words.size());
    }
    if (rv_in_unit_mean_state[n1_idx] != 0) {
      return (rv_in_unit_mean_state[n1_idx] == 2)
                 ? absl::MakeConstSpan(rv_in_unit_mean_memo[n1_idx])
                 : absl::Span<const float>{};
    }
    std::vector<absl::Span<const float>> rows;
    for (int32_t idx : RctxWordIdxsFrom(n1_idx)) {
      auto v = InUnitOfWord(idx);
      if (!v.empty()) rows.push_back(v);
    }
    if (MeanUnitInto(rows, &rv_in_unit_mean_memo[n1_idx])) {
      rv_in_unit_mean_state[n1_idx] = 2;
      return rv_in_unit_mean_memo[n1_idx];
    }
    rv_in_unit_mean_state[n1_idx] = 1;
    return {};
  }

  absl::Span<const float> RvOutUnitMean(int32_t n1_idx) {
    if (n1_idx < 0) return {};
    if (rv_out_unit_mean_state.empty()) {
      rv_out_unit_mean_state.assign(words.size(), 0);
      rv_out_unit_mean_memo.resize(words.size());
    }
    if (rv_out_unit_mean_state[n1_idx] != 0) {
      return (rv_out_unit_mean_state[n1_idx] == 2)
                 ? absl::MakeConstSpan(rv_out_unit_mean_memo[n1_idx])
                 : absl::Span<const float>{};
    }
    std::vector<absl::Span<const float>> rows;
    for (int32_t idx : RctxWordIdxsFrom(n1_idx)) {
      auto v = OutUnitOfWord(idx);
      if (!v.empty()) rows.push_back(v);
    }
    if (MeanUnitInto(rows, &rv_out_unit_mean_memo[n1_idx])) {
      rv_out_unit_mean_state[n1_idx] = 2;
      return rv_out_unit_mean_memo[n1_idx];
    }
    rv_out_unit_mean_state[n1_idx] = 1;
    return {};
  }

  absl::Span<const float> RvOutRawMean(int32_t n1_idx) {
    if (n1_idx < 0) return {};
    if (rv_out_raw_mean_state.empty()) {
      rv_out_raw_mean_state.assign(words.size(), 0);
      rv_out_raw_mean_memo.resize(words.size());
    }
    if (rv_out_raw_mean_state[n1_idx] != 0) {
      return (rv_out_raw_mean_state[n1_idx] == 2)
                 ? absl::MakeConstSpan(rv_out_raw_mean_memo[n1_idx])
                 : absl::Span<const float>{};
    }
    std::vector<absl::Span<const float>> rows;
    for (int32_t idx : RctxWordIdxsFrom(n1_idx)) {
      auto v = OutRawOfWord(idx);
      if (!v.empty()) rows.push_back(v);
    }
    if (MeanRawInto(rows, static_cast<size_t>(tables.dim()),
                    &rv_out_raw_mean_memo[n1_idx])) {
      rv_out_raw_mean_state[n1_idx] = 2;
      return rv_out_raw_mean_memo[n1_idx];
    }
    rv_out_raw_mean_state[n1_idx] = 1;
    return {};
  }

  absl::Span<const float> PairInUnitMean(int32_t a1_idx, int32_t a2_idx) {
    if (a1_idx < 0 && a2_idx < 0) return {};
    const uint64_t key =
        (static_cast<uint64_t>(static_cast<uint32_t>(a1_idx)) << 32) |
        static_cast<uint32_t>(a2_idx);
    auto it = pair_in_unit_mean.find(key);
    if (it != pair_in_unit_mean.end()) {
      return it->second.has_value() ? absl::MakeConstSpan(*it->second)
                                    : absl::Span<const float>{};
    }
    auto v1 = (a1_idx >= 0) ? InUnitOfWord(a1_idx) : absl::Span<const float>{};
    auto v2 = (a2_idx >= 0) ? InUnitOfWord(a2_idx) : absl::Span<const float>{};
    std::optional<std::vector<float>> res;
    if (!v1.empty() && !v2.empty()) {
      res = MeanUnit2(v1, v2);
    } else if (!v1.empty()) {
      res = MeanUnit1(v1);
    } else if (!v2.empty()) {
      res = MeanUnit1(v2);
    }
    auto [ins_it, _] = pair_in_unit_mean.emplace(key, std::move(res));
    return ins_it->second.has_value() ? absl::MakeConstSpan(*ins_it->second)
                                      : absl::Span<const float>{};
  }

  absl::Span<const float> PairOutUnitMean(int32_t a1_idx, int32_t a2_idx) {
    if (a1_idx < 0 && a2_idx < 0) return {};
    const uint64_t key =
        (static_cast<uint64_t>(static_cast<uint32_t>(a1_idx)) << 32) |
        static_cast<uint32_t>(a2_idx);
    auto it = pair_out_unit_mean.find(key);
    if (it != pair_out_unit_mean.end()) {
      return it->second.has_value() ? absl::MakeConstSpan(*it->second)
                                    : absl::Span<const float>{};
    }
    auto v1 = (a1_idx >= 0) ? OutUnitOfWord(a1_idx) : absl::Span<const float>{};
    auto v2 = (a2_idx >= 0) ? OutUnitOfWord(a2_idx) : absl::Span<const float>{};
    std::optional<std::vector<float>> res;
    if (!v1.empty() && !v2.empty()) {
      res = MeanUnit2(v1, v2);
    } else if (!v1.empty()) {
      res = MeanUnit1(v1);
    } else if (!v2.empty()) {
      res = MeanUnit1(v2);
    }
    auto [ins_it, _] = pair_out_unit_mean.emplace(key, std::move(res));
    return ins_it->second.has_value() ? absl::MakeConstSpan(*ins_it->second)
                                      : absl::Span<const float>{};
  }

  absl::Span<const float> PairOutRawMean(int32_t a1_idx, int32_t a2_idx) {
    if (a1_idx < 0 && a2_idx < 0) return {};
    const uint64_t key =
        (static_cast<uint64_t>(static_cast<uint32_t>(a1_idx)) << 32) |
        static_cast<uint32_t>(a2_idx);
    auto it = pair_out_raw_mean.find(key);
    if (it != pair_out_raw_mean.end()) {
      return it->second.has_value() ? absl::MakeConstSpan(*it->second)
                                    : absl::Span<const float>{};
    }
    auto v1 = (a1_idx >= 0) ? OutRawOfWord(a1_idx) : absl::Span<const float>{};
    auto v2 = (a2_idx >= 0) ? OutRawOfWord(a2_idx) : absl::Span<const float>{};
    std::optional<std::vector<float>> res;
    if (!v1.empty() && !v2.empty()) {
      res = MeanRaw2(v1, v2, static_cast<size_t>(tables.dim()));
    } else if (!v1.empty()) {
      res = std::vector<float>(v1.begin(), v1.end());
    } else if (!v2.empty()) {
      res = std::vector<float>(v2.begin(), v2.end());
    }
    auto [ins_it, _] = pair_out_raw_mean.emplace(key, std::move(res));
    return ins_it->second.has_value() ? absl::MakeConstSpan(*ins_it->second)
                                      : absl::Span<const float>{};
  }

  const CwnTailInfo& CwnTailFrom(int32_t n1_idx) {
    if (n1_idx < 0) {
      empty_cwn_tail_.r1_empty = true;
      empty_cwn_tail_.r1_eos_id = tables.EOS();
      empty_cwn_tail_.r2_eos_id = -1;
      empty_cwn_tail_.near_r_len = 0;
      return empty_cwn_tail_;
    }
    if (cwn_tail_done.empty()) {
      cwn_tail_done.assign(words.size(), 0);
      cwn_tail_memo.resize(words.size());
    }
    if (cwn_tail_done[n1_idx]) return cwn_tail_memo[n1_idx];
    std::string r1_str;
    std::string r2_str;
    absl::flat_hash_set<std::string> seen_r;
    CwnTailInfo info;
    info.near_r_len = 0;
    for (int32_t k = n1_idx; k >= 0; k = next[k]) {
      std::string rw = NormWord(words[k].surface);
      if (JasmineReranker::IsContentCword(rw)) {
        if (r1_str.empty()) {
          r1_str = rw;
        } else if (r2_str.empty()) {
          r2_str = rw;
        }
        if (need_cwn_lr_decay) {
          if (info.near_r_len < 8 && seen_r.insert(rw).second) {
            info.near_r_ids[info.near_r_len++] = tables.CwnId(rw);
          }
        } else if (!r2_str.empty()) {
          break;
        }
      }
    }
    if (!r1_str.empty()) {
      info.r1_empty = false;
      info.r1_eos_id = tables.CwnId(r1_str);
      info.r2_eos_id = !r2_str.empty() ? tables.CwnId(r2_str) : tables.EOS();
    } else {
      info.r1_empty = true;
      info.r1_eos_id = tables.EOS();
      info.r2_eos_id = -1;
    }
    cwn_tail_memo[n1_idx] = info;
    cwn_tail_done[n1_idx] = 1;
    return cwn_tail_memo[n1_idx];
  }

 private:
  CwnTailInfo empty_cwn_tail_;
};

struct JasmineReranker::CharLpContext {
  const JasmineTables& tables;
  CallMemo& memo;
  absl::flat_hash_map<uint64_t, absl::flat_hash_map<uint64_t, std::vector<double>>>
      local_tail_char_memo;
  absl::flat_hash_map<uint64_t, std::vector<double>> local_eos_memo;

  CharLpContext(const JasmineTables& t, CallMemo& m) : tables(t), memo(m) {}

  absl::Span<const double> TailCharLps(const SurfCharLp& surf, int32_t a1_idx,
                                       int32_t a2_idx) {
    if (a1_idx < 0 && a2_idx < 0) return {};
    const uint64_t pair_key =
        (static_cast<uint64_t>(static_cast<uint32_t>(a1_idx)) << 32) |
        static_cast<uint32_t>(a2_idx);
    auto& inner = local_tail_char_memo[surf.tail_ctx_key];
    auto it = inner.find(pair_key);
    if (it != inner.end()) return it->second;
    auto vals = CharLogpIds(tables, surf.tail_ctx, memo.CharIdsOfWord(a1_idx),
                            memo.CharIdsOfWord(a2_idx));
    return inner.emplace(pair_key, std::move(vals)).first->second;
  }

  absl::Span<const double> EosTailLps(const SurfCharLp& surf) {
    auto it = local_eos_memo.find(surf.tail_ctx_key);
    if (it != local_eos_memo.end()) return it->second;
    auto vals = CharLogpIds(tables, surf.tail_ctx, memo.EosCharIdArr(), {});
    return local_eos_memo.emplace(surf.tail_ctx_key, std::move(vals))
        .first->second;
  }

  double WindowMean(const SurfCharLp& surf,
                    absl::Span<const double> tail) const {
    const size_t total_len = surf.lps.size() + tail.size();
    if (total_len == 0) return kNaN;
    double s = surf.sum;
    for (double v : tail) s += v;
    return s / static_cast<double>(total_len);
  }

  double WindowSum(const SurfCharLp& surf,
                   absl::Span<const double> tail) const {
    double s = surf.sum;
    for (double v : tail) s += v;
    return s;
  }
};

// ---- JasmineReranker static & setup methods ----

bool JasmineReranker::IsContent(absl::string_view w) {
  size_t cp_cnt = 0;
  bool has_kata = false;
  for (size_t i = 0; i < w.size();) {
    const uint32_t cp = DecodeNextCp(w, &i);
    if (cp >= 0x4E00 && cp <= 0x9FFF) return true;
    if (cp >= 0x30A0 && cp <= 0x30FF) has_kata = true;
    ++cp_cnt;
  }
  return cp_cnt >= 2 && has_kata;
}

bool JasmineReranker::IsContentCword(absl::string_view w) {
  if (w.empty()) return false;
  size_t cp_cnt = 0;
  bool has_kata = false;
  bool has_latin = false;
  for (size_t i = 0; i < w.size();) {
    const uint32_t cp = DecodeNextCp(w, &i);
    if (cp >= 0x4E00 && cp <= 0x9FFF) return true;
    if (cp >= 0x30A0 && cp <= 0x30FF) has_kata = true;
    if (IsAsciiLatin(cp)) has_latin = true;
    ++cp_cnt;
  }
  return cp_cnt >= 2 && (has_kata || has_latin);
}

absl::StatusOr<JasmineReranker> JasmineReranker::Create(
    const JasmineTables* tables, const LightGbmModel* model) {
  if (tables == nullptr || model == nullptr) {
    return absl::InvalidArgumentError("tables and model must be non-null");
  }
  static std::atomic<uint64_t> next_instance_id{1};
  JasmineReranker r(tables, model);
  r.instance_id_ = next_instance_id.fetch_add(1, std::memory_order_relaxed);
  const auto& fnames = model->feature_names();
  r.n_features_ = fnames.size();
  const auto& supported = SupportedFeatures();
  for (size_t i = 0; i < fnames.size(); ++i) {
    if (!supported.contains(fnames[i])) {
      return absl::InvalidArgumentError(
          absl::StrCat("Unsupported model feature: ", fnames[i]));
    }
    r.col_slot_.emplace(fnames[i], static_cast<int>(i));
  }

  auto has = [&](absl::string_view name) {
    return r.col_slot_.contains(name);
  };
  auto any_of = [&](std::initializer_list<absl::string_view> names) {
    for (auto n : names) {
      if (has(n)) return true;
    }
    return false;
  };
  auto any_prefix = [&](absl::string_view prefix) {
    for (const auto& kv : r.col_slot_) {
      if (absl::StartsWith(kv.first, prefix)) return true;
    }
    return false;
  };
  auto any_in = [&](const absl::flat_hash_set<std::string>& set) {
    for (const auto& kv : r.col_slot_) {
      if (set.contains(kv.first)) return true;
    }
    return false;
  };
  auto slot_of = [&](absl::string_view name) -> int {
    auto it = r.col_slot_.find(name);
    return (it == r.col_slot_.end()) ? -1 : it->second;
  };

  r.need_local_ = any_prefix("local.");
  r.need_cooc_ = any_in(CoocBaseCols());
  r.need_lnear_ = any_in(LnearBaseCols());
  r.need_right_ = any_in(RightBaseCols());
  r.need_vec_w2v_left_ =
      any_of({"vec_w2v.cos_mean", "vec_w2v.d_cos_mean", "vec_w2v.cos_max",
              "vec_w2v.d_cos_max"});
  r.need_vec_w2v_right_ =
      any_of({"vec_w2v.rcos_mean", "vec_w2v.d_rcos_mean", "vec_w2v.rcos_max",
              "vec_w2v.d_rcos_max"});
  r.need_vec_w2v_prev_ = any_of({"vec_w2v.cos_prev", "vec_w2v.d_cos_prev"});
  r.need_vec_w2v_next_ = any_of({"vec_w2v.cos_next", "vec_w2v.d_cos_next"});
  r.need_vec_w2v_ = r.need_vec_w2v_left_ || r.need_vec_w2v_right_ ||
                    r.need_vec_w2v_prev_ || r.need_vec_w2v_next_;
  r.need_ngram_ = any_in(NgramBaseCols());
  r.need_cngram_ = any_in(CngramBaseCols());
  r.need_rfar_ = any_in(RfarBaseCols());
  r.need_ralt_lp_ = any_of({"ralt.lp_max", "ralt.d_lp_max", "ralt.lp_gain"});
  r.need_ralt_clp_ =
      any_of({"ralt.clp_max", "ralt.d_clp_max", "ralt.clp_gain"});
  r.need_ralt_pmi_ =
      any_of({"ralt.pmi_max", "ralt.d_pmi_max", "ralt.pmi_gain"});
  r.need_ralt_cos_ =
      any_of({"ralt.cos_max", "ralt.d_cos_max", "ralt.cos_gain"});
  r.need_ralt_ = r.need_ralt_lp_ || r.need_ralt_clp_ || r.need_ralt_pmi_ ||
                 r.need_ralt_cos_;
  r.need_lag_ = has("lag.la_no_wcost");
  r.need_lr_n_ = has("lr.n_words");
  r.need_lr_pmi_ = any_in(LrPmiCols());
  r.need_lr_cos_ = any_in(LrCosBaseCols());
  r.need_cbnd_ = any_in(CbndBaseCols());
  r.need_mit_cand_end_ = any_of({"mozc.cand_end", "mozc.d_cand_end"});
  r.need_mit_cooc_ =
      any_of({"cooc.sppmi_max", "cooc.d_sppmi_max", "cooc.sppmi_mean",
              "cooc.d_sppmi_mean", "cooc.sppmi_decay_sum",
              "cooc.d_sppmi_decay_sum"});
  r.need_mit_lnear_ = any_of({"lnear.sppmi_max", "lnear.d_sppmi_max"});
  r.need_mit_right_ = any_of({"right.sppmi_max", "right.d_sppmi_max"});
  r.need_mit_rfar_ =
      any_of({"rfar.sppmi_max", "rfar.d_sppmi_max", "rfar.sppmi_mean",
              "rfar.d_sppmi_mean", "rfar.sppmi_decay_sum",
              "rfar.d_sppmi_decay_sum"});
  r.need_mit_pmi_ = r.need_mit_cooc_ || r.need_mit_lnear_ ||
                    r.need_mit_right_ || r.need_mit_rfar_;
  r.need_mit_ralt_sppmi_ =
      any_of({"ralt.sppmi_max", "ralt.d_sppmi_max", "ralt.sppmi_gain"});
  r.need_mit_ralt_clp_ =
      any_of({"ralt.clp_max_full", "ralt.d_clp_max_full", "ralt.clp_gain_z"});
  r.need_mit_ralt_wlp_ =
      any_of({"ralt.wlp_max", "ralt.d_wlp_max", "ralt.lp_max_eos",
              "ralt.d_lp_max_eos", "ralt.lp_gain_z"});
  r.need_mit_ng_safe_c_ = any_of({"ngram.lp_c_safe", "ngram.lp_c_safe_minus_d0"});
  r.need_mit_ng_safe_n2_ =
      any_of({"ngram.lp_mean_safe", "ngram.d_lp_mean_safe",
              "ngram.lp_chain_eos", "ngram.d_lp_chain_eos"});
  r.need_mit_ng_safe_n1_ =
      r.need_mit_ng_safe_n2_ ||
      any_of({"ngram.lp_n1_eos", "ngram.d_lp_n1_eos", "ngram.log_tri_n1_eos",
              "ngram.d_log_tri_n1_eos"});
  r.need_mit_ng_ = r.need_mit_ralt_sppmi_ || r.need_mit_ralt_clp_ ||
                   r.need_mit_ralt_wlp_ || r.need_mit_ng_safe_c_ ||
                   r.need_mit_ng_safe_n1_;
  r.need_mit_cng_ = any_in(MitCngCols());
  r.need_mit_lrp_ = any_in(MitLrpCols());
  r.need_mit_cb_ = any_in(MitCbCols());
  r.need_mit_w2v_ralt_ = has("ralt.cos_gain_z");
  r.need_mit_w2v_dist_mean_ = any_of({"lr.cos_mean", "lr.d_cos_mean"});
  r.need_mit_w2v_dist_decay_ =
      any_of({"lr.cos_decay_mean", "lr.d_cos_decay_mean"});
  r.need_mit_w2v_dist_ = r.need_mit_w2v_dist_mean_ || r.need_mit_w2v_dist_decay_;
  r.need_mit_w2v_near_ = any_of({"lr.cos_near", "lr.d_cos_near"});
  r.need_mit_w2v_ =
      r.need_mit_w2v_ralt_ || r.need_mit_w2v_dist_ || r.need_mit_w2v_near_;
  r.need_cwn_ = any_prefix("cwn.");
  r.need_cwn_lr_decay_ =
      any_of({"cwn.lr_dir_sppmi_decay", "cwn.d_lr_dir_sppmi_decay"});
  r.need_cwn_ralt_lp_ =
      any_of({"cwn.ralt_lp_max", "cwn.d_ralt_lp_max", "cwn.ralt_lp_gain"});
  r.need_cwn_ralt_sppmi_ = any_of(
      {"cwn.ralt_sppmi_max", "cwn.d_ralt_sppmi_max", "cwn.ralt_sppmi_gain"});
  r.need_cwn_r2_ = any_of({"cwn.chain_lp_mean", "cwn.d_chain_lp_mean",
                           "cwn.ctx_pll", "cwn.d_ctx_pll"});
  r.need_ctype_ = any_prefix("ctype.");
  r.need_w2v_out_ = any_in(W2vOutCols());
  r.need_w2v_io_ = any_in(W2vIoCols());
  r.need_w2v_id_ = any_in(W2vIdCols());
  r.need_w2v2_pool_ = any_of(
      {"lr.coso_max", "lr.d_coso_max", "lr.coso_top2_sum", "lr.d_coso_top2_sum",
       "lr.coso_pos_sum", "lr.d_coso_pos_sum", "lr.cosio_max", "lr.d_cosio_max",
       "lr.cosio_top2_sum", "lr.d_cosio_top2_sum", "lr.cosio_pos_sum",
       "lr.d_cosio_pos_sum", "lr.dotio_max", "lr.d_dotio_max",
       "lr.dotio_top2_sum", "lr.d_dotio_top2_sum", "lr.dotio_pos_sum",
       "lr.d_dotio_pos_sum"});
  r.need_w2v2_dist_ = any_of(
      {"lr.coso_mean", "lr.d_coso_mean", "lr.coso_decay_mean",
       "lr.d_coso_decay_mean", "lr.cosio_mean", "lr.d_cosio_mean",
       "lr.cosio_decay_mean", "lr.d_cosio_decay_mean", "lr.dotio_mean",
       "lr.d_dotio_mean", "lr.dotio_decay_mean", "lr.d_dotio_decay_mean"});

  // Part A / Part B split and LightGBM L2 PartialPlan.
  std::vector<uint8_t> part_b_mask(r.n_features_, 0);
  for (size_t idx = 0; idx < r.n_features_; ++idx) {
    if (IsPartBFeature(fnames[idx])) {
      part_b_mask[idx] = 1;
      r.part_b_cols_.push_back(static_cast<int>(idx));
    } else {
      r.part_a_cols_.push_back(static_cast<int>(idx));
    }
  }
  r.partial_plan_ = model->CompilePartialPlan(part_b_mask);

  r.slot_la_gap_ = slot_of("mozc.la_gap");
  r.slot_same_span_ = slot_of("mozc.same_span");
  r.slot_n_cands_ = slot_of("mozc.n_cands");
  r.slot_lag_la_no_wcost_ = slot_of("lag.la_no_wcost");
  r.slot_lr_d_pmi_max_zero_ = slot_of("lr.d_pmi_max_zero");

  // Build raw-slot mapping and direct/diff assembly plans.
  auto ensure_raw = [&](absl::string_view raw_name) -> int {
    auto it = r.raw_slot_.find(raw_name);
    if (it != r.raw_slot_.end()) return it->second;
    const int id = static_cast<int>(r.raw_slot_.size());
    r.raw_slot_.emplace(std::string(raw_name), id);
    return id;
  };
  for (size_t f_idx = 0; f_idx < fnames.size(); ++f_idx) {
    const std::string& feat_name = fnames[f_idx];
    const int dst = static_cast<int>(f_idx);
    if (feat_name == "mozc.la_gap" || feat_name == "mozc.same_span" ||
        feat_name == "mozc.n_cands" || feat_name == "lag.la_no_wcost") {
      continue;
    }
    if (feat_name == "lr.d_pmi_max_zero") {
      ensure_raw("lr.pmi_max");
      continue;
    }
    if (feat_name == "ngram.lp_c_minus_d0") {
      r.diff_raw_src_.push_back(ensure_raw("ngram.lp_c"));
      r.diff_feat_dst_.push_back(dst);
      continue;
    }
    if (feat_name == "ngram.lp_c_safe_minus_d0") {
      r.diff_raw_src_.push_back(ensure_raw("ngram.lp_c_safe"));
      r.diff_feat_dst_.push_back(dst);
      continue;
    }
    if (feat_name == "ctype.d_kanji") {
      r.diff_raw_src_.push_back(ensure_raw("ctype._kanji"));
      r.diff_feat_dst_.push_back(dst);
      continue;
    }
    if (feat_name == "ctype.d_kata") {
      r.diff_raw_src_.push_back(ensure_raw("ctype._kata"));
      r.diff_feat_dst_.push_back(dst);
      continue;
    }
    if (feat_name == "ctype.d_hira") {
      r.diff_raw_src_.push_back(ensure_raw("ctype._hira"));
      r.diff_feat_dst_.push_back(dst);
      continue;
    }
    const size_t d_pos = feat_name.find(".d_");
    if (d_pos != std::string::npos) {
      std::string raw_name =
          absl::StrCat(absl::string_view(feat_name).substr(0, d_pos), ".",
                       absl::string_view(feat_name).substr(d_pos + 3));
      r.diff_raw_src_.push_back(ensure_raw(raw_name));
      r.diff_feat_dst_.push_back(dst);
    } else {
      r.direct_raw_src_.push_back(ensure_raw(feat_name));
      r.direct_feat_dst_.push_back(dst);
    }
  }
  r.n_raw_slots_ = r.raw_slot_.size();
  r.raw_slot_lr_pmi_max_ = r.FindRawSlot("lr.pmi_max");
  return r;
}

int JasmineReranker::FindRawSlot(absl::string_view raw_name) const {
  auto it = raw_slot_.find(raw_name);
  return (it == raw_slot_.end()) ? -1 : it->second;
}

void JasmineReranker::WriteRaw(absl::Span<CandEntry* const> entries,
                               absl::Span<const int> idxs,
                               absl::string_view raw_name,
                               absl::Span<const double> vals) const {
  const int slot = FindRawSlot(raw_name);
  if (slot < 0) return;
  for (size_t u = 0; u < idxs.size(); ++u) {
    entries[idxs[u]]->raw[slot] = vals[u];
  }
}

std::vector<std::string> JasmineReranker::Segment(
    absl::string_view text) const {
  const auto cps = DecodeUtf8CodePoints(text);
  const size_t n = cps.size();
  if (n == 0) return {};
  constexpr double kInf = 1e18;
  std::vector<double> dp(n + 1, kInf);
  std::vector<int> prev(n + 1, -1);
  dp[0] = 0.0;
  const double unk_cost = tables_->UnkSegCost();
  for (size_t i = 0; i < n; ++i) {
    if (dp[i] >= kInf) continue;
    const size_t lim = std::min(n, i + static_cast<size_t>(kSegMaxLen));
    for (size_t j = i + 1; j <= lim; ++j) {
      std::string sub = SliceCodePointsUtf8(cps, i, j - i);
      const double c = tables_->SegCostOrNaN(sub);
      if (!std::isnan(c) && dp[i] + c < dp[j]) {
        dp[j] = dp[i] + c;
        prev[j] = static_cast<int>(i);
      }
    }
    if (dp[i] + unk_cost < dp[i + 1]) {
      dp[i + 1] = dp[i] + unk_cost;
      prev[i + 1] = static_cast<int>(i);
    }
  }
  std::vector<std::string> out;
  for (size_t cur = n; cur > 0;) {
    const int p = prev[cur];
    if (p < 0) {
      out.push_back(SliceCodePointsUtf8(cps, cur - 1, 1));
      --cur;
    } else {
      out.push_back(SliceCodePointsUtf8(cps, static_cast<size_t>(p),
                                        cur - static_cast<size_t>(p)));
      cur = static_cast<size_t>(p);
    }
  }
  std::reverse(out.begin(), out.end());
  return out;
}

std::vector<std::string> JasmineReranker::SegmentCwords(
    absl::string_view text) const {
  if (!tables_->has_cwn() || text.empty()) return {};
  const auto cps = DecodeUtf8CodePoints(text);
  const size_t n = cps.size();
  if (n == 0) return {};
  const double tot = static_cast<double>(tables_->cwn_total());
  constexpr double kInf = 1e18;
  std::vector<double> dp(n + 1, kInf);
  std::vector<int> prev(n + 1, -1);
  std::vector<bool> matched(n + 1, false);
  dp[0] = 0.0;
  for (size_t i = 0; i < n; ++i) {
    if (dp[i] >= kInf) continue;
    if (dp[i] + 15.0 < dp[i + 1]) {
      dp[i + 1] = dp[i] + 15.0;
      prev[i + 1] = static_cast<int>(i);
      matched[i + 1] = false;
    }
    const size_t lim = std::min(n, i + static_cast<size_t>(kCwordSegMaxLen));
    for (size_t j = i + 1; j <= lim; ++j) {
      std::string sub = NormWord(SliceCodePointsUtf8(cps, i, j - i));
      if (!IsContentCword(sub)) continue;
      const int32_t id = tables_->CwnId(sub);
      if (id < 0) continue;
      const int64_t cnt = tables_->Cwn1Count(id);
      if (cnt <= 0) continue;
      double cost =
          (tot > 0.0) ? -std::log(static_cast<double>(cnt) / tot) : 10.0;
      cost -= 1.0 * static_cast<double>(j - i);
      if (dp[i] + cost < dp[j]) {
        dp[j] = dp[i] + cost;
        prev[j] = static_cast<int>(i);
        matched[j] = true;
      }
    }
  }
  std::vector<std::string> out;
  for (size_t cur = n; cur > 0;) {
    const int p = prev[cur];
    if (p < 0) {
      --cur;
      continue;
    }
    if (matched[cur]) {
      out.push_back(NormWord(SliceCodePointsUtf8(
          cps, static_cast<size_t>(p), cur - static_cast<size_t>(p))));
    }
    cur = static_cast<size_t>(p);
  }
  std::reverse(out.begin(), out.end());
  return out;
}

void JasmineReranker::SegmentLeftCached(
    absl::string_view left, RerankerSessionCache* cache,
    std::vector<std::string>* left_words,
    std::vector<std::string>* left_cwords) const {
  if (cache == nullptr) {
    *left_words = Segment(left);
    if (need_cwn_) {
      *left_cwords = SegmentCwords(left);
    } else {
      left_cwords->clear();
    }
    return;
  }
  auto& impl = cache->EnsureImpl();
  if (impl.left_initialized && impl.last_left == left &&
      impl.bound_reranker_id == instance_id_) {
    *left_words = impl.left_words;
    if (need_cwn_) {
      *left_cwords = impl.left_cwords;
    } else {
      left_cwords->clear();
    }
    return;
  }
  impl.last_left.assign(left.data(), left.size());
  impl.left_words = Segment(left);
  if (need_cwn_) {
    impl.left_cwords = SegmentCwords(left);
  } else {
    impl.left_cwords.clear();
  }
  impl.left_initialized = true;
  *left_words = impl.left_words;
  *left_cwords = impl.left_cwords;
}

// ---- Fast CSR backward Viterbi DP with rid/lid double grouping ----

JasmineReranker::DpResult JasmineReranker::ComputeBackwardViterbi(
    int32_t n, absl::Span<const Word> words, const ConnectionCostFn& connection,
    RerankerSessionCache* cache) const {
  const int32_t size = static_cast<int32_t>(words.size());
  std::vector<int32_t> start_off(static_cast<size_t>(n) + 2, 0);
  std::vector<int32_t> end_off(static_cast<size_t>(n) + 2, 0);
  int32_t valid_word_count = 0;
  for (int32_t i = 0; i < size; ++i) {
    const Word& w = words[i];
    if (w.start >= 0 && w.len > 0 && w.start + w.len <= n) {
      ++start_off[w.start + 1];
      ++end_off[w.start + w.len + 1];
      ++valid_word_count;
    }
  }
  for (int32_t p = 1; p <= n + 1; ++p) {
    start_off[p] += start_off[p - 1];
    end_off[p] += end_off[p - 1];
  }
  std::vector<int32_t> start_ids(static_cast<size_t>(valid_word_count));
  std::vector<int32_t> end_ids(static_cast<size_t>(valid_word_count));
  std::vector<int32_t> start_cursor = start_off;
  std::vector<int32_t> end_cursor = end_off;
  for (int32_t i = 0; i < size; ++i) {
    const Word& w = words[i];
    if (w.start >= 0 && w.len > 0 && w.start + w.len <= n) {
      start_ids[start_cursor[w.start]++] = i;
      end_ids[end_cursor[w.start + w.len]++] = i;
    }
  }

  constexpr int64_t kInf = std::numeric_limits<int64_t>::max();
  DpResult res;
  res.g.assign(static_cast<size_t>(size), kInf);
  res.next.assign(static_cast<size_t>(size), -1);

  BackwardDpScratch* dp = nullptr;
  if (cache != nullptr) {
    dp = &cache->EnsureImpl().dp;
  } else {
    thread_local BackwardDpScratch uncached_dp;
    dp = &uncached_dp;
  }

  int32_t* lid_stamp = dp->dp_lid_stamp.data();
  int32_t* lid_slot = dp->dp_lid_slot.data();
  int32_t* rid_stamp = dp->dp_rid_stamp.data();
  int64_t* rid_best = dp->dp_rid_best.data();
  int32_t* rid_arg = dp->dp_rid_arg.data();

  // e == n (EOS transition).
  if (n >= 1) {
    const int32_t e_lo = end_off[n];
    const int32_t e_hi = end_off[n + 1];
    if (e_lo < e_hi) {
      const int32_t stamp = dp->NextDpStamp();
      absl::flat_hash_map<int32_t, int64_t> overflow_rid;
      for (int32_t ei = e_lo; ei < e_hi; ++ei) {
        const int32_t i = end_ids[ei];
        const int32_t rid = words[i].rid;
        if (rid >= 0 && rid < kDpPosIdLimit) {
          if (rid_stamp[rid] != stamp) {
            rid_stamp[rid] = stamp;
            rid_best[rid] = static_cast<int64_t>(connection(rid, 0));
          }
          res.g[i] = rid_best[rid];
        } else {
          auto [it, inserted] = overflow_rid.try_emplace(rid, 0);
          if (inserted) it->second = static_cast<int64_t>(connection(rid, 0));
          res.g[i] = it->second;
        }
      }
    }
  }

  for (int32_t e = n - 1; e >= 1; --e) {
    const int32_t e_lo = end_off[e];
    const int32_t e_hi = end_off[e + 1];
    if (e_lo >= e_hi) continue;
    const int32_t s_lo = start_off[e];
    const int32_t s_hi = start_off[e + 1];
    if (s_lo >= s_hi) continue;

    const int32_t stamp = dp->NextDpStamp();
    dp->dp_rep_lid.clear();
    dp->dp_rep_tail.clear();
    dp->dp_rep_idx.clear();
    absl::flat_hash_map<int32_t, int32_t> overflow_lid;

    for (int32_t si = s_lo; si < s_hi; ++si) {
      const int32_t j = start_ids[si];
      const int64_t gj = res.g[j];
      if (gj == kInf) continue;
      const Word& wj = words[j];
      const int32_t lid = wj.lid;
      const int64_t tail = static_cast<int64_t>(wj.cost) + gj;
      if (lid >= 0 && lid < kDpPosIdLimit) {
        if (lid_stamp[lid] == stamp) {
          const int32_t slot = lid_slot[lid];
          if (tail < dp->dp_rep_tail[slot]) {
            dp->dp_rep_tail[slot] = tail;
            dp->dp_rep_idx[slot] = j;
          }
          continue;
        }
        const int32_t slot = static_cast<int32_t>(dp->dp_rep_lid.size());
        lid_stamp[lid] = stamp;
        lid_slot[lid] = slot;
        dp->dp_rep_lid.push_back(lid);
        dp->dp_rep_tail.push_back(tail);
        dp->dp_rep_idx.push_back(j);
      } else {
        auto it = overflow_lid.find(lid);
        if (it != overflow_lid.end()) {
          const int32_t slot = it->second;
          if (tail < dp->dp_rep_tail[slot]) {
            dp->dp_rep_tail[slot] = tail;
            dp->dp_rep_idx[slot] = j;
          }
          continue;
        }
        const int32_t slot = static_cast<int32_t>(dp->dp_rep_lid.size());
        overflow_lid.emplace(lid, slot);
        dp->dp_rep_lid.push_back(lid);
        dp->dp_rep_tail.push_back(tail);
        dp->dp_rep_idx.push_back(j);
      }
    }
    const size_t n_reps = dp->dp_rep_lid.size();
    if (n_reps == 0) continue;

    const int32_t* rep_lid = dp->dp_rep_lid.data();
    const int64_t* rep_tail = dp->dp_rep_tail.data();
    const int32_t* rep_idx = dp->dp_rep_idx.data();
    absl::flat_hash_map<int32_t, std::pair<int64_t, int32_t>> overflow_rid;

    for (int32_t ei = e_lo; ei < e_hi; ++ei) {
      const int32_t i = end_ids[ei];
      const int32_t rid = words[i].rid;
      if (rid >= 0 && rid < kDpPosIdLimit) {
        if (rid_stamp[rid] != stamp) {
          int64_t best = kInf;
          int32_t arg = -1;
          for (size_t u = 0; u < n_reps; ++u) {
            const int64_t c =
                static_cast<int64_t>(connection(rid, rep_lid[u])) + rep_tail[u];
            const int32_t idx = rep_idx[u];
            if (c < best || (c == best && idx < arg)) {
              best = c;
              arg = idx;
            }
          }
          rid_stamp[rid] = stamp;
          rid_best[rid] = best;
          rid_arg[rid] = arg;
        }
        res.g[i] = rid_best[rid];
        res.next[i] = rid_arg[rid];
      } else {
        auto it = overflow_rid.find(rid);
        if (it == overflow_rid.end()) {
          int64_t best = kInf;
          int32_t arg = -1;
          for (size_t u = 0; u < n_reps; ++u) {
            const int64_t c =
                static_cast<int64_t>(connection(rid, rep_lid[u])) + rep_tail[u];
            const int32_t idx = rep_idx[u];
            if (c < best || (c == best && idx < arg)) {
              best = c;
              arg = idx;
            }
          }
          it = overflow_rid.emplace(rid, std::make_pair(best, arg)).first;
        }
        res.g[i] = it->second.first;
        res.next[i] = it->second.second;
      }
    }
  }

  res.valid_by_start.resize(static_cast<size_t>(n) + 1);
  for (int32_t p = 0; p <= n; ++p) {
    const int32_t lo = start_off[p];
    const int32_t hi = start_off[p + 1];
    auto& dst = res.valid_by_start[p];
    dst.reserve(static_cast<size_t>(hi - lo));
    for (int32_t si = lo; si < hi; ++si) {
      const int32_t id = start_ids[si];
      if (res.g[id] != kInf) dst.push_back(id);
    }
  }
  return res;
}

// ---- Feature assembly & L1/L2 LightGBM evaluation ----

void JasmineReranker::AssembleFeatures(absl::Span<CandEntry* const> entries,
                                       absl::Span<const Cand> cands, size_t d0,
                                       bool lrctx_empty,
                                       std::vector<double>* out_flat) const {
  const size_t k = cands.size();
  const size_t stride = n_features_;
  out_flat->assign(k * stride, 0.0);
  double* flat = out_flat->data();

  const double* raw_d0 = entries[d0]->raw.data();
  const int* d_src = direct_raw_src_.data();
  const int* d_dst = direct_feat_dst_.data();
  const size_t n_direct = direct_raw_src_.size();
  const int* f_src = diff_raw_src_.data();
  const int* f_dst = diff_feat_dst_.data();
  const size_t n_diff = diff_raw_src_.size();

  const int64_t la_d0 = cands[d0].la;
  const double la_d0_d = static_cast<double>(la_d0);
  const int32_t len_d0 = cands[d0].read_len;
  const int32_t cost_d0 = cands[d0].cost;
  const double k_d = static_cast<double>(k);

  const double d0_pmi_max_nz =
      (slot_lr_d_pmi_max_zero_ >= 0 && !lrctx_empty && raw_slot_lr_pmi_max_ >= 0)
          ? Nz(raw_d0[raw_slot_lr_pmi_max_])
          : 0.0;

  for (size_t i = 0; i < k; ++i) {
    double* row = flat + i * stride;
    const double* raw = entries[i]->raw.data();
    for (size_t u = 0; u < n_direct; ++u) row[d_dst[u]] = raw[d_src[u]];
    for (size_t u = 0; u < n_diff; ++u) {
      const int s = f_src[u];
      row[f_dst[u]] = raw[s] - raw_d0[s];
    }
    const Cand& c = cands[i];
    if (slot_la_gap_ >= 0) {
      row[slot_la_gap_] = static_cast<double>(c.la) - la_d0_d;
    }
    if (slot_same_span_ >= 0) {
      row[slot_same_span_] = (c.read_len == len_d0) ? 1.0 : 0.0;
    }
    if (slot_n_cands_ >= 0) {
      row[slot_n_cands_] = k_d;
    }
    if (slot_lag_la_no_wcost_ >= 0) {
      row[slot_lag_la_no_wcost_] = static_cast<double>(c.la - la_d0) -
                                   static_cast<double>(c.cost - cost_d0);
    }
    if (slot_lr_d_pmi_max_zero_ >= 0) {
      row[slot_lr_d_pmi_max_zero_] =
          lrctx_empty ? kNaN : (Nz(raw[raw_slot_lr_pmi_max_]) - d0_pmi_max_nz);
    }
    // Training features are fed to LightGBM as float32.
    for (size_t col = 0; col < stride; ++col) {
      row[col] = static_cast<double>(static_cast<float>(row[col]));
    }
  }
}

void JasmineReranker::EvalLgbmPerCandidate(absl::Span<CandEntry* const> entries,
                                           const double* xs_flat,
                                           double* score_buf, bool use_cache,
                                           RerankerSessionCache* cache) const {
  const size_t k = entries.size();
  const size_t stride = n_features_;
  auto* stats = (cache != nullptr) ? &cache->EnsureImpl().stats : nullptr;

  if (!use_cache) {
    model_->RawScoresFlat(xs_flat, stride, k, score_buf);
    if (stats != nullptr) {
      stats->cand_total += k;
      stats->full_evals += k;
    }
    return;
  }

  int resume_idxs[kMaxCandidates];
  int full_idxs[kMaxCandidates];
  int8_t* resumes_mut[kMaxCandidates] = {};
  const int8_t* resumes_const[kMaxCandidates] = {};
  size_t n_resume = 0;
  size_t n_full = 0;
  size_t n_l1 = 0;

  const bool has_plan = partial_plan_.has_value();
  const size_t n_trees = model_->tree_count();

  for (size_t i = 0; i < k; ++i) {
    CandEntry* e = entries[i];
    const double* row = xs_flat + i * stride;
    if (e->has_last_eval) {
      const double* prev_row = e->last_x.data();
      bool part_a_same = true;
      for (int col : part_a_cols_) {
        if (!SameDoubleVal(row[col], prev_row[col])) {
          part_a_same = false;
          break;
        }
      }
      if (part_a_same) {
        bool part_b_same = true;
        for (int col : part_b_cols_) {
          if (!SameDoubleVal(row[col], prev_row[col])) {
            part_b_same = false;
            break;
          }
        }
        if (part_b_same) {
          score_buf[i] = e->last_score;
          ++n_l1;
          continue;
        }
        if (has_plan && e->lgbm_resume.size() == n_trees) {
          resumes_const[i] = e->lgbm_resume.data();
          resume_idxs[n_resume++] = static_cast<int>(i);
          continue;
        }
      }
    }
    if (has_plan) {
      if (e->lgbm_resume.size() != n_trees) {
        e->lgbm_resume.resize(n_trees);
      }
      resumes_mut[i] = e->lgbm_resume.data();
    }
    full_idxs[n_full++] = static_cast<int>(i);
  }

  if (stats != nullptr) {
    stats->cand_total += k;
    stats->l1_hits += n_l1;
    stats->l2_hits += n_resume;
    stats->full_evals += n_full;
  }

  if (n_resume > 0) {
    model_->RawScoresFromResumeBatch(xs_flat, stride, resume_idxs, n_resume,
                                     resumes_const, score_buf);
  }
  if (n_full > 0) {
    if (has_plan) {
      model_->RawScoresAndRecordBatch(xs_flat, stride, full_idxs, n_full,
                                      *partial_plan_, resumes_mut, score_buf);
    } else {
      model_->RawScoresBatch(xs_flat, stride, full_idxs, n_full, score_buf);
    }
  }
  for (size_t m = 0; m < n_resume; ++m) {
    const int idx = resume_idxs[m];
    CandEntry* e = entries[idx];
    e->last_score = score_buf[idx];
    std::memcpy(e->last_x.data(), xs_flat + static_cast<size_t>(idx) * stride,
                stride * sizeof(double));
    e->has_last_eval = true;
  }
  for (size_t m = 0; m < n_full; ++m) {
    const int idx = full_idxs[m];
    CandEntry* e = entries[idx];
    e->last_score = score_buf[idx];
    std::memcpy(e->last_x.data(), xs_flat + static_cast<size_t>(idx) * stride,
                stride * sizeof(double));
    e->has_last_eval = true;
  }
}

namespace {

std::vector<std::string> BuildLrCtx(absl::Span<const std::string> ctx,
                                    absl::Span<const std::string> prefix_ctx,
                                    absl::Span<const std::string> d0_rest) {
  std::vector<std::string> lctx(ctx.begin(), ctx.end());
  for (const auto& w : prefix_ctx) {
    if (std::find(lctx.begin(), lctx.end(), w) == lctx.end()) {
      lctx.push_back(w);
    }
  }
  if (static_cast<int>(lctx.size()) > JasmineReranker::kMaxContext) {
    lctx.erase(lctx.begin(), lctx.end() - JasmineReranker::kMaxContext);
  }
  std::vector<std::string> rctx_d0;
  for (const auto& w : d0_rest) {
    if (JasmineReranker::IsContent(w) &&
        std::find(rctx_d0.begin(), rctx_d0.end(), w) == rctx_d0.end()) {
      rctx_d0.push_back(w);
      if (static_cast<int>(rctx_d0.size()) == JasmineReranker::kMaxContext) {
        break;
      }
    }
  }
  std::vector<std::string> out = std::move(lctx);
  for (const auto& w : rctx_d0) {
    if (std::find(out.begin(), out.end(), w) == out.end()) out.push_back(w);
  }
  return out;
}

void BuildLrDistPool(absl::Span<const std::string> ctx,
                     absl::Span<const std::string> prefix_ctx,
                     absl::Span<const std::string> d0_rest,
                     std::vector<std::string>* lr_words,
                     std::vector<double>* lr_w) {
  lr_words->clear();
  lr_w->clear();
  std::vector<absl::string_view> left_all;
  left_all.reserve(ctx.size() + prefix_ctx.size());
  for (const auto& w : ctx) left_all.push_back(w);
  for (const auto& w : prefix_ctx) left_all.push_back(w);

  absl::flat_hash_map<std::string, int> dist_map;
  int l_cnt = 0;
  for (size_t i = left_all.size(); i > 0; --i) {
    absl::string_view w = left_all[i - 1];
    if (dist_map.contains(w)) continue;
    ++l_cnt;
    std::string ws(w);
    dist_map.emplace(ws, l_cnt);
    lr_words->push_back(std::move(ws));
    if (l_cnt == JasmineReranker::kMaxContext) break;
  }
  absl::flat_hash_set<std::string> seen_r;
  int r_cnt = 0;
  for (const auto& w : d0_rest) {
    if (!JasmineReranker::IsContent(w) || !seen_r.insert(w).second) continue;
    ++r_cnt;
    auto it = dist_map.find(w);
    if (it != dist_map.end()) {
      if (r_cnt < it->second) it->second = r_cnt;
      continue;
    }
    dist_map.emplace(w, r_cnt);
    lr_words->push_back(w);
    if (r_cnt == JasmineReranker::kMaxContext) break;
  }
  lr_w->resize(lr_words->size());
  for (size_t x = 0; x < lr_words->size(); ++x) {
    (*lr_w)[x] = 1.0 / std::sqrt(static_cast<double>(dist_map[(*lr_words)[x]]));
  }
}

struct DecisionCacheAbortGuard {
  RerankerSessionCache* cache = nullptr;
  bool armed = false;
  ~DecisionCacheAbortGuard() {
    if (armed && cache != nullptr) {
      cache->ClearDecisionCache();
    }
  }
};

}  // namespace

JasmineReranker::ConversionResult JasmineReranker::ConvertDetailed(
    absl::string_view left, int32_t reading_span_len,
    absl::Span<const Word> words, const ConnectionCostFn& connection,
    size_t n_best, bool collect_decisions, RerankerSessionCache* cache,
    const TraceFn& trace) const {
  ConversionResult result;
  const int32_t n = reading_span_len;
  const int32_t size = static_cast<int32_t>(words.size());
  if (n <= 0 || size == 0 || n_best == 0) return result;

  const bool use_cache = (cache != nullptr && cache->decision_cache_enabled());
  if (cache != nullptr) {
    auto& impl = cache->EnsureImpl();
    if (impl.bound_reranker_id != instance_id_) {
      impl.ClearAll();
      impl.bound_reranker_id = instance_id_;
    }
  }

  DpResult dp = ComputeBackwardViterbi(n, words, connection, cache);
  const auto& g = dp.g;
  const auto& next = dp.next;
  const auto& valid_by_start = dp.valid_by_start;

  auto la = [&](int32_t r, int32_t i) -> int64_t {
    return static_cast<int64_t>(connection(r, words[i].lid)) +
           static_cast<int64_t>(words[i].cost) + g[i];
  };

  std::vector<int32_t> sort_ids;
  std::vector<int64_t> sort_las;
  auto sort_by_la_stable = [&](const std::vector<int32_t>& src, int32_t r) {
    const size_t m = src.size();
    sort_ids.assign(src.begin(), src.end());
    sort_las.resize(m);
    for (size_t i = 0; i < m; ++i) sort_las[i] = la(r, sort_ids[i]);
    for (size_t a = 1; a < m; ++a) {
      const int32_t id = sort_ids[a];
      const int64_t lv = sort_las[a];
      size_t b = a;
      while (b > 0 && sort_las[b - 1] > lv) {
        sort_ids[b] = sort_ids[b - 1];
        sort_las[b] = sort_las[b - 1];
        --b;
      }
      sort_ids[b] = id;
      sort_las[b] = lv;
    }
  };

  absl::flat_hash_map<uint64_t, AltsEntry> alts_cache;
  auto get_alts = [&](int32_t end_pos, int32_t rid) -> const AltsEntry& {
    static const AltsEntry* kEmptyAlts = new AltsEntry();
    if (end_pos >= n) return *kEmptyAlts;
    const uint64_t key =
        (static_cast<uint64_t>(static_cast<uint32_t>(end_pos)) << 32) |
        static_cast<uint32_t>(rid);
    auto it = alts_cache.find(key);
    if (it != alts_cache.end()) return it->second;
    const auto& valid = valid_by_start[end_pos];
    if (valid.empty()) {
      return alts_cache.emplace(key, AltsEntry{}).first->second;
    }
    sort_by_la_stable(valid, rid);
    AltsEntry entry;
    entry.pairs.reserve(kRightAlternatives);
    entry.first_idxs.reserve(kRightAlternatives);
    entry.second_idxs.reserve(kRightAlternatives);
    for (int32_t a : sort_ids) {
      const int32_t nx = next[a];
      std::pair<std::string, std::string> p{
          words[a].surface, (nx >= 0) ? words[nx].surface : std::string()};
      if (std::find(entry.pairs.begin(), entry.pairs.end(), p) ==
          entry.pairs.end()) {
        entry.pairs.push_back(std::move(p));
        entry.first_idxs.push_back(a);
        entry.second_idxs.push_back(nx);
        if (static_cast<int>(entry.pairs.size()) >= kRightAlternatives) break;
      }
    }
    return alts_cache.emplace(key, std::move(entry)).first->second;
  };

  auto candidates = [&](int32_t prev, int32_t pos) -> std::vector<Cand> {
    const auto& valid = valid_by_start[pos];
    if (valid.empty()) return {};
    const int32_t r = (prev < 0) ? 0 : words[prev].rid;
    sort_by_la_stable(valid, r);
    const size_t lim =
        std::min<size_t>(sort_ids.size(), static_cast<size_t>(kMaxCandidates));
    int32_t top_ids[kMaxCandidates];
    int64_t top_las[kMaxCandidates];
    for (size_t idx = 0; idx < lim; ++idx) {
      top_ids[idx] = sort_ids[idx];
      top_las[idx] = sort_las[idx];
    }
    std::vector<Cand> out;
    out.reserve(lim);
    for (size_t idx = 0; idx < lim; ++idx) {
      const int32_t i = top_ids[idx];
      const Word& w = words[i];
      Cand c;
      c.word = i;
      c.la = top_las[idx];
      c.surface = w.surface;
      c.start = w.start;
      c.len = w.len;
      c.read_len = (w.read_cp_len > 0) ? w.read_cp_len : w.len;
      c.cost = w.cost;
      const int32_t n1 = next[i];
      const int32_t n2 = (n1 >= 0) ? next[n1] : -1;
      c.n1_idx = n1;
      c.n2_idx = n2;
      if (n1 >= 0) c.n1 = words[n1].surface;
      if (n2 >= 0) c.n2 = words[n2].surface;
      const AltsEntry& ae = get_alts(w.start + w.len, w.rid);
      c.alts = ae.pairs;
      c.alt_first_idxs = ae.first_idxs;
      c.alt_second_idxs = ae.second_idxs;
      out.push_back(std::move(c));
    }
    return out;
  };

  auto follow = [&](int32_t i) -> std::vector<int32_t> {
    std::vector<int32_t> out;
    for (int32_t k = i; k >= 0; k = next[k]) out.push_back(k);
    return out;
  };

  auto first = candidates(-1, 0);
  if (first.empty()) return result;
  std::vector<int32_t> path = follow(first[0].word);

  std::vector<std::string> left_words;
  std::vector<std::string> left_cwords;
  SegmentLeftCached(left, cache, &left_words, &left_cwords);

  std::vector<std::string> ctx;
  for (const auto& w : left_words) {
    if (IsContent(w)) ctx.push_back(w);
  }
  if (static_cast<int>(ctx.size()) > kMaxContext) {
    ctx.erase(ctx.begin(), ctx.end() - kMaxContext);
  }

  if (use_cache) {
    auto& impl = cache->EnsureImpl();
    if (!impl.decision_cache_left_valid || impl.decision_cache_left != left) {
      impl.ClearPosCache();
      impl.decision_cache_left.assign(left.data(), left.size());
      impl.decision_cache_left_valid = true;
    }
  }

  const bool need_rctxs_global = need_vec_w2v_right_ || need_rfar_ ||
                                 need_mit_rfar_ || need_w2v_out_ ||
                                 need_w2v_io_ || need_w2v_id_;
  const bool need_lr_pool_global =
      need_lr_n_ || need_lr_pmi_ || (tables_->has_vec_in() && need_lr_cos_) ||
      (tables_->has_vec_out() && need_w2v2_pool_);
  const bool need_lr_dist_global =
      need_mit_lrp_ || (tables_->has_vec_in() && need_mit_w2v_dist_) ||
      (tables_->has_vec_out() && need_w2v2_dist_);
  const bool need_cbnd_global = need_cbnd_ || need_mit_cb_;
  const bool need_cwn_global = tables_->has_cwn() && need_cwn_;

  CallMemo memo(*tables_, words, next, need_cwn_lr_decay_);
  std::vector<double> feat_flat;
  feat_flat.reserve(static_cast<size_t>(kMaxCandidates) * n_features_);
  double score_buf[kMaxCandidates];

  // Clear decision cache automatically if any abnormal exit occurs mid-loop.
  DecisionCacheAbortGuard abort_guard{use_cache ? cache : nullptr, use_cache};

  struct AltCandidate {
    double margin = 0.0;
    int64_t la_gap = 0;
    std::vector<int32_t> path;
  };
  std::vector<AltCandidate> one_edit_alts;

  size_t j = 0;
  while (j < path.size()) {
    const int32_t prev = (j > 0) ? path[j - 1] : -1;
    const int32_t pos =
        (prev >= 0) ? (words[prev].start + words[prev].len) : 0;
    std::vector<Cand> cands_storage;
    absl::Span<const Cand> cands;
    if (j == 0) {
      cands = first;
    } else {
      cands_storage = candidates(prev, pos);
      cands = cands_storage;
    }
    if (cands.size() >= 2) {
      const size_t k_cands = cands.size();
      std::vector<std::string> head_surfaces;
      head_surfaces.reserve(j);
      std::vector<std::string> prefix_ctx;
      for (size_t u = 0; u < j; ++u) {
        const std::string& surf = words[path[u]].surface;
        head_surfaces.push_back(surf);
        if (IsContent(surf)) prefix_ctx.push_back(surf);
      }
      std::vector<std::string> ctx_all = ctx;
      for (const auto& w : prefix_ctx) {
        if (std::find(ctx.begin(), ctx.end(), w) == ctx.end()) {
          ctx_all.push_back(w);
        }
      }
      if (static_cast<int>(ctx_all.size()) > kMaxContext) {
        ctx_all.erase(ctx_all.begin(), ctx_all.end() - kMaxContext);
      }

      size_t d0 = 0;
      for (size_t k = 1; k < k_cands; ++k) {
        if (cands[k].la < cands[d0].la) d0 = k;
      }
      const bool region_start = (j == 0);
      const int32_t d0_len = cands[d0].len;
      const std::string& d0_n1 = cands[d0].n1;

      // Resolve CandEntry pointers (either from PosCache or fresh ephemeral).
      std::vector<std::unique_ptr<CandEntry>> ephemeral_entries;
      std::vector<CandEntry*> entries(k_cands, nullptr);
      if (!use_cache) {
        ephemeral_entries.reserve(k_cands);
        for (size_t i = 0; i < k_cands; ++i) {
          ephemeral_entries.push_back(
              std::make_unique<CandEntry>(n_raw_slots_, n_features_));
          entries[i] = ephemeral_entries.back().get();
        }
      } else {
        auto& impl = cache->EnsureImpl();
        using PosCacheT = RerankerSessionCache::Impl::PosCache;
        PosCacheT* pc = nullptr;
        auto it = impl.pos_cand_cache.find(pos);
        if (it != impl.pos_cand_cache.end()) {
          PosCacheT* existing = it->second.first.get();
          if (existing->region_start == region_start &&
              existing->prefix_words == head_surfaces) {
            // Move to back (most recently used).
            impl.pos_lru.splice(impl.pos_lru.end(), impl.pos_lru,
                                it->second.second);
            pc = existing;
          } else {
            impl.total_cand_entries -= existing->by_cand.size();
            impl.pos_lru.erase(it->second.second);
            impl.pos_cand_cache.erase(it);
          }
        }
        if (pc == nullptr) {
          auto new_pc = std::make_unique<PosCacheT>();
          new_pc->prefix_words = head_surfaces;
          new_pc->region_start = region_start;
          pc = new_pc.get();
          impl.pos_lru.push_back(pos);
          auto lru_it = std::prev(impl.pos_lru.end());
          impl.pos_cand_cache.emplace(pos,
                                      std::make_pair(std::move(new_pc), lru_it));
          while (impl.pos_cand_cache.size() > kMaxDecisionCacheEntries) {
            if (!impl.EvictOldestPosExcept(pos)) break;
          }
        }
        if (pc->by_cand.size() >= kMaxCandsPerPos) {
          impl.total_cand_entries -= pc->by_cand.size();
          pc->by_cand.clear();
        }
        for (size_t i = 0; i < k_cands; ++i) {
          const Cand& c = cands[i];
          int32_t occ = 0;
          for (size_t p = 0; p < i; ++p) {
            if (cands[p].len == c.len && cands[p].read_len == c.read_len &&
                cands[p].surface == c.surface) {
              ++occ;
            }
          }
          CandKey key{c.surface, c.len, c.read_len, occ};
          auto cit = pc->by_cand.find(key);
          if (cit != pc->by_cand.end()) {
            if (cit->second->raw.size() != n_raw_slots_ ||
                cit->second->last_x.size() != n_features_) {
              cit->second =
                  std::make_unique<CandEntry>(n_raw_slots_, n_features_);
            }
            entries[i] = cit->second.get();
          } else {
            while (impl.total_cand_entries >=
                   static_cast<size_t>(kMaxTotalCandEntries)) {
              if (!impl.EvictOldestPosExcept(pos)) break;
            }
            auto ne = std::make_unique<CandEntry>(n_raw_slots_, n_features_);
            CandEntry* ptr = ne.get();
            pc->by_cand.emplace(std::move(key), std::move(ne));
            ++impl.total_cand_entries;
            entries[i] = ptr;
          }
        }
      }

      std::vector<CwnTailInfo> cur_cwn_tails;
      const std::vector<CwnTailInfo>* cur_cwn_tails_ptr = nullptr;
      bool cwn_any_near = false;
      if (need_cwn_global) {
        cur_cwn_tails.resize(k_cands);
        for (size_t i = 0; i < k_cands; ++i) {
          cur_cwn_tails[i] = memo.CwnTailFrom(cands[i].n1_idx);
        }
        cur_cwn_tails_ptr = &cur_cwn_tails;
        if (need_cwn_lr_decay_) {
          cwn_any_near = !left_cwords.empty();
          if (!cwn_any_near) {
            for (const auto& w : head_surfaces) {
              if (IsContentCword(NormWord(w))) {
                cwn_any_near = true;
                break;
              }
            }
          }
          if (!cwn_any_near) {
            for (size_t i = 0; i < k_cands; ++i) {
              if (cur_cwn_tails[i].near_r_len > 0) {
                cwn_any_near = true;
                break;
              }
            }
          }
        }
      }

      std::vector<std::vector<std::string>> cur_rctxs;
      const std::vector<std::vector<std::string>>* cur_rctxs_ptr = nullptr;
      if (need_rctxs_global) {
        cur_rctxs.resize(k_cands);
        for (size_t i = 0; i < k_cands; ++i) {
          cur_rctxs[i] = memo.RctxFrom(cands[i].n1_idx);
        }
        cur_rctxs_ptr = &cur_rctxs;
      }

      std::vector<std::string> cur_lrctx;
      if (need_lr_pool_global) {
        cur_lrctx =
            BuildLrCtx(ctx, prefix_ctx, memo.RestFrom(cands[d0].n1_idx));
      }
      std::vector<std::string> cur_lr_words;
      std::vector<double> cur_lr_w;
      if (need_lr_dist_global) {
        BuildLrDistPool(ctx, prefix_ctx, memo.RestFrom(cands[d0].n1_idx),
                        &cur_lr_words, &cur_lr_w);
      }

      std::vector<int> left_miss_idxs;
      std::vector<int> part_a_miss_idxs;
      std::vector<int> cbnd_miss_idxs;
      std::vector<int64_t> cbnd_next_cps(need_cbnd_global ? k_cands : 0, -1);
      std::vector<int> cwn_full_miss_idxs;
      std::vector<int> cwn_decay_miss_idxs;
      std::vector<int> rctx_miss_idxs;
      std::vector<int> lr_pool_miss_idxs;
      std::vector<int> lr_dist_miss_idxs;
      auto* stats = (cache != nullptr) ? &cache->EnsureImpl().stats : nullptr;

      for (size_t i = 0; i < k_cands; ++i) {
        const Cand& c = cands[i];
        const CandEntry* e = entries[i];
        const int ii = static_cast<int>(i);
        if (!e->has_left) {
          left_miss_idxs.push_back(ii);
        } else if (stats != nullptr) {
          ++stats->left_hits;
        }
        const bool part_a_hit =
            e->has_part_a && e->n1 == c.n1 && e->n2 == c.n2 &&
            e->alts == c.alts;
        if (!part_a_hit) {
          part_a_miss_idxs.push_back(ii);
        } else if (stats != nullptr) {
          ++stats->part_a_hits;
        }

        if (need_cbnd_global) {
          int64_t next_cp = -1;
          if (!c.surface.empty()) {
            const std::string& nxt_raw = (c.len == d0_len) ? d0_n1 : c.n1;
            next_cp = nxt_raw.empty()
                          ? static_cast<int64_t>(kEosChar)
                          : static_cast<int64_t>(
                                NumClassCp(FirstCodePoint(nxt_raw)));
          }
          cbnd_next_cps[i] = next_cp;
          if (!e->has_cbnd || e->cbnd_next_cp != next_cp) {
            cbnd_miss_idxs.push_back(ii);
          }
        }

        if (cur_cwn_tails_ptr != nullptr) {
          const CwnTailInfo& tl = (*cur_cwn_tails_ptr)[i];
          const bool cwn_r12_hit =
              part_a_hit && e->has_cwn_r12 && e->cwn_r1_empty == tl.r1_empty &&
              e->cwn_r1_eos_id == tl.r1_eos_id &&
              e->cwn_r2_eos_id == tl.r2_eos_id;
          if (!cwn_r12_hit) {
            cwn_full_miss_idxs.push_back(ii);
          } else {
            if (stats != nullptr) ++stats->cwn_hits;
            if (need_cwn_lr_decay_) {
              const bool dec_hit =
                  e->has_cwn_decay && e->cwn_any_near == cwn_any_near &&
                  e->cwn_near_r_len == tl.near_r_len &&
                  EqualIntPrefix(tl.near_r_ids.data(), e->cwn_near_r_ids.data(),
                                 tl.near_r_len);
              if (!dec_hit) {
                cwn_decay_miss_idxs.push_back(ii);
              } else if (stats != nullptr) {
                ++stats->cwn_dec_hits;
              }
            }
          }
        }

        if (cur_rctxs_ptr != nullptr) {
          if (!e->has_rctx || e->rctx != (*cur_rctxs_ptr)[i]) {
            rctx_miss_idxs.push_back(ii);
          } else if (stats != nullptr) {
            ++stats->rctx_hits;
          }
        }

        if (need_lr_pool_global) {
          if (!e->has_lr_pool || e->lrctx != cur_lrctx) {
            lr_pool_miss_idxs.push_back(ii);
          } else if (stats != nullptr) {
            ++stats->lr_pool_hits;
          }
        }

        if (need_lr_dist_global) {
          if (!e->has_lr_dist || e->lr_words != cur_lr_words ||
              e->lr_w != cur_lr_w) {
            lr_dist_miss_idxs.push_back(ii);
          } else if (stats != nullptr) {
            ++stats->lr_dist_hits;
          }
        }
      }

      if (!left_miss_idxs.empty() || !part_a_miss_idxs.empty() ||
          !cbnd_miss_idxs.empty() || !cwn_full_miss_idxs.empty() ||
          !cwn_decay_miss_idxs.empty() || !rctx_miss_idxs.empty() ||
          !lr_pool_miss_idxs.empty() || !lr_dist_miss_idxs.empty()) {
        const std::string* prev_surf =
            (prev >= 0) ? &words[prev].surface : nullptr;
        ComputeRawSubsets(
            entries, &memo, ctx_all, prev_surf, prev, cands, d0_len, d0_n1,
            region_start, left_words, left_cwords, left, head_surfaces,
            left_miss_idxs, part_a_miss_idxs, cbnd_miss_idxs,
            cwn_full_miss_idxs, cwn_decay_miss_idxs, rctx_miss_idxs,
            lr_pool_miss_idxs, lr_dist_miss_idxs, cur_cwn_tails_ptr,
            cwn_any_near, cur_rctxs_ptr, cur_lrctx, cur_lr_words, cur_lr_w,
            use_cache ? cache : nullptr);

        // Commit cache keys/flags only after ComputeRawSubsets succeeds.
        for (int i : left_miss_idxs) {
          entries[i]->has_left = true;
        }
        for (int i : part_a_miss_idxs) {
          CandEntry* e = entries[i];
          const Cand& c = cands[i];
          e->n1 = c.n1;
          e->n2 = c.n2;
          e->alts = c.alts;
          e->has_part_a = true;
        }
        for (int i : cbnd_miss_idxs) {
          CandEntry* e = entries[i];
          e->cbnd_next_cp = cbnd_next_cps[i];
          e->has_cbnd = true;
        }
        if (cur_cwn_tails_ptr != nullptr) {
          for (int i : cwn_full_miss_idxs) {
            CandEntry* e = entries[i];
            const CwnTailInfo& tl = (*cur_cwn_tails_ptr)[i];
            e->cwn_r1_empty = tl.r1_empty;
            e->cwn_r1_eos_id = tl.r1_eos_id;
            e->cwn_r2_eos_id = tl.r2_eos_id;
            e->has_cwn_r12 = true;
            if (need_cwn_lr_decay_) {
              e->cwn_near_r_ids = tl.near_r_ids;
              e->cwn_near_r_len = tl.near_r_len;
              e->cwn_any_near = cwn_any_near;
              e->has_cwn_decay = true;
            }
          }
          for (int i : cwn_decay_miss_idxs) {
            CandEntry* e = entries[i];
            const CwnTailInfo& tl = (*cur_cwn_tails_ptr)[i];
            e->cwn_near_r_ids = tl.near_r_ids;
            e->cwn_near_r_len = tl.near_r_len;
            e->cwn_any_near = cwn_any_near;
            e->has_cwn_decay = true;
          }
        }
        if (cur_rctxs_ptr != nullptr) {
          for (int i : rctx_miss_idxs) {
            CandEntry* e = entries[i];
            e->rctx = (*cur_rctxs_ptr)[i];
            e->has_rctx = true;
          }
        }
        for (int i : lr_pool_miss_idxs) {
          CandEntry* e = entries[i];
          e->lrctx = cur_lrctx;
          e->has_lr_pool = true;
        }
        for (int i : lr_dist_miss_idxs) {
          CandEntry* e = entries[i];
          e->lr_words = cur_lr_words;
          e->lr_w = cur_lr_w;
          e->has_lr_dist = true;
        }
      }

      AssembleFeatures(entries, cands, d0, cur_lrctx.empty(), &feat_flat);
      EvalLgbmPerCandidate(entries, feat_flat.data(), score_buf, use_cache,
                           cache);
      if (trace) {
        trace(j, feat_flat, k_cands, absl::MakeConstSpan(score_buf, k_cands));
      }

      const double d0_score = score_buf[d0];
      size_t best = 0;
      double best_score = -std::numeric_limits<double>::infinity();
      for (size_t k = 0; k < k_cands; ++k) {
        if (score_buf[k] > best_score) {
          best_score = score_buf[k];
          best = k;
        }
      }
      const size_t chosen =
          (best != d0 && best_score - d0_score > kTau) ? best : d0;
      const double chosen_score = score_buf[chosen];
      const int64_t d0_la = cands[d0].la;

      if (collect_decisions) {
        DecisionPoint dp_point;
        dp_point.start_pos = pos;
        dp_point.chosen_word_index = cands[chosen].word;
        dp_point.candidates.reserve(k_cands);
        for (size_t k = 0; k < k_cands; ++k) {
          dp_point.candidates.push_back(ScoredCandidate{
              cands[k].word,
              score_buf[k],
              chosen_score - score_buf[k],
              cands[k].la - d0_la,
          });
        }
        std::stable_sort(dp_point.candidates.begin(), dp_point.candidates.end(),
                         [](const ScoredCandidate& a,
                            const ScoredCandidate& b) {
                           if (a.score != b.score) return a.score > b.score;
                           return a.la_gap < b.la_gap;
                         });
        result.decisions.push_back(std::move(dp_point));
      }

      if (n_best > 1) {
        for (size_t k = 0; k < k_cands; ++k) {
          if (k == chosen) continue;
          auto tail = follow(cands[k].word);
          std::vector<int32_t> alt_path;
          alt_path.reserve(j + tail.size());
          alt_path.insert(alt_path.end(), path.begin(),
                          path.begin() + static_cast<ptrdiff_t>(j));
          alt_path.insert(alt_path.end(), tail.begin(), tail.end());
          one_edit_alts.push_back(AltCandidate{
              chosen_score - score_buf[k],
              cands[k].la - d0_la,
              std::move(alt_path),
          });
        }
      }

      if (chosen != d0) {
        auto tail = follow(cands[best].word);
        path.resize(j);
        path.insert(path.end(), tail.begin(), tail.end());
      }
    }
    ++j;
  }

  abort_guard.armed = false;

  auto join_surface = [&](absl::Span<const int32_t> p) -> std::string {
    std::string out;
    for (int32_t idx : p) out.append(words[idx].surface);
    return out;
  };

  result.paths.reserve(n_best);
  absl::flat_hash_set<std::string> seen;
  seen.reserve(n_best * 2);
  seen.insert(join_surface(path));
  result.paths.push_back(NBestPath{std::move(path), 0.0, 0});

  if (n_best > 1 && !one_edit_alts.empty() && result.paths.size() < n_best) {
    std::stable_sort(one_edit_alts.begin(), one_edit_alts.end(),
                     [](const AltCandidate& a, const AltCandidate& b) {
                       if (a.margin != b.margin) return a.margin < b.margin;
                       return a.la_gap < b.la_gap;
                     });
    for (auto& alt : one_edit_alts) {
      if (result.paths.size() >= n_best) break;
      std::string surf = join_surface(alt.path);
      if (seen.insert(std::move(surf)).second) {
        result.paths.push_back(
            NBestPath{std::move(alt.path), alt.margin, alt.la_gap});
      }
    }
  }
  return result;
}

std::vector<JasmineReranker::NBestPath> JasmineReranker::ConvertNBest(
    absl::string_view left, int32_t reading_span_len,
    absl::Span<const Word> words, const ConnectionCostFn& connection,
    size_t n_best, RerankerSessionCache* cache, const TraceFn& trace) const {
  return ConvertDetailed(left, reading_span_len, words, connection, n_best,
                         /*collect_decisions=*/false, cache, trace)
      .paths;
}

std::optional<std::vector<int32_t>> JasmineReranker::ConvertPath(
    absl::string_view left, int32_t reading_span_len,
    absl::Span<const Word> words, const ConnectionCostFn& connection,
    RerankerSessionCache* cache, const TraceFn& trace) const {
  auto paths = ConvertNBest(left, reading_span_len, words, connection,
                            /*n_best=*/1, cache, trace);
  if (paths.empty()) return std::nullopt;
  return std::move(paths.front().word_indices);
}

std::optional<std::string> JasmineReranker::ConvertToString(
    absl::string_view left, int32_t reading_span_len,
    absl::Span<const Word> words, const ConnectionCostFn& connection,
    RerankerSessionCache* cache) const {
  auto path = ConvertPath(left, reading_span_len, words, connection, cache);
  if (!path.has_value()) return std::nullopt;
  std::string out;
  for (int32_t idx : *path) out.append(words[idx].surface);
  return out;
}

// ---- ComputeRawSubsets: 3-tier per-candidate raw feature computation ----

void JasmineReranker::ComputeRawSubsets(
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
    absl::Span<const double> cur_lr_w, RerankerSessionCache* cache) const {
  const JasmineTables& t = *tables_;
  const size_t k = cands.size();
  const bool has_left = !left_miss_idxs.empty();
  const bool has_near = !part_a_miss_idxs.empty();
  const bool has_rctx = !rctx_miss_idxs.empty();
  const bool has_lr_pool = !lr_pool_miss_idxs.empty();
  const bool has_lr_dist = !lr_dist_miss_idxs.empty();

  RerankerSessionCache::Impl* cache_impl =
      (cache != nullptr) ? &cache->EnsureImpl() : nullptr;
  auto dot_cached = [&](int tag, int32_t id_a, int32_t id_b,
                        absl::Span<const float> a,
                        absl::Span<const float> b) -> float {
    if (cache_impl != nullptr) {
      return cache_impl->DotCached(tag, id_a, id_b, a, b);
    }
    return DotF32(a, b);
  };

  // Common per-candidate quantities.
  const bool need_cid_here =
      has_left || has_near || has_rctx || has_lr_pool || has_lr_dist;
  int32_t cid[kMaxCandidates] = {};
  if (need_cid_here) {
    for (size_t i = 0; i < k; ++i) cid[i] = memo->IdOfWord(cands[i].word);
  }
  const bool need_df = need_local_ || need_cooc_ || need_lnear_ ||
                       need_right_ || need_rfar_ || need_ralt_pmi_ ||
                       need_lr_pmi_ || need_mit_pmi_ || need_mit_lrp_ ||
                       need_mit_ralt_sppmi_;
  const bool need_df_here =
      need_df &&
      (has_left || has_near || (has_rctx && (need_rfar_ || need_mit_rfar_)) ||
       (has_lr_pool && need_lr_pmi_) || (has_lr_dist && need_mit_lrp_));
  double df[kMaxCandidates] = {};
  if (need_df_here) {
    for (size_t i = 0; i < k; ++i) {
      df[i] = (cid[i] >= 0) ? static_cast<double>(t.Df(cid[i])) : 0.0;
    }
  }
  const double n_doc = static_cast<double>(t.N());

  std::vector<std::string> near_left;
  if (has_left || has_near) {
    std::vector<std::string> left_chain;
    left_chain.reserve(left_words.size() + prefix_words.size());
    for (const auto& w : left_words) {
      if (!w.empty()) left_chain.push_back(w);
    }
    for (const auto& w : prefix_words) {
      if (!w.empty()) left_chain.push_back(w);
    }
    if (left_chain.size() > 2) {
      near_left.assign(left_chain.end() - 2, left_chain.end());
    } else {
      near_left = std::move(left_chain);
    }
  }

  const bool need_chain =
      (has_left || has_near) &&
      (need_ngram_ || need_ralt_lp_ || need_mit_ralt_wlp_ ||
       need_mit_ng_safe_c_ || need_mit_ng_safe_n1_);
  int32_t c_prev2 = t.BOS();
  int32_t c_prev1 = t.BOS();
  if (need_chain) {
    const size_t lw_sz = left_words.size();
    const size_t pw_sz = prefix_words.size();
    if (pw_sz >= 1) {
      c_prev1 = memo->IdOfStr(prefix_words[pw_sz - 1]);
    } else if (lw_sz >= 1) {
      c_prev1 = memo->IdOfStr(left_words[lw_sz - 1]);
    }
    if (pw_sz >= 2) {
      c_prev2 = memo->IdOfStr(prefix_words[pw_sz - 2]);
    } else if (pw_sz == 1 && lw_sz >= 1) {
      c_prev2 = memo->IdOfStr(left_words[lw_sz - 1]);
    } else if (pw_sz == 0 && lw_sz >= 2) {
      c_prev2 = memo->IdOfStr(left_words[lw_sz - 2]);
    }
  }
  const bool need_char_ctx =
      need_cngram_ || need_ralt_clp_ || need_mit_ralt_clp_ || need_mit_cng_;

  // ==================== 1. Left-only features ====================
  if (has_left) {
    const size_t m = left_miss_idxs.size();
    // mozc (7 left-only columns).
    if (int s = FindRawSlot("mozc.read_len"); s >= 0) {
      for (int i : left_miss_idxs) {
        entries[i]->raw[s] = static_cast<double>(cands[i].read_len);
      }
    }
    if (int s = FindRawSlot("mozc.surf_len"); s >= 0) {
      for (int i : left_miss_idxs) {
        entries[i]->raw[s] =
            static_cast<double>(CodePointCount(cands[i].surface));
      }
    }
    if (int s = FindRawSlot("mozc.region_start"); s >= 0) {
      const double v = region_start ? 1.0 : 0.0;
      for (int i : left_miss_idxs) entries[i]->raw[s] = v;
    }
    if (int s = FindRawSlot("mozc.n_left"); s >= 0) {
      const double v = static_cast<double>(ctx_all.size());
      for (int i : left_miss_idxs) entries[i]->raw[s] = v;
    }
    {
      const int s_kj = FindRawSlot("mozc.kanji");
      const int s_kt = FindRawSlot("mozc.kata");
      const int s_hr = FindRawSlot("mozc.hira");
      if (s_kj >= 0 || s_kt >= 0 || s_hr >= 0) {
        for (int i : left_miss_idxs) {
          double kj = 0.0, kt = 0.0, hr = 0.0;
          CharKindBasic(cands[i].surface, &kj, &kt, &hr);
          if (s_kj >= 0) entries[i]->raw[s_kj] = kj;
          if (s_kt >= 0) entries[i]->raw[s_kt] = kt;
          if (s_hr >= 0) entries[i]->raw[s_hr] = hr;
        }
      }
    }

    // local (left 3 columns).
    if (need_local_) {
      const int32_t prev_id =
          (prev_idx >= 0)
              ? memo->IdOfWord(prev_idx)
              : ((prev == nullptr) ? t.BOS() : memo->IdOfStr(*prev));
      std::vector<double> lu(m), ld(m), lbp(m);
      for (size_t u = 0; u < m; ++u) {
        const int i = left_miss_idxs[u];
        const int32_t ci = cid[i];
        lu[u] = std::log1p((ci >= 0) ? static_cast<double>(t.Uni(ci)) : 0.0);
        ld[u] = std::log1p(df[i]);
        lbp[u] = std::log1p(static_cast<double>(t.Bigram(prev_id, ci)));
      }
      WriteRaw(entries, left_miss_idxs, "local.log_uni", lu);
      WriteRaw(entries, left_miss_idxs, "local.log_df", ld);
      WriteRaw(entries, left_miss_idxs, "local.bi_prev", lbp);
    }

    // cooc (base + sppmi).
    if (need_cooc_) {
      std::vector<int32_t> aid(ctx_all.size());
      std::vector<double> dfa(ctx_all.size());
      for (size_t x = 0; x < ctx_all.size(); ++x) {
        aid[x] = t.Id(ctx_all[x]);
        dfa[x] = (aid[x] >= 0) ? static_cast<double>(t.Df(aid[x])) : 0.0;
      }
      std::vector<double> pmax(m), pmean(m), pmax2(m), npairs(m), lnmax(m);
      for (size_t u = 0; u < m; ++u) {
        const int i = left_miss_idxs[u];
        double mx = kNaN, sum = 0.0, mx2 = kNaN, nmax = 0.0;
        int cnt = 0, np = 0;
        for (size_t x = 0; x < aid.size(); ++x) {
          const double nn = static_cast<double>(t.Pair(cid[i], aid[x]));
          if (nn > nmax) nmax = nn;
          if (nn > 0.0) ++np;
          if (nn > 0.0 && df[i] > 0.0 && dfa[x] > 0.0) {
            const double p = std::log(nn * n_doc / (df[i] * dfa[x]));
            if (std::isnan(mx) || p > mx) mx = p;
            sum += p;
            ++cnt;
            if (nn >= 2.0 && (std::isnan(mx2) || p > mx2)) mx2 = p;
          }
        }
        pmax[u] = mx;
        pmean[u] = (cnt > 0) ? (sum / cnt) : kNaN;
        pmax2[u] = mx2;
        npairs[u] = static_cast<double>(np);
        lnmax[u] = std::log1p(nmax);
      }
      WriteRaw(entries, left_miss_idxs, "cooc.pmi_max", pmax);
      WriteRaw(entries, left_miss_idxs, "cooc.pmi_mean", pmean);
      WriteRaw(entries, left_miss_idxs, "cooc.pmi_max_n2", pmax2);
      WriteRaw(entries, left_miss_idxs, "cooc.n_pairs", npairs);
      WriteRaw(entries, left_miss_idxs, "cooc.log_n_max", lnmax);
    }
    if (need_mit_cooc_) {
      const size_t a_len = ctx_all.size();
      std::vector<double> cooc_max(m, kNaN), cooc_mean(m, kNaN),
          cooc_decay(m, kNaN);
      if (a_len > 0) {
        for (size_t u = 0; u < m; ++u) {
          const int i = left_miss_idxs[u];
          double mx = 0.0, sm = 0.0, dsm = 0.0;
          for (size_t x = 0; x < a_len; ++x) {
            const double s = PairStats(t, cid[i], df[i], n_doc, ctx_all[x]).sppmi;
            if (s > mx) mx = s;
            sm += s;
            dsm += s / std::sqrt(static_cast<double>(a_len - x));
          }
          cooc_max[u] = mx;
          cooc_mean[u] = sm / static_cast<double>(a_len);
          cooc_decay[u] = dsm;
        }
      }
      WriteRaw(entries, left_miss_idxs, "cooc.sppmi_max", cooc_max);
      WriteRaw(entries, left_miss_idxs, "cooc.sppmi_mean", cooc_mean);
      WriteRaw(entries, left_miss_idxs, "cooc.sppmi_decay_sum", cooc_decay);
    }

    // lnear (base + sppmi).
    if (need_lnear_) {
      std::vector<absl::string_view> lnear_words;
      for (const auto& w : near_left) {
        if (IsContent(w)) lnear_words.push_back(w);
      }
      std::vector<double> lnp(m, kNaN), lnn(m, 0.0);
      for (size_t u = 0; u < m; ++u) {
        const int i = left_miss_idxs[u];
        for (auto w : lnear_words) {
          auto [p, nn] = Pmi(t, cid[i], df[i], n_doc, w);
          if (nn > 0.0) lnn[u] += 1.0;
          if (!std::isnan(p) && (std::isnan(lnp[u]) || p > lnp[u])) lnp[u] = p;
        }
      }
      WriteRaw(entries, left_miss_idxs, "lnear.pmi_max", lnp);
      WriteRaw(entries, left_miss_idxs, "lnear.n_pairs", lnn);
    }
    if (need_mit_lnear_) {
      std::vector<double> lnear_max(m, kNaN);
      for (size_t u = 0; u < m; ++u) {
        const int i = left_miss_idxs[u];
        bool any_c = false;
        double mx = 0.0;
        for (const auto& w : near_left) {
          if (!IsContent(w)) continue;
          any_c = true;
          const double s = PairStats(t, cid[i], df[i], n_doc, w).sppmi;
          if (s > mx) mx = s;
        }
        lnear_max[u] = any_c ? mx : kNaN;
      }
      WriteRaw(entries, left_miss_idxs, "lnear.sppmi_max", lnear_max);
    }

    // ngram left.
    if (need_ngram_) {
      std::vector<double> lp_c(m), log_tri_c(m);
      for (size_t u = 0; u < m; ++u) {
        const int i = left_miss_idxs[u];
        double tri = 0.0;
        const double v = WordLogpVal(t, c_prev2, c_prev1, cid[i], &tri);
        entries[i]->left_lp_c = v;
        lp_c[u] = v;
        log_tri_c[u] = std::log1p(std::max(tri, 0.0));
      }
      WriteRaw(entries, left_miss_idxs, "ngram.lp_c", lp_c);
      WriteRaw(entries, left_miss_idxs, "ngram.log_tri_c", log_tri_c);
    }
    if (need_mit_ralt_wlp_ || need_mit_ng_safe_c_ || need_mit_ng_safe_n2_) {
      std::vector<double> lpc_s(need_mit_ng_safe_c_ ? m : 0);
      for (size_t u = 0; u < m; ++u) {
        const int i = left_miss_idxs[u];
        double tri = 0.0;
        const double v = WordLogpSafeVal(t, c_prev2, c_prev1, cid[i], &tri);
        entries[i]->left_lp_c_safe = v;
        if (need_mit_ng_safe_c_) lpc_s[u] = v;
      }
      if (need_mit_ng_safe_c_) {
        WriteRaw(entries, left_miss_idxs, "ngram.lp_c_safe", lpc_s);
      }
    }

    // cngram left.
    if (need_char_ctx) {
      const auto char_ctx_ids = BuildCharCtxIdsFast(t, left_text, prefix_words);
      std::vector<double> word_mean(need_cngram_ ? m : 0);
      for (size_t u = 0; u < m; ++u) {
        const int i = left_miss_idxs[u];
        const auto s_ids = memo->CharIdsOfWord(cands[i].word);
        SurfCharLp surf;
        surf.lps = CharLogpIds(t, char_ctx_ids, s_ids, {});
        double sum = 0.0;
        for (double v : surf.lps) sum += v;
        surf.sum = sum;
        surf.tail_ctx = ConcatTailCtx(char_ctx_ids, s_ids);
        surf.tail_ctx_key = PackTailCtx(surf.tail_ctx);
        if (need_cngram_) {
          word_mean[u] =
              !surf.lps.empty()
                  ? (sum / static_cast<double>(surf.lps.size()))
                  : kNaN;
        }
        entries[i]->left_surf_char = std::move(surf);
      }
      if (need_cngram_) {
        WriteRaw(entries, left_miss_idxs, "cngram.lp_word_mean", word_mean);
      }
    }

    // cbnd left.
    if (need_cbnd_ || need_mit_cb_) {
      const uint32_t prev_last = LastCodePointNumClass(left_text, prefix_words);
      std::vector<double> left_lp(need_cbnd_ ? m : 0);
      std::vector<double> left_rev_lp(need_cbnd_ ? m : 0);
      std::vector<double> left_pmi(need_cbnd_ ? m : 0);
      std::vector<double> left_pmi_zero(need_cbnd_ ? m : 0);
      std::vector<double> left_sppmi(need_mit_cb_ ? m : 0);
      for (size_t u = 0; u < m; ++u) {
        const int i = left_miss_idxs[u];
        const Cand& c = cands[i];
        CandEntry* e = entries[i];
        if (c.surface.empty()) {
          e->cbnd_last_cp_valid = false;
          if (need_cbnd_) {
            left_lp[u] = kNaN;
            left_rev_lp[u] = kNaN;
            left_pmi[u] = kNaN;
            left_pmi_zero[u] = kNaN;
            e->cbnd_left_lp = kNaN;
            e->cbnd_left_pmi_zero = kNaN;
          }
          if (need_mit_cb_) {
            left_sppmi[u] = kNaN;
            e->cbnd_left_sppmi = kNaN;
          }
        } else {
          const uint32_t cf = NumClassCp(FirstCodePoint(c.surface));
          e->cbnd_last_cp = NumClassCp(LastCodePoint(c.surface));
          e->cbnd_last_cp_valid = true;
          if (need_cbnd_) {
            const auto ls = CharPairStats(t, prev_last, cf);
            left_lp[u] = ls[0];
            left_rev_lp[u] = ls[1];
            left_pmi[u] = ls[2];
            left_pmi_zero[u] = ls[3];
            e->cbnd_left_lp = ls[0];
            e->cbnd_left_pmi_zero = ls[3];
          }
          if (need_mit_cb_) {
            const double s = CharSppmi(t, prev_last, cf);
            left_sppmi[u] = s;
            e->cbnd_left_sppmi = s;
          }
        }
      }
      if (need_cbnd_) {
        WriteRaw(entries, left_miss_idxs, "cbnd.left_lp", left_lp);
        WriteRaw(entries, left_miss_idxs, "cbnd.left_rev_lp", left_rev_lp);
        WriteRaw(entries, left_miss_idxs, "cbnd.left_pmi", left_pmi);
        WriteRaw(entries, left_miss_idxs, "cbnd.left_pmi_zero", left_pmi_zero);
      }
      if (need_mit_cb_) {
        WriteRaw(entries, left_miss_idxs, "cbnd.left_sppmi", left_sppmi);
      }
    }

    // ctype left.
    if (need_ctype_) {
      const int32_t prev_last_cp = LastCodePointRaw(left_text, prefix_words);
      const int prev_last_script =
          (prev_last_cp >= 0)
              ? RuneScript(static_cast<uint32_t>(prev_last_cp))
              : kScriptNone;
      std::vector<double> ck_kanji(m), ck_kata(m), ck_hira(m);
      std::vector<double> all_kanji(m, 0.0), kanji_hira(m, 0.0);
      std::vector<double> has_kata(m, 0.0), has_latin(m, 0.0),
          has_digit(m, 0.0), has_sym(m, 0.0);
      std::vector<double> kanji_ratio(m, 0.0), hira_ratio(m, 0.0),
          kata_ratio(m, 0.0), n_scripts(m, 0.0);
      std::vector<double> l_same(m, 0.0), l_kk(m, 0.0), l_hh(m, 0.0),
          l_tata(m, 0.0), l_hk(m, 0.0);
      for (size_t u = 0; u < m; ++u) {
        const int i = left_miss_idxs[u];
        const std::string& s = cands[i].surface;
        CharKindBasic(s, &ck_kanji[u], &ck_kata[u], &ck_hira[u]);
        int n_runes = 0, n_kanji = 0, n_hira = 0, n_kata = 0, n_latin = 0,
            n_digit = 0, n_sym = 0;
        bool seen[7] = {};
        int cf_script = kScriptNone;
        int cl_script = kScriptNone;
        for (size_t idx = 0; idx < s.size();) {
          const uint32_t cp = DecodeNextCp(s, &idx);
          const int sc = RuneScript(cp);
          if (n_runes == 0) cf_script = sc;
          cl_script = sc;
          ++n_runes;
          seen[sc] = true;
          switch (sc) {
            case kScriptKanji:
              ++n_kanji;
              break;
            case kScriptHira:
              ++n_hira;
              break;
            case kScriptKata:
              ++n_kata;
              break;
            case kScriptLatin:
              ++n_latin;
              break;
            case kScriptDigit:
              ++n_digit;
              break;
            case kScriptSym:
              ++n_sym;
              break;
            default:
              break;
          }
        }
        if (n_runes > 0) {
          const double denom = static_cast<double>(n_runes);
          all_kanji[u] = (n_kanji == n_runes) ? 1.0 : 0.0;
          kanji_hira[u] =
              (n_kanji > 0 && n_hira > 0 && n_kanji + n_hira == n_runes) ? 1.0
                                                                         : 0.0;
          has_kata[u] = (n_kata > 0) ? 1.0 : 0.0;
          has_latin[u] = (n_latin > 0) ? 1.0 : 0.0;
          has_digit[u] = (n_digit > 0) ? 1.0 : 0.0;
          has_sym[u] = (n_sym > 0) ? 1.0 : 0.0;
          kanji_ratio[u] = n_kanji / denom;
          hira_ratio[u] = n_hira / denom;
          kata_ratio[u] = n_kata / denom;
          int ns = 0;
          for (int sc = kScriptKanji; sc <= kScriptSym; ++sc) {
            if (seen[sc]) ++ns;
          }
          n_scripts[u] = static_cast<double>(ns);
        }
        l_same[u] =
            (prev_last_script > kScriptNone && prev_last_script == cf_script)
                ? 1.0
                : 0.0;
        l_kk[u] =
            (prev_last_script == kScriptKanji && cf_script == kScriptKanji)
                ? 1.0
                : 0.0;
        l_hh[u] = (prev_last_script == kScriptHira && cf_script == kScriptHira)
                      ? 1.0
                      : 0.0;
        l_tata[u] =
            (prev_last_script == kScriptKata && cf_script == kScriptKata)
                ? 1.0
                : 0.0;
        l_hk[u] = (prev_last_script == kScriptHira && cf_script == kScriptKanji)
                      ? 1.0
                      : 0.0;
        entries[i]->ctype_cl_script = cl_script;
        entries[i]->ctype_left_alnum =
            (prev_last_script == cf_script) &&
            (cf_script == kScriptLatin || cf_script == kScriptDigit);
      }
      WriteRaw(entries, left_miss_idxs, "ctype._kanji", ck_kanji);
      WriteRaw(entries, left_miss_idxs, "ctype._kata", ck_kata);
      WriteRaw(entries, left_miss_idxs, "ctype._hira", ck_hira);
      WriteRaw(entries, left_miss_idxs, "ctype.all_kanji", all_kanji);
      WriteRaw(entries, left_miss_idxs, "ctype.kanji_hira", kanji_hira);
      WriteRaw(entries, left_miss_idxs, "ctype.has_kata", has_kata);
      WriteRaw(entries, left_miss_idxs, "ctype.has_latin", has_latin);
      WriteRaw(entries, left_miss_idxs, "ctype.has_digit", has_digit);
      WriteRaw(entries, left_miss_idxs, "ctype.has_sym", has_sym);
      WriteRaw(entries, left_miss_idxs, "ctype.kanji_ratio", kanji_ratio);
      WriteRaw(entries, left_miss_idxs, "ctype.hira_ratio", hira_ratio);
      WriteRaw(entries, left_miss_idxs, "ctype.kata_ratio", kata_ratio);
      WriteRaw(entries, left_miss_idxs, "ctype.n_scripts", n_scripts);
      WriteRaw(entries, left_miss_idxs, "ctype.l_same_script", l_same);
      WriteRaw(entries, left_miss_idxs, "ctype.l_kanji_kanji", l_kk);
      WriteRaw(entries, left_miss_idxs, "ctype.l_hira_hira", l_hh);
      WriteRaw(entries, left_miss_idxs, "ctype.l_kata_kata", l_tata);
      WriteRaw(entries, left_miss_idxs, "ctype.l_hira_kanji", l_hk);
    }

    // cwn left.
    if (t.has_cwn() && need_cwn_) {
      std::vector<std::string> left_cw(left_cwords.begin(), left_cwords.end());
      for (const auto& w : prefix_words) {
        std::string nw = NormWord(w);
        if (IsContentCword(nw)) left_cw.push_back(std::move(nw));
      }
      const absl::string_view p2 =
          (left_cw.size() >= 2) ? absl::string_view(left_cw[left_cw.size() - 2])
                                : JasmineTables::kCwnBosTok;
      const absl::string_view p1 =
          !left_cw.empty() ? absl::string_view(left_cw[left_cw.size() - 1])
                           : JasmineTables::kCwnBosTok;
      const int32_t p2_id = t.CwnId(p2);
      const int32_t p1_id = t.CwnId(p1);
      const double c1_p1 = static_cast<double>(t.Cwn1Count(p1_id));
      const double tot = static_cast<double>(t.cwn_total());

      int32_t near_l_ids[8] = {};
      double near_l_c1[8] = {};
      int near_l_len = 0;
      if (need_cwn_lr_decay_) {
        absl::flat_hash_set<std::string> seen_l;
        for (size_t idx = left_cw.size(); idx > 0; --idx) {
          const std::string& lw = left_cw[idx - 1];
          if (seen_l.insert(lw).second) {
            const int32_t id = t.CwnId(lw);
            near_l_ids[near_l_len] = id;
            near_l_c1[near_l_len] = static_cast<double>(t.Cwn1Count(id));
            ++near_l_len;
            if (near_l_len == 8) break;
          }
        }
      }

      std::vector<double> v_is_cw(m, 0.0), v_l_gain(m, 0.0),
          v_l_sppmi2(m, 0.0), v_l_sppmi3(m, 0.0), v_log_bi_lc(m, 0.0),
          v_log_tri_lc(m, 0.0);
      const int lp_c_slot = FindRawSlot("cwn.lp_c");
      int64_t tri_buf[3];
      for (size_t u = 0; u < m; ++u) {
        const int i = left_miss_idxs[u];
        CandEntry* e = entries[i];
        const std::string cwi = NormWord(cands[i].surface);
        const bool is_content = IsContentCword(cwi);
        const int32_t cid_i = is_content ? t.CwnId(cwi) : -1;
        const double c1_cw =
            is_content ? static_cast<double>(t.Cwn1Count(cid_i)) : 0.0;
        e->cwn_is_cw = is_content;
        e->cwn_cw_id = cid_i;
        e->cwn_cw_c1 = c1_cw;
        if (is_content) {
          v_is_cw[u] = 1.0;
          const double lp_c = CwordLogp2Id(t, p2_id, p1_id, cid_i, tri_buf);
          const double lc123 = static_cast<double>(tri_buf[0]);
          const double lc12 = static_cast<double>(tri_buf[1]);
          const double lc23 = static_cast<double>(tri_buf[2]);
          const double uni_lp =
              (c1_cw > 0.0 && tot > 0.0)
                  ? (2.0 * kBackoff + std::log(c1_cw / tot))
                  : kFloor;
          const double l_gain = lp_c - uni_lp;
          const double l_sppmi2 = CwordSppmiFrom(lc23, c1_p1, c1_cw, tot);
          const double l_sppmi3 = CwordSppmiFrom(lc123, lc12, c1_cw, tot);
          e->cwn_left_lp_c = lp_c;
          e->cwn_left_gain = l_gain;
          e->cwn_left_sppmi_max = std::max(l_sppmi2, l_sppmi3);
          if (lp_c_slot >= 0) entries[i]->raw[lp_c_slot] = lp_c;
          v_l_gain[u] = l_gain;
          v_l_sppmi2[u] = l_sppmi2;
          v_l_sppmi3[u] = l_sppmi3;
          v_log_bi_lc[u] = std::log1p(lc23);
          v_log_tri_lc[u] = std::log1p(lc123);
          if (need_cwn_lr_decay_) {
            double sum = 0.0;
            for (int idx = 0; idx < near_l_len; ++idx) {
              const double c12 =
                  static_cast<double>(t.Cwn2Count(near_l_ids[idx], cid_i));
              if (c12 > 0.0) {
                sum += CwordSppmiFrom(c12, near_l_c1[idx], c1_cw, tot) /
                       std::sqrt(static_cast<double>(idx + 1));
              }
            }
            e->cwn_left_decay_sum = sum;
          }
        } else {
          e->cwn_left_lp_c = 0.0;
          e->cwn_left_gain = 0.0;
          e->cwn_left_sppmi_max = 0.0;
          e->cwn_left_decay_sum = 0.0;
        }
      }
      WriteRaw(entries, left_miss_idxs, "cwn.is_cw", v_is_cw);
      WriteRaw(entries, left_miss_idxs, "cwn.l_gain", v_l_gain);
      WriteRaw(entries, left_miss_idxs, "cwn.l_sppmi2", v_l_sppmi2);
      WriteRaw(entries, left_miss_idxs, "cwn.l_sppmi3", v_l_sppmi3);
      WriteRaw(entries, left_miss_idxs, "cwn.log_bi_lc", v_log_bi_lc);
      WriteRaw(entries, left_miss_idxs, "cwn.log_tri_lc", v_log_tri_lc);
    }
  }

  // ==================== 2. Near: local.bi_next / right.* ====================
  if (has_near && (need_local_ || need_right_)) {
    const size_t m = part_a_miss_idxs.size();
    if (need_local_) {
      std::vector<double> lbn(m);
      for (size_t u = 0; u < m; ++u) {
        const int i = part_a_miss_idxs[u];
        const Cand& c = cands[i];
        const int32_t n1i = c.n1.empty() ? t.EOS() : memo->IdOfWord(c.n1_idx);
        lbn[u] = std::log1p(static_cast<double>(t.Bigram(cid[i], n1i)));
      }
      WriteRaw(entries, part_a_miss_idxs, "local.bi_next", lbn);
    }
    if (need_right_) {
      std::vector<double> rp(m, kNaN), rn(m, 0.0);
      for (size_t u = 0; u < m; ++u) {
        const int i = part_a_miss_idxs[u];
        const std::string* rw[2] = {&cands[i].n1, &cands[i].n2};
        for (const std::string* wp : rw) {
          if (wp->empty() || !IsContent(*wp)) continue;
          auto [p, nn] = Pmi(t, cid[i], df[i], n_doc, *wp);
          if (nn > 0.0) rn[u] += 1.0;
          if (!std::isnan(p) && (std::isnan(rp[u]) || p > rp[u])) rp[u] = p;
        }
      }
      WriteRaw(entries, part_a_miss_idxs, "right.pmi_max", rp);
      WriteRaw(entries, part_a_miss_idxs, "right.n_pairs", rn);
    }
  }

  // ==================== 3. vec_w2v base ====================
  const bool need_cv_in_unit =
      t.has_vec_in() &&
      ((has_left && (need_vec_w2v_left_ || need_vec_w2v_prev_ || need_w2v_io_)) ||
       (has_near && (need_vec_w2v_next_ || need_ralt_cos_ ||
                     need_mit_w2v_ralt_ || need_mit_w2v_near_ || need_w2v_io_)) ||
       (has_rctx && (need_vec_w2v_right_ || need_w2v_io_)) ||
       (has_lr_pool && (need_lr_cos_ || need_w2v_io_)) ||
       (has_lr_dist && (need_mit_w2v_dist_ || need_w2v_io_)));
  absl::Span<const float> cv_in_unit[kMaxCandidates];
  if (need_cv_in_unit) {
    for (size_t i = 0; i < k; ++i) {
      cv_in_unit[i] = memo->InUnitOfWord(cands[i].word);
    }
  }

  {
    const bool do_w2v_left = has_left && need_vec_w2v_left_;
    const bool do_w2v_right = has_rctx && need_vec_w2v_right_;
    const bool do_w2v_prev = has_left && need_vec_w2v_prev_;
    const bool do_w2v_next = has_near && need_vec_w2v_next_;
    if (t.has_vec_in() &&
        (do_w2v_left || do_w2v_right || do_w2v_prev || do_w2v_next)) {
      if (do_w2v_left || do_w2v_prev) {
        const size_t m_l = left_miss_idxs.size();
        const bool need_cos_max =
            do_w2v_left && FindRawSlot("vec_w2v.cos_max") >= 0;
        const bool need_cos_mean =
            do_w2v_left && FindRawSlot("vec_w2v.cos_mean") >= 0;
        std::vector<absl::Span<const float>> xv;
        std::vector<int32_t> xv_ids;
        if (do_w2v_left) {
          xv.reserve(ctx_all.size());
          xv_ids.reserve(ctx_all.size());
          for (const auto& w : ctx_all) {
            auto v = memo->InUnitOfStr(w);
            if (!v.empty()) {
              xv.push_back(v);
              xv_ids.push_back(memo->IdOfStr(w));
            }
          }
        }
        std::vector<float> m_mean;
        const bool has_m_mean = need_cos_mean && MeanUnitInto(xv, &m_mean);
        std::vector<float> prev_mean;
        bool has_prev_mean = false;
        if (do_w2v_prev && !near_left.empty()) {
          std::vector<absl::Span<const float>> pv;
          for (const auto& w : near_left) {
            auto v = memo->InUnitOfStr(w);
            if (!v.empty()) pv.push_back(v);
          }
          has_prev_mean = MeanUnitInto(pv, &prev_mean);
        }
        std::vector<double> cmean(need_cos_mean ? m_l : 0, kNaN);
        std::vector<double> cmax(need_cos_max ? m_l : 0, kNaN);
        std::vector<double> cprev(do_w2v_prev ? m_l : 0, kNaN);
        for (size_t u = 0; u < m_l; ++u) {
          const int i = left_miss_idxs[u];
          const auto c = cv_in_unit[i];
          if (c.empty()) continue;
          const int32_t cid_i = cid[i];
          if (!xv.empty()) {
            if (has_m_mean) {
              cmean[u] = static_cast<double>(DotF32(c, m_mean));
            }
            if (need_cos_max) {
              float best = -std::numeric_limits<float>::infinity();
              for (size_t xi = 0; xi < xv.size(); ++xi) {
                best = std::max(
                    best, dot_cached(kDotTagInIn, cid_i, xv_ids[xi], c, xv[xi]));
              }
              cmax[u] = static_cast<double>(best);
            }
          }
          if (has_prev_mean) {
            cprev[u] = static_cast<double>(DotF32(c, prev_mean));
          }
        }
        if (need_cos_mean) {
          WriteRaw(entries, left_miss_idxs, "vec_w2v.cos_mean", cmean);
        }
        if (need_cos_max) {
          WriteRaw(entries, left_miss_idxs, "vec_w2v.cos_max", cmax);
        }
        if (do_w2v_prev) {
          WriteRaw(entries, left_miss_idxs, "vec_w2v.cos_prev", cprev);
        }
      }
      if (do_w2v_next) {
        const size_t m_n = part_a_miss_idxs.size();
        std::vector<double> cnext(m_n, kNaN);
        for (size_t u = 0; u < m_n; ++u) {
          const int i = part_a_miss_idxs[u];
          const auto c = cv_in_unit[i];
          if (c.empty()) continue;
          const auto nm = memo->PairInUnitMean(cands[i].n1_idx, cands[i].n2_idx);
          if (!nm.empty()) cnext[u] = static_cast<double>(DotF32(c, nm));
        }
        WriteRaw(entries, part_a_miss_idxs, "vec_w2v.cos_next", cnext);
      }
      if (do_w2v_right) {
        const size_t m_r = rctx_miss_idxs.size();
        const bool need_rcos_max = FindRawSlot("vec_w2v.rcos_max") >= 0;
        const bool need_rcos_mean = FindRawSlot("vec_w2v.rcos_mean") >= 0;
        std::vector<double> rcmean(need_rcos_mean ? m_r : 0, kNaN);
        std::vector<double> rcmax(need_rcos_max ? m_r : 0, kNaN);
        for (size_t u = 0; u < m_r; ++u) {
          const int i = rctx_miss_idxs[u];
          const auto c = cv_in_unit[i];
          if (c.empty()) continue;
          const int32_t cid_i = cid[i];
          const int32_t n1_idx = cands[i].n1_idx;
          if (need_rcos_mean) {
            const auto rm = memo->RvInUnitMean(n1_idx);
            if (!rm.empty()) rcmean[u] = static_cast<double>(DotF32(c, rm));
          }
          if (need_rcos_max) {
            const auto r_idxs = memo->RctxWordIdxsFrom(n1_idx);
            float best = -std::numeric_limits<float>::infinity();
            bool any_r = false;
            for (int32_t w_idx : r_idxs) {
              const auto x = memo->InUnitOfWord(w_idx);
              if (x.empty()) continue;
              any_r = true;
              best = std::max(
                  best,
                  dot_cached(kDotTagInIn, cid_i, memo->IdOfWord(w_idx), c, x));
            }
            if (any_r) rcmax[u] = static_cast<double>(best);
          }
        }
        if (need_rcos_mean) {
          WriteRaw(entries, rctx_miss_idxs, "vec_w2v.rcos_mean", rcmean);
        }
        if (need_rcos_max) {
          WriteRaw(entries, rctx_miss_idxs, "vec_w2v.rcos_max", rcmax);
        }
      }
    }
  }

  std::optional<CharLpContext> char_ctx;
  if (has_near && need_char_ctx) {
    char_ctx.emplace(t, *memo);
  }

  // ==================== 4. ngram / cngram (Near) ====================
  if (has_near && (need_ngram_ || need_cngram_)) {
    const size_t m = part_a_miss_idxs.size();
    if (need_ngram_) {
      std::vector<double> lp_n1(m), lp_n2(m), log_tri_n1(m), log_tri_n2(m),
          lp_mean(m), n_terms(m);
      for (size_t u = 0; u < m; ++u) {
        const int i = part_a_miss_idxs[u];
        const Cand& c = cands[i];
        const int32_t ci = cid[i];
        const double lp_c_val = entries[i]->left_lp_c;
        const bool n1_empty = c.n1.empty();
        const int32_t n1c = n1_empty ? -1 : memo->IdOfWord(c.n1_idx);
        if (n1_empty) {
          lp_n1[u] = kNaN;
          log_tri_n1[u] = kNaN;
        } else {
          double tri = 0.0;
          lp_n1[u] = WordLogpVal(t, c_prev1, ci, n1c, &tri);
          log_tri_n1[u] = std::log1p(std::max(tri, 0.0));
        }
        if (c.n2.empty()) {
          lp_n2[u] = kNaN;
          log_tri_n2[u] = kNaN;
        } else {
          double tri = 0.0;
          const int32_t n2c = memo->IdOfWord(c.n2_idx);
          lp_n2[u] = WordLogpVal(t, ci, n1c, n2c, &tri);
          log_tri_n2[u] = std::log1p(std::max(tri, 0.0));
        }
        double s = 0.0;
        int cnt = 0;
        if (!std::isnan(lp_c_val)) {
          s += lp_c_val;
          ++cnt;
        }
        if (!std::isnan(lp_n1[u])) {
          s += lp_n1[u];
          ++cnt;
        }
        if (!std::isnan(lp_n2[u])) {
          s += lp_n2[u];
          ++cnt;
        }
        lp_mean[u] = (cnt == 0) ? kNaN : (s / cnt);
        n_terms[u] = static_cast<double>(cnt);
      }
      WriteRaw(entries, part_a_miss_idxs, "ngram.lp_n1", lp_n1);
      WriteRaw(entries, part_a_miss_idxs, "ngram.lp_n2", lp_n2);
      WriteRaw(entries, part_a_miss_idxs, "ngram.lp_mean", lp_mean);
      WriteRaw(entries, part_a_miss_idxs, "ngram.log_tri_n1", log_tri_n1);
      WriteRaw(entries, part_a_miss_idxs, "ngram.log_tri_n2", log_tri_n2);
      WriteRaw(entries, part_a_miss_idxs, "ngram.n_terms", n_terms);
    }
    if (need_cngram_) {
      std::vector<double> first(m), next_first(m), next_mean(m), win_mean(m),
          win_sum(m);
      for (size_t u = 0; u < m; ++u) {
        const int i = part_a_miss_idxs[u];
        const Cand& c = cands[i];
        const SurfCharLp& surf = *entries[i]->left_surf_char;
        const auto tail = char_ctx->TailCharLps(surf, c.n1_idx, c.n2_idx);
        const size_t sl = surf.lps.size();
        first[u] = (sl > 0) ? surf.lps[0] : (!tail.empty() ? tail[0] : kNaN);
        next_first[u] = !tail.empty() ? tail[0] : kNaN;
        next_mean[u] = !tail.empty() ? MeanOf(tail) : kNaN;
        const double w_sum = char_ctx->WindowSum(surf, tail);
        const size_t total_len = sl + tail.size();
        win_mean[u] =
            (total_len == 0) ? kNaN : (w_sum / static_cast<double>(total_len));
        win_sum[u] = w_sum;
      }
      WriteRaw(entries, part_a_miss_idxs, "cngram.lp_first", first);
      WriteRaw(entries, part_a_miss_idxs, "cngram.lp_next_first", next_first);
      WriteRaw(entries, part_a_miss_idxs, "cngram.lp_next_mean", next_mean);
      WriteRaw(entries, part_a_miss_idxs, "cngram.lp_window_mean", win_mean);
      WriteRaw(entries, part_a_miss_idxs, "cngram.lp_window_sum", win_sum);
    }
  }

  // ==================== 5. rfar (Rctx) ====================
  if (has_rctx && need_rfar_ && cur_rctxs != nullptr) {
    const size_t m = rctx_miss_idxs.size();
    std::vector<double> fmax(m, kNaN), fmean(m, kNaN), fmax2(m, kNaN),
        fpairs(m, 0.0), flnmax(m, 0.0), fwords(m, 0.0);
    for (size_t u = 0; u < m; ++u) {
      const int i = rctx_miss_idxs[u];
      const auto& rctx = (*cur_rctxs)[i];
      fwords[u] = static_cast<double>(rctx.size());
      double mx = kNaN, sum = 0.0, mx2 = kNaN, nmax = 0.0;
      int cnt = 0, np = 0;
      for (const auto& w : rctx) {
        auto [p, nn] = Pmi(t, cid[i], df[i], n_doc, w);
        if (nn > nmax) nmax = nn;
        if (nn > 0.0) ++np;
        if (!std::isnan(p)) {
          if (std::isnan(mx) || p > mx) mx = p;
          sum += p;
          ++cnt;
          if (nn >= 2.0 && (std::isnan(mx2) || p > mx2)) mx2 = p;
        }
      }
      fmax[u] = mx;
      fmean[u] = (cnt > 0) ? (sum / cnt) : kNaN;
      fmax2[u] = mx2;
      fpairs[u] = static_cast<double>(np);
      flnmax[u] = std::log1p(nmax);
    }
    WriteRaw(entries, rctx_miss_idxs, "rfar.pmi_max", fmax);
    WriteRaw(entries, rctx_miss_idxs, "rfar.pmi_mean", fmean);
    WriteRaw(entries, rctx_miss_idxs, "rfar.pmi_max_n2", fmax2);
    WriteRaw(entries, rctx_miss_idxs, "rfar.n_pairs", fpairs);
    WriteRaw(entries, rctx_miss_idxs, "rfar.log_n_max", flnmax);
    WriteRaw(entries, rctx_miss_idxs, "rfar.n_words", fwords);
  }

  // ==================== 6. ralt (Near) ====================
  if (has_near && need_ralt_) {
    const size_t m = part_a_miss_idxs.size();
    std::vector<double> lp_max(m, kNaN), clp_max(m, kNaN), ap_max(m, kNaN),
        cos_max(m, kNaN);
    std::vector<double> lp_gain(m, kNaN), clp_gain(m, kNaN), ap_gain(m, kNaN),
        cos_gain(m, kNaN);
    for (size_t u = 0; u < m; ++u) {
      const int i = part_a_miss_idxs[u];
      const Cand& c = cands[i];
      if (c.alts.empty()) continue;
      const size_t n_alts = c.alts.size();
      std::vector<double> lps(need_ralt_lp_ ? n_alts : 0);
      std::vector<double> clps(need_ralt_clp_ ? n_alts : 0);
      std::vector<double> aps(need_ralt_pmi_ ? n_alts : 0);
      const bool do_cos = need_ralt_cos_ && t.has_vec_in();
      std::vector<double> coses(do_cos ? n_alts : 0, kNaN);
      const auto cv_i = do_cos ? cv_in_unit[i] : absl::Span<const float>{};
      const SurfCharLp* surf_lp =
          need_ralt_clp_ ? &(*entries[i]->left_surf_char) : nullptr;
      for (size_t x = 0; x < n_alts; ++x) {
        const auto& a = c.alts[x];
        const int32_t a1_idx = c.alt_first_idxs[x];
        const int32_t a2_idx = c.alt_second_idxs[x];
        if (need_ralt_lp_) {
          const int32_t a1 = memo->IdOfWord(a1_idx);
          double tri = 0.0;
          const double l1 = WordLogpVal(t, c_prev1, cid[i], a1, &tri);
          const double l2 =
              a.second.empty()
                  ? kNaN
                  : WordLogpVal(t, cid[i], a1, memo->IdOfWord(a2_idx), &tri);
          double s = 0.0;
          int cnt = 0;
          if (!std::isnan(l1)) {
            s += l1;
            ++cnt;
          }
          if (!std::isnan(l2)) {
            s += l2;
            ++cnt;
          }
          lps[x] = (cnt == 0) ? kNaN : (s / cnt);
        }
        if (need_ralt_pmi_) {
          double best = kNaN;
          if (a1_idx >= 0 && memo->IsContentWord(a1_idx)) {
            const double p = Pmi(t, cid[i], df[i], n_doc, a.first).first;
            if (!std::isnan(p) && (std::isnan(best) || p > best)) best = p;
          }
          if (a2_idx >= 0 && memo->IsContentWord(a2_idx)) {
            const double p = Pmi(t, cid[i], df[i], n_doc, a.second).first;
            if (!std::isnan(p) && (std::isnan(best) || p > best)) best = p;
          }
          aps[x] = best;
        }
        if (do_cos && !cv_i.empty()) {
          const auto pm = memo->PairInUnitMean(a1_idx, a2_idx);
          if (!pm.empty()) coses[x] = static_cast<double>(DotF32(cv_i, pm));
        }
        if (need_ralt_clp_) {
          clps[x] = char_ctx->WindowMean(
              *surf_lp, char_ctx->TailCharLps(*surf_lp, a1_idx, a2_idx));
        }
      }
      if (need_ralt_lp_) {
        lp_max[u] = NanMax(lps);
        lp_gain[u] = lp_max[u] - lps[0];
      }
      if (need_ralt_clp_) {
        clp_max[u] = NanMax(clps);
        clp_gain[u] =
            clp_max[u] -
            char_ctx->WindowMean(
                *surf_lp, char_ctx->TailCharLps(*surf_lp, c.n1_idx, c.n2_idx));
      }
      if (need_ralt_pmi_) {
        ap_max[u] = NanMax(aps);
        ap_gain[u] = ap_max[u] - aps[0];
      }
      if (do_cos) {
        cos_max[u] = NanMax(coses);
        cos_gain[u] = cos_max[u] - coses[0];
      }
    }
    if (need_ralt_lp_) {
      WriteRaw(entries, part_a_miss_idxs, "ralt.lp_max", lp_max);
      WriteRaw(entries, part_a_miss_idxs, "ralt.lp_gain", lp_gain);
    }
    if (need_ralt_clp_) {
      WriteRaw(entries, part_a_miss_idxs, "ralt.clp_max", clp_max);
      WriteRaw(entries, part_a_miss_idxs, "ralt.clp_gain", clp_gain);
    }
    if (need_ralt_pmi_) {
      WriteRaw(entries, part_a_miss_idxs, "ralt.pmi_max", ap_max);
      WriteRaw(entries, part_a_miss_idxs, "ralt.pmi_gain", ap_gain);
    }
    if (need_ralt_cos_ && t.has_vec_in()) {
      WriteRaw(entries, part_a_miss_idxs, "ralt.cos_max", cos_max);
      WriteRaw(entries, part_a_miss_idxs, "ralt.cos_gain", cos_gain);
    }
  }

  // ==================== 7. lr.* (pool) & cbnd.* (right) ====================
  if (has_lr_pool && (need_lr_n_ || need_lr_pmi_)) {
    const size_t m = lr_pool_miss_idxs.size();
    const size_t m_len = cur_lrctx.size();
    if (need_lr_n_ && !need_lr_pmi_) {
      std::vector<double> nw(m, static_cast<double>(m_len));
      WriteRaw(entries, lr_pool_miss_idxs, "lr.n_words", nw);
    } else {
      std::vector<double> n_words(m, static_cast<double>(m_len));
      std::vector<double> p_max(m), p_2nd(m), p_pos_2nd(m), p_top2(m, 0.0),
          p_pos_sum(m, 0.0);
      for (size_t u = 0; u < m; ++u) {
        const int i = lr_pool_miss_idxs[u];
        if (m_len == 0) {
          p_max[u] = kNaN;
          p_2nd[u] = kNaN;
          p_pos_2nd[u] = kNaN;
          p_top2[u] = kNaN;
          p_pos_sum[u] = kNaN;
          continue;
        }
        std::vector<double> valid, pos;
        for (const auto& w : cur_lrctx) {
          const double v = Pmi(t, cid[i], df[i], n_doc, w).first;
          if (!std::isnan(v)) {
            valid.push_back(v);
            if (v > 0.0) pos.push_back(v);
          }
        }
        std::sort(valid.begin(), valid.end(), std::greater<double>());
        std::sort(pos.begin(), pos.end(), std::greater<double>());
        p_max[u] = !valid.empty() ? valid[0] : kNaN;
        p_2nd[u] = (valid.size() >= 2) ? valid[1] : kNaN;
        p_pos_2nd[u] = (pos.size() >= 2) ? pos[1] : 0.0;
        for (size_t idx = 0; idx < pos.size(); ++idx) {
          p_pos_sum[u] += pos[idx];
          if (idx < 2) p_top2[u] += pos[idx];
        }
      }
      WriteRaw(entries, lr_pool_miss_idxs, "lr.n_words", n_words);
      WriteRaw(entries, lr_pool_miss_idxs, "lr.pmi_max", p_max);
      WriteRaw(entries, lr_pool_miss_idxs, "lr.pmi_2nd", p_2nd);
      WriteRaw(entries, lr_pool_miss_idxs, "lr.pmi_pos_2nd", p_pos_2nd);
      WriteRaw(entries, lr_pool_miss_idxs, "lr.pmi_top2_sum", p_top2);
      WriteRaw(entries, lr_pool_miss_idxs, "lr.pmi_pos_sum", p_pos_sum);
    }
  }
  if (has_lr_pool && t.has_vec_in() && need_lr_cos_) {
    const size_t m = lr_pool_miss_idxs.size();
    std::vector<absl::Span<const float>> pv(cur_lrctx.size());
    std::vector<int32_t> pv_ids(cur_lrctx.size());
    size_t n_vec = 0;
    for (size_t x = 0; x < cur_lrctx.size(); ++x) {
      pv[x] = memo->InUnitOfStr(cur_lrctx[x]);
      pv_ids[x] = memo->IdOfStr(cur_lrctx[x]);
      if (!pv[x].empty()) ++n_vec;
    }
    const bool need_pos_sum = FindRawSlot("lr.cos_pos_sum") >= 0;
    std::vector<double> c_max(m), c_2nd(m), c_top2(m), c_pos_sum(m, 0.0);
    std::vector<double> pos_arr(need_pos_sum ? n_vec : 0);
    for (size_t u = 0; u < m; ++u) {
      const int i = lr_pool_miss_idxs[u];
      const auto cv_i = cv_in_unit[i];
      if (n_vec == 0 || cv_i.empty()) {
        c_max[u] = kNaN;
        c_2nd[u] = kNaN;
        c_top2[u] = kNaN;
        c_pos_sum[u] = kNaN;
        continue;
      }
      const int32_t cid_i = cid[i];
      double max1 = -std::numeric_limits<double>::infinity();
      double max2 = -std::numeric_limits<double>::infinity();
      size_t v_cnt = 0;
      double pos1 = 0.0, pos2 = 0.0;
      size_t p_cnt = 0;
      for (size_t pi = 0; pi < pv.size(); ++pi) {
        if (pv[pi].empty()) continue;
        const double v = static_cast<double>(
            dot_cached(kDotTagInIn, cid_i, pv_ids[pi], cv_i, pv[pi]));
        ++v_cnt;
        if (v > max1) {
          max2 = max1;
          max1 = v;
        } else if (v > max2) {
          max2 = v;
        }
        if (v > 0.0) {
          if (v > pos1) {
            pos2 = pos1;
            pos1 = v;
          } else if (v > pos2) {
            pos2 = v;
          }
          if (need_pos_sum) pos_arr[p_cnt] = v;
          ++p_cnt;
        }
      }
      c_max[u] = (v_cnt >= 1) ? max1 : kNaN;
      c_2nd[u] = (v_cnt >= 2) ? max2 : kNaN;
      c_top2[u] = pos1 + pos2;
      if (need_pos_sum && p_cnt > 0) {
        std::sort(pos_arr.begin(), pos_arr.begin() + p_cnt);
        double ps = 0.0;
        for (size_t idx = p_cnt; idx > 0; --idx) ps += pos_arr[idx - 1];
        c_pos_sum[u] = ps;
      }
    }
    WriteRaw(entries, lr_pool_miss_idxs, "lr.cos_max", c_max);
    WriteRaw(entries, lr_pool_miss_idxs, "lr.cos_2nd", c_2nd);
    WriteRaw(entries, lr_pool_miss_idxs, "lr.cos_top2_sum", c_top2);
    WriteRaw(entries, lr_pool_miss_idxs, "lr.cos_pos_sum", c_pos_sum);
  }

  if (!cbnd_miss_idxs.empty() && (need_cbnd_ || need_mit_cb_)) {
    const size_t m = cbnd_miss_idxs.size();
    if (need_cbnd_) {
      std::vector<double> right_lp(m), right_rev_lp(m), right_pmi(m),
          right_pmi_zero(m), both_lp(m), both_pmi(m);
      for (size_t u = 0; u < m; ++u) {
        const int i = cbnd_miss_idxs[u];
        const Cand& c = cands[i];
        const CandEntry* e = entries[i];
        const double l_lp = e->cbnd_left_lp;
        const double l_pmi_zero = e->cbnd_left_pmi_zero;
        if (c.surface.empty() || !e->cbnd_last_cp_valid) {
          right_lp[u] = kNaN;
          right_rev_lp[u] = kNaN;
          right_pmi[u] = kNaN;
          right_pmi_zero[u] = kNaN;
        } else {
          const uint32_t cl = e->cbnd_last_cp;
          const std::string& nxt_raw = (c.len == d0_len) ? d0_n1 : c.n1;
          const uint32_t nr_cp =
              nxt_raw.empty() ? kEosChar : NumClassCp(FirstCodePoint(nxt_raw));
          const auto rs = CharPairStats(t, cl, nr_cp);
          right_lp[u] = rs[0];
          right_rev_lp[u] = rs[1];
          right_pmi[u] = rs[2];
          right_pmi_zero[u] = rs[3];
        }
        both_lp[u] = l_lp + right_lp[u];
        const bool ok_l = !std::isnan(l_pmi_zero);
        const bool ok_r = !std::isnan(right_pmi_zero[u]);
        if (ok_l && ok_r) {
          both_pmi[u] = l_pmi_zero + right_pmi_zero[u];
        } else if (ok_l) {
          both_pmi[u] = l_pmi_zero;
        } else if (ok_r) {
          both_pmi[u] = right_pmi_zero[u];
        } else {
          both_pmi[u] = kNaN;
        }
      }
      WriteRaw(entries, cbnd_miss_idxs, "cbnd.right_lp", right_lp);
      WriteRaw(entries, cbnd_miss_idxs, "cbnd.right_rev_lp", right_rev_lp);
      WriteRaw(entries, cbnd_miss_idxs, "cbnd.right_pmi", right_pmi);
      WriteRaw(entries, cbnd_miss_idxs, "cbnd.right_pmi_zero", right_pmi_zero);
      WriteRaw(entries, cbnd_miss_idxs, "cbnd.both_lp_sum", both_lp);
      WriteRaw(entries, cbnd_miss_idxs, "cbnd.both_pmi_sum", both_pmi);
    }
    if (need_mit_cb_) {
      std::vector<double> right_sppmi(m), both_sppmi(m);
      for (size_t u = 0; u < m; ++u) {
        const int i = cbnd_miss_idxs[u];
        const Cand& c = cands[i];
        const CandEntry* e = entries[i];
        if (c.surface.empty() || !e->cbnd_last_cp_valid) {
          right_sppmi[u] = kNaN;
          both_sppmi[u] = kNaN;
          continue;
        }
        const uint32_t cl = e->cbnd_last_cp;
        const std::string& nxt_raw = (c.len == d0_len) ? d0_n1 : c.n1;
        const uint32_t nr_cp =
            nxt_raw.empty() ? kEosChar : NumClassCp(FirstCodePoint(nxt_raw));
        const double r_s = CharSppmi(t, cl, nr_cp);
        right_sppmi[u] = r_s;
        both_sppmi[u] = e->cbnd_left_sppmi + r_s;
      }
      WriteRaw(entries, cbnd_miss_idxs, "cbnd.right_sppmi", right_sppmi);
      WriteRaw(entries, cbnd_miss_idxs, "cbnd.both_sppmi_sum", both_sppmi);
    }
  }

  // ==================== 8. mitFeatures (cand_end, pmi, ng, cng) ====================
  if (has_near && need_mit_cand_end_) {
    std::vector<double> ce(part_a_miss_idxs.size());
    for (size_t u = 0; u < part_a_miss_idxs.size(); ++u) {
      ce[u] = cands[part_a_miss_idxs[u]].n1.empty() ? 1.0 : 0.0;
    }
    WriteRaw(entries, part_a_miss_idxs, "mozc.cand_end", ce);
  }
  if (has_near && need_mit_right_) {
    const size_t m = part_a_miss_idxs.size();
    std::vector<double> right_max(m);
    for (size_t u = 0; u < m; ++u) {
      const int i = part_a_miss_idxs[u];
      bool any_c = false;
      double mx = 0.0;
      const std::string& n1s = cands[i].n1;
      const std::string& n2s = cands[i].n2;
      if (!n1s.empty() && IsContent(n1s)) {
        any_c = true;
        const double s = PairStats(t, cid[i], df[i], n_doc, n1s).sppmi;
        if (s > mx) mx = s;
      }
      if (!n2s.empty() && IsContent(n2s)) {
        any_c = true;
        const double s = PairStats(t, cid[i], df[i], n_doc, n2s).sppmi;
        if (s > mx) mx = s;
      }
      right_max[u] = any_c ? mx : kNaN;
    }
    WriteRaw(entries, part_a_miss_idxs, "right.sppmi_max", right_max);
  }
  if (has_rctx && need_mit_rfar_ && cur_rctxs != nullptr) {
    const size_t m = rctx_miss_idxs.size();
    std::vector<double> rfar_max(m), rfar_mean(m), rfar_decay(m);
    for (size_t u = 0; u < m; ++u) {
      const int i = rctx_miss_idxs[u];
      const auto& ws = (*cur_rctxs)[i];
      if (ws.empty()) {
        rfar_max[u] = kNaN;
        rfar_mean[u] = kNaN;
        rfar_decay[u] = kNaN;
        continue;
      }
      double mx = 0.0, sm = 0.0, dsm = 0.0;
      for (size_t x = 0; x < ws.size(); ++x) {
        const double s = PairStats(t, cid[i], df[i], n_doc, ws[x]).sppmi;
        if (s > mx) mx = s;
        sm += s;
        dsm += s / std::sqrt(static_cast<double>(x + 1));
      }
      rfar_max[u] = mx;
      rfar_mean[u] = sm / static_cast<double>(ws.size());
      rfar_decay[u] = dsm;
    }
    WriteRaw(entries, rctx_miss_idxs, "rfar.sppmi_max", rfar_max);
    WriteRaw(entries, rctx_miss_idxs, "rfar.sppmi_mean", rfar_mean);
    WriteRaw(entries, rctx_miss_idxs, "rfar.sppmi_decay_sum", rfar_decay);
  }

  if (has_near && need_mit_ng_) {
    const size_t m = part_a_miss_idxs.size();
    std::vector<double> ralt_sppmi_max(need_mit_ralt_sppmi_ ? m : 0);
    std::vector<double> ralt_sppmi_gain(need_mit_ralt_sppmi_ ? m : 0);
    std::vector<double> ralt_clp_max_full(need_mit_ralt_clp_ ? m : 0);
    std::vector<double> ralt_clp_gain_z(need_mit_ralt_clp_ ? m : 0);
    std::vector<double> ralt_wlp_max(need_mit_ralt_wlp_ ? m : 0);
    std::vector<double> ralt_lp_max_eos(need_mit_ralt_wlp_ ? m : 0);
    std::vector<double> ralt_lp_gain_z(need_mit_ralt_wlp_ ? m : 0);
    std::vector<double> lp_mean_s(need_mit_ng_safe_n2_ ? m : 0);
    std::vector<double> lpn1_eos(need_mit_ng_safe_n1_ ? m : 0);
    std::vector<double> lp_chain_eos(need_mit_ng_safe_n2_ ? m : 0);
    std::vector<double> log_tri_n1_eos(need_mit_ng_safe_n1_ ? m : 0);

    for (size_t u = 0; u < m; ++u) {
      const int i = part_a_miss_idxs[u];
      const Cand& c = cands[i];
      const int32_t ci = cid[i];
      const double lpc_safe = entries[i]->left_lp_c_safe;

      if (need_mit_ralt_sppmi_ || need_mit_ralt_clp_ || need_mit_ralt_wlp_) {
        const size_t n_alts = c.alts.size();
        const SurfCharLp* surf_lp =
            need_mit_ralt_clp_ ? &(*entries[i]->left_surf_char) : nullptr;
        if (n_alts == 0) {
          if (need_mit_ralt_sppmi_) {
            ralt_sppmi_max[u] = kNaN;
            ralt_sppmi_gain[u] = 0.0;
          }
          if (need_mit_ralt_clp_) {
            ralt_clp_max_full[u] =
                !surf_lp->lps.empty()
                    ? (surf_lp->sum / static_cast<double>(surf_lp->lps.size()))
                    : kFloor;
            ralt_clp_gain_z[u] = 0.0;
          }
          if (need_mit_ralt_wlp_) {
            double tri = 0.0;
            ralt_wlp_max[u] = lpc_safe;
            ralt_lp_max_eos[u] =
                WordLogpSafeVal(t, c_prev1, ci, t.EOS(), &tri);
            ralt_lp_gain_z[u] = 0.0;
          }
        } else {
          bool has_alt_content = false;
          std::vector<double> aps(need_mit_ralt_sppmi_ ? n_alts : 0);
          std::vector<double> cms(need_mit_ralt_clp_ ? n_alts : 0);
          std::vector<double> wlps(need_mit_ralt_wlp_ ? n_alts : 0);
          std::vector<double> lps(need_mit_ralt_wlp_ ? n_alts : 0);
          for (size_t idx = 0; idx < n_alts; ++idx) {
            const auto& a = c.alts[idx];
            const int32_t a1_idx = c.alt_first_idxs[idx];
            const int32_t a2_idx = c.alt_second_idxs[idx];
            if (need_mit_ralt_sppmi_) {
              double best_s = 0.0;
              if (a1_idx >= 0 && memo->IsContentWord(a1_idx)) {
                has_alt_content = true;
                const double s = PairStats(t, ci, df[i], n_doc, a.first).sppmi;
                if (s > best_s) best_s = s;
              }
              if (a2_idx >= 0 && memo->IsContentWord(a2_idx)) {
                has_alt_content = true;
                const double s = PairStats(t, ci, df[i], n_doc, a.second).sppmi;
                if (s > best_s) best_s = s;
              }
              aps[idx] = best_s;
            }
            if (need_mit_ralt_clp_) {
              const auto tail = char_ctx->TailCharLps(*surf_lp, a1_idx, a2_idx);
              cms[idx] = (surf_lp->lps.size() + tail.size() > 0)
                             ? char_ctx->WindowMean(*surf_lp, tail)
                             : kFloor;
            }
            if (need_mit_ralt_wlp_) {
              double tri = 0.0;
              const int32_t n1 = memo->IdOfWord(a1_idx);
              const double l1 = WordLogpSafeVal(t, c_prev1, ci, n1, &tri);
              if (!a.second.empty()) {
                const int32_t n2c = memo->IdOfWord(a2_idx);
                const double l2 = WordLogpSafeVal(t, ci, n1, n2c, &tri);
                wlps[idx] = (lpc_safe + l1 + l2) / 3.0;
                lps[idx] = (l1 + l2) / 2.0;
              } else {
                wlps[idx] = (lpc_safe + l1) / 2.0;
                lps[idx] = l1;
              }
            }
          }
          if (need_mit_ralt_sppmi_) {
            if (has_alt_content) {
              ralt_sppmi_max[u] = NanMax(aps);
              ralt_sppmi_gain[u] = ralt_sppmi_max[u] - aps[0];
            } else {
              ralt_sppmi_max[u] = kNaN;
              ralt_sppmi_gain[u] = 0.0;
            }
          }
          if (need_mit_ralt_clp_) {
            ralt_clp_max_full[u] = NanMax(cms);
            const auto tail0 =
                char_ctx->TailCharLps(*surf_lp, c.n1_idx, c.n2_idx);
            const size_t total0 = surf_lp->lps.size() + tail0.size();
            const double c0 =
                (total0 > 0) ? char_ctx->WindowMean(*surf_lp, tail0) : kNaN;
            ralt_clp_gain_z[u] = (total0 > 0 && !std::isnan(c0) &&
                                  !std::isnan(ralt_clp_max_full[u]))
                                     ? (ralt_clp_max_full[u] - c0)
                                     : 0.0;
          }
          if (need_mit_ralt_wlp_) {
            ralt_wlp_max[u] = NanMax(wlps);
            ralt_lp_max_eos[u] = NanMax(lps);
            ralt_lp_gain_z[u] = ralt_lp_max_eos[u] - lps[0];
          }
        }
      }

      if (need_mit_ng_safe_n1_) {
        if (!c.n1.empty()) {
          double tri1_e = 0.0;
          const int32_t n1 = memo->IdOfWord(c.n1_idx);
          const double l1_e = WordLogpSafeVal(t, c_prev1, ci, n1, &tri1_e);
          lpn1_eos[u] = l1_e;
          log_tri_n1_eos[u] = std::log1p(std::max(tri1_e, 0.0));
          if (need_mit_ng_safe_n2_) {
            double tri2 = 0.0;
            if (!c.n2.empty()) {
              const int32_t n2 = memo->IdOfWord(c.n2_idx);
              const double lpn2 = WordLogpSafeVal(t, ci, n1, n2, &tri2);
              lp_mean_s[u] = (lpc_safe + l1_e + lpn2) / 3.0;
              lp_chain_eos[u] = lp_mean_s[u];
            } else {
              const double lp_eos2 = WordLogpSafeVal(t, ci, n1, t.EOS(), &tri2);
              lp_mean_s[u] = (lpc_safe + l1_e) / 2.0;
              lp_chain_eos[u] = (lpc_safe + l1_e + lp_eos2) / 3.0;
            }
          }
        } else {
          double tri1_e = 0.0;
          const double l1_e = WordLogpSafeVal(t, c_prev1, ci, t.EOS(), &tri1_e);
          lpn1_eos[u] = l1_e;
          log_tri_n1_eos[u] = std::log1p(std::max(tri1_e, 0.0));
          if (need_mit_ng_safe_n2_) {
            lp_mean_s[u] = lpc_safe;
            lp_chain_eos[u] = (lpc_safe + l1_e) / 2.0;
          }
        }
      }
    }
    if (need_mit_ralt_sppmi_) {
      WriteRaw(entries, part_a_miss_idxs, "ralt.sppmi_max", ralt_sppmi_max);
      WriteRaw(entries, part_a_miss_idxs, "ralt.sppmi_gain", ralt_sppmi_gain);
    }
    if (need_mit_ralt_clp_) {
      WriteRaw(entries, part_a_miss_idxs, "ralt.clp_max_full",
               ralt_clp_max_full);
      WriteRaw(entries, part_a_miss_idxs, "ralt.clp_gain_z", ralt_clp_gain_z);
    }
    if (need_mit_ralt_wlp_) {
      WriteRaw(entries, part_a_miss_idxs, "ralt.wlp_max", ralt_wlp_max);
      WriteRaw(entries, part_a_miss_idxs, "ralt.lp_max_eos", ralt_lp_max_eos);
      WriteRaw(entries, part_a_miss_idxs, "ralt.lp_gain_z", ralt_lp_gain_z);
    }
    if (need_mit_ng_safe_n2_) {
      WriteRaw(entries, part_a_miss_idxs, "ngram.lp_mean_safe", lp_mean_s);
      WriteRaw(entries, part_a_miss_idxs, "ngram.lp_chain_eos", lp_chain_eos);
    }
    if (need_mit_ng_safe_n1_) {
      WriteRaw(entries, part_a_miss_idxs, "ngram.lp_n1_eos", lpn1_eos);
      WriteRaw(entries, part_a_miss_idxs, "ngram.log_tri_n1_eos",
               log_tri_n1_eos);
    }
  }

  if (has_near && need_mit_cng_) {
    const size_t m = part_a_miss_idxs.size();
    std::vector<double> next_first_eos(m), next_mean_eos(m);
    for (size_t u = 0; u < m; ++u) {
      const int i = part_a_miss_idxs[u];
      const Cand& c = cands[i];
      const SurfCharLp& surf = *entries[i]->left_surf_char;
      const auto tail = c.n1.empty()
                            ? char_ctx->EosTailLps(surf)
                            : char_ctx->TailCharLps(surf, c.n1_idx, c.n2_idx);
      if (!tail.empty()) {
        next_first_eos[u] = tail[0];
        next_mean_eos[u] = MeanOf(tail);
      } else {
        next_first_eos[u] = kFloor;
        next_mean_eos[u] = kFloor;
      }
    }
    WriteRaw(entries, part_a_miss_idxs, "cngram.lp_next_first_eos",
             next_first_eos);
    WriteRaw(entries, part_a_miss_idxs, "cngram.lp_next_mean_eos",
             next_mean_eos);
  }

  // ==================== 9. mitLRP / mitW2V ====================
  if (has_lr_dist && need_mit_lrp_) {
    const size_t m = lr_dist_miss_idxs.size();
    const size_t m_len = cur_lr_words.size();
    std::vector<double> sp_max(m, kNaN), sp_top2(m, kNaN), sp_pos_sum(m, kNaN),
        sp_mean(m, kNaN), sp_decay(m, kNaN), fpmi_mean(m, kNaN),
        fpmi_min(m, kNaN);
    if (m_len > 0) {
      for (size_t u = 0; u < m; ++u) {
        const int i = lr_dist_miss_idxs[u];
        double top1 = 0.0, top2 = 0.0, pos_sum = 0.0, d_sum = 0.0;
        double fp_sum = 0.0;
        int fp_cnt = 0;
        double fp_min = std::numeric_limits<double>::infinity();
        for (size_t x = 0; x < m_len; ++x) {
          const auto ps = PairStats(t, cid[i], df[i], n_doc, cur_lr_words[x]);
          const double s = ps.sppmi;
          if (s >= top1) {
            top2 = top1;
            top1 = s;
          } else if (s > top2) {
            top2 = s;
          }
          pos_sum += s;
          d_sum += cur_lr_w[x] * s;
          if (ps.has_w) {
            fp_sum += ps.fpmi;
            ++fp_cnt;
            if (ps.fpmi < fp_min) fp_min = ps.fpmi;
          }
        }
        sp_max[u] = top1;
        sp_top2[u] = top1 + top2;
        sp_pos_sum[u] = pos_sum;
        sp_mean[u] = pos_sum / static_cast<double>(m_len);
        sp_decay[u] = d_sum;
        if (fp_cnt > 0) {
          fpmi_mean[u] = fp_sum / static_cast<double>(fp_cnt);
          fpmi_min[u] = fp_min;
        }
      }
    }
    WriteRaw(entries, lr_dist_miss_idxs, "lr.sppmi_max", sp_max);
    WriteRaw(entries, lr_dist_miss_idxs, "lr.sppmi_top2_sum", sp_top2);
    WriteRaw(entries, lr_dist_miss_idxs, "lr.sppmi_pos_sum", sp_pos_sum);
    WriteRaw(entries, lr_dist_miss_idxs, "lr.sppmi_mean", sp_mean);
    WriteRaw(entries, lr_dist_miss_idxs, "lr.sppmi_decay_sum", sp_decay);
    WriteRaw(entries, lr_dist_miss_idxs, "lr.fpmi_mean", fpmi_mean);
    WriteRaw(entries, lr_dist_miss_idxs, "lr.fpmi_min", fpmi_min);
  }

  {
    const bool do_mit_w2v_ralt = has_near && need_mit_w2v_ralt_;
    const bool do_mit_w2v_dist = has_lr_dist && need_mit_w2v_dist_;
    const bool do_mit_w2v_near = has_near && need_mit_w2v_near_;
    if (t.has_vec_in() &&
        (do_mit_w2v_ralt || do_mit_w2v_dist || do_mit_w2v_near)) {
      if (do_mit_w2v_ralt) {
        const size_t m = part_a_miss_idxs.size();
        std::vector<double> cos_gain_z(m);
        for (size_t u = 0; u < m; ++u) {
          const int i = part_a_miss_idxs[u];
          const Cand& c = cands[i];
          const auto cv_i = cv_in_unit[i];
          if (cv_i.empty()) {
            cos_gain_z[u] = kNaN;
            continue;
          }
          if (c.alts.size() <= 1) {
            cos_gain_z[u] = 0.0;
            continue;
          }
          std::vector<double> acos(c.alts.size(), kNaN);
          for (size_t idx = 0; idx < c.alts.size(); ++idx) {
            const auto pm = memo->PairInUnitMean(c.alt_first_idxs[idx],
                                                 c.alt_second_idxs[idx]);
            if (!pm.empty()) acos[idx] = static_cast<double>(DotF32(cv_i, pm));
          }
          const double mx = NanMax(acos);
          if (std::isnan(mx)) {
            cos_gain_z[u] = 0.0;
          } else if (!std::isnan(acos[0])) {
            cos_gain_z[u] = mx - acos[0];
          } else {
            cos_gain_z[u] = std::max(0.0, mx);
          }
        }
        WriteRaw(entries, part_a_miss_idxs, "ralt.cos_gain_z", cos_gain_z);
      }
      if (do_mit_w2v_dist) {
        const size_t m_d = lr_dist_miss_idxs.size();
        const bool do_dist_mean = need_mit_w2v_dist_mean_;
        const bool do_dist_decay = need_mit_w2v_dist_decay_;
        std::vector<absl::Span<const float>> lr_vecs;
        std::vector<float> lr_vec_w;
        lr_vecs.reserve(cur_lr_words.size());
        if (do_dist_decay) lr_vec_w.reserve(cur_lr_words.size());
        for (size_t x = 0; x < cur_lr_words.size(); ++x) {
          const auto r = memo->InUnitOfStr(cur_lr_words[x]);
          if (!r.empty()) {
            lr_vecs.push_back(r);
            if (do_dist_decay) lr_vec_w.push_back(static_cast<float>(cur_lr_w[x]));
          }
        }
        std::vector<float> m_mean, m_decay;
        const bool has_mean = do_dist_mean && MeanUnitInto(lr_vecs, &m_mean);
        const bool has_decay =
            do_dist_decay &&
            DecayUnitInto(lr_vecs, lr_vec_w, static_cast<size_t>(t.dim()),
                          &m_decay);
        std::vector<double> lr_cos_mean(do_dist_mean ? m_d : 0, kNaN);
        std::vector<double> lr_cos_decay(do_dist_decay ? m_d : 0, kNaN);
        for (size_t u = 0; u < m_d; ++u) {
          const auto cv_i = cv_in_unit[lr_dist_miss_idxs[u]];
          if (do_dist_mean && !cv_i.empty() && has_mean) {
            lr_cos_mean[u] = static_cast<double>(DotF32(cv_i, m_mean));
          }
          if (do_dist_decay && !cv_i.empty() && has_decay) {
            lr_cos_decay[u] = static_cast<double>(DotF32(cv_i, m_decay));
          }
        }
        if (do_dist_mean) {
          WriteRaw(entries, lr_dist_miss_idxs, "lr.cos_mean", lr_cos_mean);
        }
        if (do_dist_decay) {
          WriteRaw(entries, lr_dist_miss_idxs, "lr.cos_decay_mean",
                   lr_cos_decay);
        }
      }
      if (do_mit_w2v_near) {
        const size_t m_n = part_a_miss_idxs.size();
        std::vector<absl::Span<const float>> near_left_vecs;
        for (const auto& w : near_left) {
          const auto v = memo->InUnitOfStr(w);
          if (!v.empty()) near_left_vecs.push_back(v);
        }
        std::vector<absl::Span<const float>> near_buf;
        near_buf.reserve(near_left_vecs.size() + 2);
        absl::flat_hash_map<uint64_t, std::optional<std::vector<float>>>
            near_mean_memo;
        std::vector<double> lr_cos_near(m_n, kNaN);
        for (size_t u = 0; u < m_n; ++u) {
          const int i = part_a_miss_idxs[u];
          const auto cv_i = cv_in_unit[i];
          if (cv_i.empty()) continue;
          const int32_t n1_idx = cands[i].n1_idx;
          const int32_t n2_idx = cands[i].n2_idx;
          const uint64_t p_key =
              (static_cast<uint64_t>(static_cast<uint32_t>(n1_idx)) << 32) |
              static_cast<uint32_t>(n2_idx);
          auto it = near_mean_memo.find(p_key);
          if (it == near_mean_memo.end()) {
            near_buf = near_left_vecs;
            if (n1_idx >= 0) {
              const auto v = memo->InUnitOfWord(n1_idx);
              if (!v.empty()) near_buf.push_back(v);
            }
            if (n2_idx >= 0) {
              const auto v = memo->InUnitOfWord(n2_idx);
              if (!v.empty()) near_buf.push_back(v);
            }
            std::optional<std::vector<float>> nm;
            std::vector<float> tmp;
            if (!near_buf.empty() && MeanUnitInto(near_buf, &tmp)) {
              nm = std::move(tmp);
            }
            it = near_mean_memo.emplace(p_key, std::move(nm)).first;
          }
          if (it->second.has_value()) {
            lr_cos_near[u] = static_cast<double>(DotF32(cv_i, *it->second));
          }
        }
        WriteRaw(entries, part_a_miss_idxs, "lr.cos_near", lr_cos_near);
      }
    }
  }

  // ==================== 10. cwn right & decay-only ====================
  if (t.has_cwn() && need_cwn_ && cwn_tails != nullptr) {
    if (!cwn_full_miss_idxs.empty()) {
      const size_t m = cwn_full_miss_idxs.size();
      std::vector<std::string> left_cw(left_cwords.begin(), left_cwords.end());
      for (const auto& w : prefix_words) {
        std::string nw = NormWord(w);
        if (IsContentCword(nw)) left_cw.push_back(std::move(nw));
      }
      const absl::string_view p2 =
          (left_cw.size() >= 2) ? absl::string_view(left_cw[left_cw.size() - 2])
                                : JasmineTables::kCwnBosTok;
      const absl::string_view p1 =
          !left_cw.empty() ? absl::string_view(left_cw[left_cw.size() - 1])
                           : JasmineTables::kCwnBosTok;
      const int32_t p2_id = t.CwnId(p2);
      const int32_t p1_id = t.CwnId(p1);
      const int32_t eos_id = t.EOS();
      const double tot = static_cast<double>(t.cwn_total());

      std::vector<double> v_lp_r1_eos(m, 0.0), v_r_gain_eos(m, 0.0),
          v_r_sppmi2_eos(m, 0.0), v_r_sppmi_real(m, 0.0),
          v_bridge_sppmi3(m, 0.0), v_log_bi_cr1(m, 0.0),
          v_chain_lp_mean(m, 0.0), v_ctx_pll(m, 0.0), v_both_sppmi_sum(m, 0.0),
          v_lr_dir_sppmi_decay(m, 0.0), v_ralt_lp_max(m, 0.0),
          v_ralt_lp_gain(m, 0.0), v_ralt_sppmi_max(m, 0.0),
          v_ralt_sppmi_gain(m, 0.0);
      const int lp_c_slot = FindRawSlot("cwn.lp_c");

      absl::flat_hash_map<int32_t, double> base_r1_cache;
      int64_t tri_buf[3];
      auto get_base_r1_lp = [&](int32_t target_id) -> double {
        auto it = base_r1_cache.find(target_id);
        if (it != base_r1_cache.end()) return it->second;
        int64_t tmp_tri[3];
        const double val = CwordLogp2Id(t, p2_id, p1_id, target_id, tmp_tri);
        base_r1_cache.emplace(target_id, val);
        return val;
      };
      const bool need_cwn_ralt = need_cwn_ralt_lp_ || need_cwn_ralt_sppmi_;

      for (size_t u = 0; u < m; ++u) {
        const int orig = cwn_full_miss_idxs[u];
        const Cand& c = cands[orig];
        const CandEntry* entry = entries[orig];
        const CwnTailInfo& tail = (*cwn_tails)[orig];
        const bool is_content = entry->cwn_is_cw;
        const int32_t cid_i = entry->cwn_cw_id;
        const double c1_cw = entry->cwn_cw_c1;
        const bool r1_empty_i = tail.r1_empty;
        const int32_t r1_id = tail.r1_eos_id;
        const int32_t r2_id = tail.r2_eos_id;
        const double lp_c = entry->cwn_left_lp_c;

        if (is_content) {
          const double l_gain = entry->cwn_left_gain;
          const double lp_r1_eos =
              CwordLogp2Id(t, p1_id, cid_i, r1_id, tri_buf);
          const double rc123 = static_cast<double>(tri_buf[0]);
          const double rc12 = static_cast<double>(tri_buf[1]);
          const double rc23 = static_cast<double>(tri_buf[2]);
          const double c1_r1_eos = static_cast<double>(t.Cwn1Count(r1_id));
          const double r_gain_eos = lp_r1_eos - get_base_r1_lp(r1_id);
          const double r_sppmi2_eos =
              CwordSppmiFrom(rc23, c1_cw, c1_r1_eos, tot);
          const double bridge_sppmi3 =
              CwordSppmiFrom(rc123, rc12, c1_r1_eos, tot);

          if (!r1_empty_i) {
            v_r_sppmi_real[u] = std::max(r_sppmi2_eos, bridge_sppmi3);
            v_log_bi_cr1[u] = std::log1p(rc23);
            if (need_cwn_r2_) {
              const double lp_r2 =
                  CwordLogp2Id(t, cid_i, r1_id, r2_id, tri_buf);
              v_chain_lp_mean[u] = (lp_c + lp_r1_eos + lp_r2) / 3.0;
              const double r2g =
                  lp_r2 - CwordLogp2Id(t, p1_id, r1_id, r2_id, tri_buf);
              v_ctx_pll[u] = l_gain + r_gain_eos + r2g;
            }
          } else if (need_cwn_r2_) {
            v_chain_lp_mean[u] = (lp_c + lp_r1_eos) / 2.0;
            v_ctx_pll[u] = l_gain + r_gain_eos;
          }

          v_lp_r1_eos[u] = lp_r1_eos;
          v_r_gain_eos[u] = r_gain_eos;
          v_r_sppmi2_eos[u] = r_sppmi2_eos;
          v_bridge_sppmi3[u] = bridge_sppmi3;
          v_both_sppmi_sum[u] =
              entry->cwn_left_sppmi_max + std::max(r_sppmi2_eos, bridge_sppmi3);
        } else {
          const double base_r1 = get_base_r1_lp(r1_id);
          if (lp_c_slot >= 0) entries[orig]->raw[lp_c_slot] = base_r1;
          v_lp_r1_eos[u] = base_r1;
          if (need_cwn_r2_) {
            v_chain_lp_mean[u] =
                !r1_empty_i
                    ? ((base_r1 +
                        CwordLogp2Id(t, p1_id, r1_id, r2_id, tri_buf)) /
                       2.0)
                    : base_r1;
          }
        }

        if (need_cwn_lr_decay_) {
          if (!cwn_any_near) {
            v_lr_dir_sppmi_decay[u] = kNaN;
          } else if (is_content) {
            double sum = entry->cwn_left_decay_sum;
            for (int idx = 0; idx < tail.near_r_len; ++idx) {
              const int32_t rw_id = tail.near_r_ids[idx];
              const double c12 =
                  static_cast<double>(t.Cwn2Count(cid_i, rw_id));
              if (c12 > 0.0) {
                sum += CwordSppmiFrom(c12, c1_cw,
                                      static_cast<double>(t.Cwn1Count(rw_id)),
                                      tot) /
                       std::sqrt(static_cast<double>(idx + 1));
              }
            }
            v_lr_dir_sppmi_decay[u] = sum;
          }
        }

        if (need_cwn_ralt) {
          const size_t n_alts = c.alts.size();
          if (n_alts == 0) {
            if (need_cwn_ralt_lp_) {
              v_ralt_lp_max[u] =
                  is_content
                      ? ((lp_c +
                          CwordLogp2Id(t, p1_id, cid_i, eos_id, tri_buf)) /
                         2.0)
                      : get_base_r1_lp(eos_id);
              v_ralt_lp_gain[u] = 0.0;
            }
            v_ralt_sppmi_max[u] = 0.0;
            v_ralt_sppmi_gain[u] = 0.0;
          } else {
            const bool do_alps = need_cwn_ralt_lp_;
            const bool do_aps = need_cwn_ralt_sppmi_ && is_content;
            std::vector<double> alps(do_alps ? n_alts : 0, 0.0);
            std::vector<double> aps(do_aps ? n_alts : 0, 0.0);
            for (size_t idx = 0; idx < n_alts; ++idx) {
              const auto& a = c.alts[idx];
              int32_t acw0_id = -1, acw1_id = -1;
              int acw_sz = 0;
              if (!a.first.empty()) {
                const std::string nw = NormWord(a.first);
                if (IsContentCword(nw)) {
                  acw0_id = t.CwnId(nw);
                  acw_sz = 1;
                }
              }
              if (!a.second.empty()) {
                const std::string nw = NormWord(a.second);
                if (IsContentCword(nw)) {
                  if (acw_sz == 0) {
                    acw0_id = t.CwnId(nw);
                    acw_sz = 1;
                  } else {
                    acw1_id = t.CwnId(nw);
                    acw_sz = 2;
                  }
                }
              }
              if (is_content) {
                if (acw_sz >= 1) {
                  const double lp0 =
                      CwordLogp2Id(t, p1_id, cid_i, acw0_id, tri_buf);
                  const double a123 = static_cast<double>(tri_buf[0]);
                  const double a12 = static_cast<double>(tri_buf[1]);
                  const double a23 = static_cast<double>(tri_buf[2]);
                  if (do_aps) {
                    const double c1_a0 =
                        static_cast<double>(t.Cwn1Count(acw0_id));
                    aps[idx] = std::max(
                        CwordSppmiFrom(a23, c1_cw, c1_a0, tot),
                        CwordSppmiFrom(a123, a12, c1_a0, tot));
                  }
                  if (do_alps) {
                    if (acw_sz == 2) {
                      alps[idx] =
                          (lp_c + lp0 +
                           CwordLogp2Id(t, cid_i, acw0_id, acw1_id, tri_buf)) /
                          3.0;
                    } else if (a.second.empty()) {
                      alps[idx] =
                          (lp_c + lp0 +
                           CwordLogp2Id(t, cid_i, acw0_id, eos_id, tri_buf)) /
                          3.0;
                    } else {
                      alps[idx] = (lp_c + lp0) / 2.0;
                    }
                  }
                } else if (do_alps) {
                  alps[idx] =
                      a.second.empty()
                          ? ((lp_c +
                              CwordLogp2Id(t, p1_id, cid_i, eos_id, tri_buf)) /
                             2.0)
                          : lp_c;
                }
              } else if (do_alps) {
                if (acw_sz == 2) {
                  alps[idx] =
                      (get_base_r1_lp(acw0_id) +
                       CwordLogp2Id(t, p1_id, acw0_id, acw1_id, tri_buf)) /
                      2.0;
                } else if (acw_sz == 1 && a.second.empty()) {
                  alps[idx] =
                      (get_base_r1_lp(acw0_id) +
                       CwordLogp2Id(t, p1_id, acw0_id, eos_id, tri_buf)) /
                      2.0;
                } else if (acw_sz == 1) {
                  alps[idx] = get_base_r1_lp(acw0_id);
                } else if (a.second.empty()) {
                  alps[idx] = get_base_r1_lp(eos_id);
                } else {
                  alps[idx] = get_base_r1_lp(r1_id);
                }
              }
            }
            if (do_alps) {
              const double mx_lp = NanMax(alps);
              v_ralt_lp_max[u] = mx_lp;
              v_ralt_lp_gain[u] = mx_lp - alps[0];
            }
            if (do_aps) {
              const double mx_sp = NanMax(aps);
              v_ralt_sppmi_max[u] = mx_sp;
              v_ralt_sppmi_gain[u] = mx_sp - aps[0];
            }
          }
        }
      }

      WriteRaw(entries, cwn_full_miss_idxs, "cwn.lp_r1_eos", v_lp_r1_eos);
      WriteRaw(entries, cwn_full_miss_idxs, "cwn.r_gain_eos", v_r_gain_eos);
      WriteRaw(entries, cwn_full_miss_idxs, "cwn.r_sppmi2_eos", v_r_sppmi2_eos);
      WriteRaw(entries, cwn_full_miss_idxs, "cwn.r_sppmi_real", v_r_sppmi_real);
      WriteRaw(entries, cwn_full_miss_idxs, "cwn.bridge_sppmi3",
               v_bridge_sppmi3);
      WriteRaw(entries, cwn_full_miss_idxs, "cwn.log_bi_cr1", v_log_bi_cr1);
      WriteRaw(entries, cwn_full_miss_idxs, "cwn.chain_lp_mean",
               v_chain_lp_mean);
      WriteRaw(entries, cwn_full_miss_idxs, "cwn.ctx_pll", v_ctx_pll);
      WriteRaw(entries, cwn_full_miss_idxs, "cwn.both_sppmi_sum",
               v_both_sppmi_sum);
      if (need_cwn_lr_decay_) {
        WriteRaw(entries, cwn_full_miss_idxs, "cwn.lr_dir_sppmi_decay",
                 v_lr_dir_sppmi_decay);
      }
      if (need_cwn_ralt_lp_) {
        WriteRaw(entries, cwn_full_miss_idxs, "cwn.ralt_lp_max", v_ralt_lp_max);
        WriteRaw(entries, cwn_full_miss_idxs, "cwn.ralt_lp_gain",
                 v_ralt_lp_gain);
      }
      if (need_cwn_ralt_sppmi_) {
        WriteRaw(entries, cwn_full_miss_idxs, "cwn.ralt_sppmi_max",
                 v_ralt_sppmi_max);
        WriteRaw(entries, cwn_full_miss_idxs, "cwn.ralt_sppmi_gain",
                 v_ralt_sppmi_gain);
      }
    }

    if (need_cwn_lr_decay_ && !cwn_decay_miss_idxs.empty()) {
      const size_t m = cwn_decay_miss_idxs.size();
      const double tot = static_cast<double>(t.cwn_total());
      std::vector<double> v_lr_dir_sppmi_decay(m, 0.0);
      if (!cwn_any_near) {
        std::fill(v_lr_dir_sppmi_decay.begin(), v_lr_dir_sppmi_decay.end(),
                  kNaN);
      } else {
        for (size_t u = 0; u < m; ++u) {
          const int orig = cwn_decay_miss_idxs[u];
          const CandEntry* e = entries[orig];
          if (e->cwn_is_cw) {
            const int32_t cid_i = e->cwn_cw_id;
            const double c1_cw = e->cwn_cw_c1;
            double sum = e->cwn_left_decay_sum;
            const CwnTailInfo& tl = (*cwn_tails)[orig];
            for (int idx = 0; idx < tl.near_r_len; ++idx) {
              const int32_t rw_id = tl.near_r_ids[idx];
              const double c12 =
                  static_cast<double>(t.Cwn2Count(cid_i, rw_id));
              if (c12 > 0.0) {
                sum += CwordSppmiFrom(c12, c1_cw,
                                      static_cast<double>(t.Cwn1Count(rw_id)),
                                      tot) /
                       std::sqrt(static_cast<double>(idx + 1));
              }
            }
            v_lr_dir_sppmi_decay[u] = sum;
          }
        }
      }
      WriteRaw(entries, cwn_decay_miss_idxs, "cwn.lr_dir_sppmi_decay",
               v_lr_dir_sppmi_decay);
    }
  }

  // ==================== 11. ctype right (Near) ====================
  if (has_near && need_ctype_) {
    const size_t m = part_a_miss_idxs.size();
    std::vector<double> r_same(m), r_kk(m), r_hh(m), r_tata(m), r_kh(m),
        alnum_split(m);
    for (size_t u = 0; u < m; ++u) {
      const int i = part_a_miss_idxs[u];
      const Cand& c = cands[i];
      const CandEntry* e = entries[i];
      const int cl_script = e->ctype_cl_script;
      const int nxt_first_script =
          !c.n1.empty() ? RuneScript(FirstCodePoint(c.n1)) : kScriptNone;
      r_same[u] = (nxt_first_script > kScriptNone && cl_script > kScriptNone &&
                   cl_script == nxt_first_script)
                      ? 1.0
                      : 0.0;
      r_kk[u] = (cl_script == kScriptKanji && nxt_first_script == kScriptKanji)
                    ? 1.0
                    : 0.0;
      r_hh[u] = (cl_script == kScriptHira && nxt_first_script == kScriptHira)
                    ? 1.0
                    : 0.0;
      r_tata[u] = (cl_script == kScriptKata && nxt_first_script == kScriptKata)
                      ? 1.0
                      : 0.0;
      r_kh[u] = (cl_script == kScriptKanji && nxt_first_script == kScriptHira)
                    ? 1.0
                    : 0.0;
      const bool right_alnum =
          (cl_script == nxt_first_script) &&
          (cl_script == kScriptLatin || cl_script == kScriptDigit);
      alnum_split[u] = (e->ctype_left_alnum || right_alnum) ? 1.0 : 0.0;
    }
    WriteRaw(entries, part_a_miss_idxs, "ctype.r_same_script", r_same);
    WriteRaw(entries, part_a_miss_idxs, "ctype.r_kanji_kanji", r_kk);
    WriteRaw(entries, part_a_miss_idxs, "ctype.r_hira_hira", r_hh);
    WriteRaw(entries, part_a_miss_idxs, "ctype.r_kata_kata", r_tata);
    WriteRaw(entries, part_a_miss_idxs, "ctype.r_kanji_hira", r_kh);
    WriteRaw(entries, part_a_miss_idxs, "ctype.alnum_split", alnum_split);
  }

  // ==================== 12. w2v2 (out / io / id) ====================
  const bool need_w2v2_here =
      has_left || has_near || has_rctx || has_lr_pool || has_lr_dist;
  if (need_w2v2_here && t.has_vec_in() && t.has_vec_out() &&
      (need_w2v_out_ || need_w2v_io_ || need_w2v_id_)) {
    std::vector<float> lr_w32;
    if (has_lr_dist) {
      lr_w32.resize(cur_lr_w.size());
      for (size_t x = 0; x < cur_lr_w.size(); ++x) {
        lr_w32[x] = static_cast<float>(cur_lr_w[x]);
      }
    }
    const size_t dim = static_cast<size_t>(t.dim());

    auto emit_w2v2_block = [&](absl::Span<const absl::Span<const float>> cand_vecs,
                               bool use_raw, bool mode_out_unit, int dot_tag,
                               absl::string_view vec_prefix,
                               absl::string_view stat_key,
                               absl::string_view ralt_key,
                               absl::string_view lr_key) {
      auto get_ctx = [&](absl::string_view w) -> absl::Span<const float> {
        return mode_out_unit ? memo->OutUnitOfStr(w) : memo->OutRawOfStr(w);
      };
      auto agg_mean = [&](absl::Span<const absl::Span<const float>> rows,
                          std::vector<float>* out) -> bool {
        return use_raw ? MeanRawInto(rows, dim, out) : MeanUnitInto(rows, out);
      };
      auto agg_decay = [&](absl::Span<const absl::Span<const float>> rows,
                           absl::Span<const float> ws,
                           std::vector<float>* out) -> bool {
        return use_raw ? DecayRawInto(rows, ws, dim, out)
                       : DecayUnitInto(rows, ws, dim, out);
      };

      // (A-Left) left / prev
      if (has_left) {
        const size_t m_l = left_miss_idxs.size();
        const std::string col_lmean =
            absl::StrCat(vec_prefix, ".", stat_key, "_mean");
        const std::string col_lmax =
            absl::StrCat(vec_prefix, ".", stat_key, "_max");
        const std::string col_lprev =
            absl::StrCat(vec_prefix, ".", stat_key, "_prev");
        const bool need_lmean = FindRawSlot(col_lmean) >= 0;
        const bool need_lmax = FindRawSlot(col_lmax) >= 0;
        const bool need_l = need_lmean || need_lmax;
        const bool need_prev = FindRawSlot(col_lprev) >= 0;
        if (need_l || need_prev) {
          std::vector<absl::Span<const float>> xv;
          std::vector<int32_t> xv_ids;
          if (need_l) {
            xv.reserve(ctx_all.size());
            xv_ids.reserve(ctx_all.size());
            for (const auto& w : ctx_all) {
              auto v = get_ctx(w);
              if (!v.empty()) {
                xv.push_back(v);
                xv_ids.push_back(memo->IdOfStr(w));
              }
            }
          }
          std::vector<float> m_left, pm;
          const bool has_m_left = need_lmean && agg_mean(xv, &m_left);
          bool has_pm = false;
          if (need_prev && !near_left.empty()) {
            std::vector<absl::Span<const float>> pv;
            for (const auto& w : near_left) {
              auto v = get_ctx(w);
              if (!v.empty()) pv.push_back(v);
            }
            has_pm = agg_mean(pv, &pm);
          }
          std::vector<double> cmean(need_lmean ? m_l : 0, kNaN);
          std::vector<double> cmax(need_lmax ? m_l : 0, kNaN);
          std::vector<double> cprev(need_prev ? m_l : 0, kNaN);
          for (size_t u = 0; u < m_l; ++u) {
            const int i = left_miss_idxs[u];
            const auto cv = cand_vecs[i];
            if (cv.empty()) continue;
            const int32_t cid_i = cid[i];
            if (!xv.empty()) {
              if (has_m_left) cmean[u] = static_cast<double>(DotF32(cv, m_left));
              if (need_lmax) {
                float best = -std::numeric_limits<float>::infinity();
                for (size_t xi = 0; xi < xv.size(); ++xi) {
                  best = std::max(
                      best, dot_cached(dot_tag, cid_i, xv_ids[xi], cv, xv[xi]));
                }
                cmax[u] = static_cast<double>(best);
              }
            }
            if (has_pm) cprev[u] = static_cast<double>(DotF32(cv, pm));
          }
          if (need_lmean) WriteRaw(entries, left_miss_idxs, col_lmean, cmean);
          if (need_lmax) WriteRaw(entries, left_miss_idxs, col_lmax, cmax);
          if (need_prev) WriteRaw(entries, left_miss_idxs, col_lprev, cprev);
        }
      }

      // (A-Near) next / ralt / lr_near
      if (has_near) {
        const size_t m_n = part_a_miss_idxs.size();
        const std::string col_next =
            absl::StrCat(vec_prefix, ".", stat_key, "_next");
        if (FindRawSlot(col_next) >= 0) {
          std::vector<double> cnext(m_n, kNaN);
          for (size_t u = 0; u < m_n; ++u) {
            const int i = part_a_miss_idxs[u];
            const auto cv = cand_vecs[i];
            if (cv.empty()) continue;
            const auto nm =
                mode_out_unit
                    ? memo->PairOutUnitMean(cands[i].n1_idx, cands[i].n2_idx)
                    : memo->PairOutRawMean(cands[i].n1_idx, cands[i].n2_idx);
            if (!nm.empty()) cnext[u] = static_cast<double>(DotF32(cv, nm));
          }
          WriteRaw(entries, part_a_miss_idxs, col_next, cnext);
        }

        const std::string col_rmax = absl::StrCat("ralt.", ralt_key, "_max");
        const std::string col_rgain =
            absl::StrCat("ralt.", ralt_key, "_gain_z");
        if (FindRawSlot(col_rmax) >= 0 || FindRawSlot(col_rgain) >= 0) {
          std::vector<double> ralt_max(m_n), ralt_gain_z(m_n);
          for (size_t u = 0; u < m_n; ++u) {
            const int i = part_a_miss_idxs[u];
            const auto cv = cand_vecs[i];
            if (cv.empty()) {
              ralt_max[u] = kNaN;
              ralt_gain_z[u] = kNaN;
              continue;
            }
            const Cand& c = cands[i];
            if (c.alts.empty()) {
              ralt_max[u] = kNaN;
              ralt_gain_z[u] = 0.0;
              continue;
            }
            std::vector<double> scores(c.alts.size(), kNaN);
            for (size_t idx = 0; idx < c.alts.size(); ++idx) {
              const auto pm =
                  mode_out_unit
                      ? memo->PairOutUnitMean(c.alt_first_idxs[idx],
                                              c.alt_second_idxs[idx])
                      : memo->PairOutRawMean(c.alt_first_idxs[idx],
                                             c.alt_second_idxs[idx]);
              if (!pm.empty()) scores[idx] = static_cast<double>(DotF32(cv, pm));
            }
            const double mx = NanMax(scores);
            ralt_max[u] = mx;
            if (c.alts.size() <= 1 || std::isnan(mx)) {
              ralt_gain_z[u] = 0.0;
            } else if (!std::isnan(scores[0])) {
              ralt_gain_z[u] = mx - scores[0];
            } else {
              ralt_gain_z[u] = std::max(0.0, mx);
            }
          }
          WriteRaw(entries, part_a_miss_idxs, col_rmax, ralt_max);
          WriteRaw(entries, part_a_miss_idxs, col_rgain, ralt_gain_z);
        }

        const std::string col_lrnear = absl::StrCat("lr.", lr_key, "_near");
        if (FindRawSlot(col_lrnear) >= 0) {
          std::vector<absl::Span<const float>> near_left_vecs;
          for (const auto& w : near_left) {
            auto v = get_ctx(w);
            if (!v.empty()) near_left_vecs.push_back(v);
          }
          std::vector<absl::Span<const float>> near_buf;
          near_buf.reserve(near_left_vecs.size() + 2);
          absl::flat_hash_map<uint64_t, std::optional<std::vector<float>>>
              near_mean_memo;
          std::vector<double> lr_near(m_n, kNaN);
          for (size_t u = 0; u < m_n; ++u) {
            const int i = part_a_miss_idxs[u];
            const auto cv = cand_vecs[i];
            if (cv.empty()) continue;
            const int32_t n1_idx = cands[i].n1_idx;
            const int32_t n2_idx = cands[i].n2_idx;
            const uint64_t p_key =
                (static_cast<uint64_t>(static_cast<uint32_t>(n1_idx)) << 32) |
                static_cast<uint32_t>(n2_idx);
            auto it = near_mean_memo.find(p_key);
            if (it == near_mean_memo.end()) {
              near_buf = near_left_vecs;
              if (n1_idx >= 0) {
                auto v = mode_out_unit ? memo->OutUnitOfWord(n1_idx)
                                       : memo->OutRawOfWord(n1_idx);
                if (!v.empty()) near_buf.push_back(v);
              }
              if (n2_idx >= 0) {
                auto v = mode_out_unit ? memo->OutUnitOfWord(n2_idx)
                                       : memo->OutRawOfWord(n2_idx);
                if (!v.empty()) near_buf.push_back(v);
              }
              std::optional<std::vector<float>> nm;
              std::vector<float> tmp;
              if (!near_buf.empty() && agg_mean(near_buf, &tmp)) {
                nm = std::move(tmp);
              }
              it = near_mean_memo.emplace(p_key, std::move(nm)).first;
            }
            if (it->second.has_value()) {
              lr_near[u] = static_cast<double>(DotF32(cv, *it->second));
            }
          }
          WriteRaw(entries, part_a_miss_idxs, col_lrnear, lr_near);
        }
      }

      // (A-Right) rcos / rdot
      if (has_rctx) {
        const std::string col_rm =
            absl::StrCat(vec_prefix, ".r", stat_key, "_mean");
        const std::string col_rx =
            absl::StrCat(vec_prefix, ".r", stat_key, "_max");
        const bool need_rm = FindRawSlot(col_rm) >= 0;
        const bool need_rx = FindRawSlot(col_rx) >= 0;
        if (need_rm || need_rx) {
          const size_t m_r = rctx_miss_idxs.size();
          std::vector<double> rmean(need_rm ? m_r : 0, kNaN);
          std::vector<double> rmax(need_rx ? m_r : 0, kNaN);
          for (size_t u = 0; u < m_r; ++u) {
            const int i = rctx_miss_idxs[u];
            const auto cv = cand_vecs[i];
            if (cv.empty()) continue;
            const int32_t cid_i = cid[i];
            const int32_t n1_idx = cands[i].n1_idx;
            if (need_rm) {
              const auto rm = mode_out_unit ? memo->RvOutUnitMean(n1_idx)
                                            : memo->RvOutRawMean(n1_idx);
              if (!rm.empty()) rmean[u] = static_cast<double>(DotF32(cv, rm));
            }
            if (need_rx) {
              const auto r_idxs = memo->RctxWordIdxsFrom(n1_idx);
              float best = -std::numeric_limits<float>::infinity();
              bool any_r = false;
              for (int32_t w_idx : r_idxs) {
                const auto x = mode_out_unit ? memo->OutUnitOfWord(w_idx)
                                             : memo->OutRawOfWord(w_idx);
                if (!x.empty()) {
                  any_r = true;
                  best = std::max(
                      best,
                      dot_cached(dot_tag, cid_i, memo->IdOfWord(w_idx), cv, x));
                }
              }
              if (any_r) rmax[u] = static_cast<double>(best);
            }
          }
          if (need_rm) WriteRaw(entries, rctx_miss_idxs, col_rm, rmean);
          if (need_rx) WriteRaw(entries, rctx_miss_idxs, col_rx, rmax);
        }
      }

      // (C-Pool) lr.* max / top2 / pos_sum
      if (has_lr_pool) {
        const std::string col_lrmax = absl::StrCat("lr.", lr_key, "_max");
        const std::string col_lrtop2 = absl::StrCat("lr.", lr_key, "_top2_sum");
        const std::string col_lrpos = absl::StrCat("lr.", lr_key, "_pos_sum");
        const bool need_pos_sum = FindRawSlot(col_lrpos) >= 0;
        const bool need_pool = (FindRawSlot(col_lrmax) >= 0) ||
                               (FindRawSlot(col_lrtop2) >= 0) || need_pos_sum;
        if (need_pool) {
          const size_t m_p = lr_pool_miss_idxs.size();
          std::vector<absl::Span<const float>> lr_pool_v(cur_lrctx.size());
          std::vector<int32_t> lr_pool_ids(cur_lrctx.size());
          size_t n_vec = 0;
          for (size_t x = 0; x < cur_lrctx.size(); ++x) {
            lr_pool_v[x] = get_ctx(cur_lrctx[x]);
            lr_pool_ids[x] = memo->IdOfStr(cur_lrctx[x]);
            if (!lr_pool_v[x].empty()) ++n_vec;
          }
          std::vector<double> lr_max(m_p), lr_top2(m_p), lr_pos_sum(m_p, 0.0);
          std::vector<double> pos_arr(need_pos_sum ? n_vec : 0);
          for (size_t u = 0; u < m_p; ++u) {
            const int i = lr_pool_miss_idxs[u];
            const auto cv = cand_vecs[i];
            if (n_vec == 0 || cv.empty()) {
              lr_max[u] = kNaN;
              lr_top2[u] = kNaN;
              lr_pos_sum[u] = kNaN;
              continue;
            }
            const int32_t cid_i = cid[i];
            double max1 = -std::numeric_limits<double>::infinity();
            size_t v_cnt = 0;
            double pos1 = 0.0, pos2 = 0.0;
            size_t p_cnt = 0;
            for (size_t pi = 0; pi < lr_pool_v.size(); ++pi) {
              if (lr_pool_v[pi].empty()) continue;
              const double v = static_cast<double>(
                  dot_cached(dot_tag, cid_i, lr_pool_ids[pi], cv,
                             lr_pool_v[pi]));
              ++v_cnt;
              if (v > max1) max1 = v;
              if (v > 0.0) {
                if (v > pos1) {
                  pos2 = pos1;
                  pos1 = v;
                } else if (v > pos2) {
                  pos2 = v;
                }
                if (need_pos_sum) pos_arr[p_cnt] = v;
                ++p_cnt;
              }
            }
            lr_max[u] = (v_cnt >= 1) ? max1 : kNaN;
            lr_top2[u] = pos1 + pos2;
            if (need_pos_sum && p_cnt > 0) {
              std::sort(pos_arr.begin(), pos_arr.begin() + p_cnt);
              double ps = 0.0;
              for (size_t idx = p_cnt; idx > 0; --idx) ps += pos_arr[idx - 1];
              lr_pos_sum[u] = ps;
            }
          }
          WriteRaw(entries, lr_pool_miss_idxs, col_lrmax, lr_max);
          WriteRaw(entries, lr_pool_miss_idxs, col_lrtop2, lr_top2);
          WriteRaw(entries, lr_pool_miss_idxs, col_lrpos, lr_pos_sum);
        }
      }

      // (C-Dist) lr.* mean / decay_mean
      if (has_lr_dist) {
        const std::string col_lrmean = absl::StrCat("lr.", lr_key, "_mean");
        const std::string col_lrdec =
            absl::StrCat("lr.", lr_key, "_decay_mean");
        const bool need_dm = FindRawSlot(col_lrmean) >= 0;
        const bool need_dd = FindRawSlot(col_lrdec) >= 0;
        if (need_dm || need_dd) {
          const size_t m_d = lr_dist_miss_idxs.size();
          std::vector<absl::Span<const float>> lr_vecs;
          std::vector<float> lr_vec_w;
          lr_vecs.reserve(cur_lr_words.size());
          if (need_dd) lr_vec_w.reserve(cur_lr_words.size());
          for (size_t x = 0; x < cur_lr_words.size(); ++x) {
            const auto r = get_ctx(cur_lr_words[x]);
            if (!r.empty()) {
              lr_vecs.push_back(r);
              if (need_dd) lr_vec_w.push_back(lr_w32[x]);
            }
          }
          std::vector<float> m_mean, m_decay;
          const bool has_m = need_dm && agg_mean(lr_vecs, &m_mean);
          const bool has_d = need_dd && agg_decay(lr_vecs, lr_vec_w, &m_decay);
          std::vector<double> lr_mean(need_dm ? m_d : 0, kNaN);
          std::vector<double> lr_decay(need_dd ? m_d : 0, kNaN);
          for (size_t u = 0; u < m_d; ++u) {
            const auto cv = cand_vecs[lr_dist_miss_idxs[u]];
            if (need_dm && !cv.empty() && has_m) {
              lr_mean[u] = static_cast<double>(DotF32(cv, m_mean));
            }
            if (need_dd && !cv.empty() && has_d) {
              lr_decay[u] = static_cast<double>(DotF32(cv, m_decay));
            }
          }
          if (need_dm) WriteRaw(entries, lr_dist_miss_idxs, col_lrmean, lr_mean);
          if (need_dd) WriteRaw(entries, lr_dist_miss_idxs, col_lrdec, lr_decay);
        }
      }
    };

    if (need_w2v_out_) {
      absl::Span<const float> cv_out[kMaxCandidates];
      for (size_t i = 0; i < k; ++i) {
        cv_out[i] = memo->OutUnitOfWord(cands[i].word);
      }
      emit_w2v2_block(absl::MakeConstSpan(cv_out, k), /*use_raw=*/false,
                      /*mode_out_unit=*/true, kDotTagOutOut, "vec_w2vo", "cos",
                      "coso", "coso");
    }
    if (need_w2v_io_) {
      emit_w2v2_block(absl::MakeConstSpan(cv_in_unit, k), /*use_raw=*/false,
                      /*mode_out_unit=*/true, kDotTagInOut, "vec_w2vio", "cos",
                      "cosio", "cosio");
    }
    if (need_w2v_id_) {
      absl::Span<const float> cv_in_raw[kMaxCandidates];
      for (size_t i = 0; i < k; ++i) {
        cv_in_raw[i] = memo->InRawOfWord(cands[i].word);
      }
      emit_w2v2_block(absl::MakeConstSpan(cv_in_raw, k), /*use_raw=*/true,
                      /*mode_out_unit=*/false, kDotTagInRawOutRaw, "vec_w2vid",
                      "dot", "dotio", "dotio");
    }
  }
}

}  // namespace mozc::jasmine
