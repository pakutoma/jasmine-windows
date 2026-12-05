#ifndef MOZC_CONVERTER_JASMINE_JASMINE_TABLES_H_
#define MOZC_CONVERTER_JASMINE_JASMINE_TABLES_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "converter/jasmine/mapped_file.h"

namespace mozc::jasmine {

// Unicode & normalization helpers matching KkcBTables.kt / kkcgo exactly.
std::vector<uint32_t> DecodeUtf8CodePoints(absl::string_view s);
void AppendCodePointUtf8(uint32_t cp, std::string* out);
std::string SliceCodePointsUtf8(absl::Span<const uint32_t> cps, size_t start,
                                size_t len);
size_t CodePointCount(absl::string_view s);
uint32_t FirstCodePoint(absl::string_view s);
uint32_t LastCodePoint(absl::string_view s);

// Returns true if `s` contains ASCII '1'..'9' or full-width '０'..'９'
// (i.e., NumClass would modify the string).
bool NeedsNumClass(absl::string_view s);

// Replaces ASCII/full-width digits ('0'..'9', '０'..'９') with '0'.
std::string NumClass(absl::string_view s);

// cwn normalization: ASCII/full-width digits -> '0', full-width Latin -> ASCII.
std::string NormWord(absl::string_view s);

// Builds logQ quantization LUT bit-exact with quant.go / KkcBTables.kt.
std::vector<int64_t> BuildLogQLut(int exact_max, int max_code,
                                  int64_t max_count_in);

// Cached per-word vector entry (decoded at most once per word; unit/out
// derivatives computed lazily and shared across all feature blocks).
class VecEntry {
 public:
  explicit VecEntry(std::vector<float> in_raw) : in_raw_(std::move(in_raw)) {}

  absl::Span<const float> in_raw() const { return in_raw_; }
  absl::Span<const float> in_unit() const;
  absl::Span<const float> out_raw(absl::Span<const float> sign) const;
  absl::Span<const float> out_unit(absl::Span<const float> sign) const;

 private:
  std::vector<float> in_raw_;
  mutable std::vector<float> in_unit_;
  mutable bool in_unit_done_ = false;
  mutable bool in_unit_valid_ = false;
  mutable std::vector<float> out_raw_;
  mutable bool out_raw_done_ = false;
  mutable std::vector<float> out_unit_;
  mutable bool out_unit_done_ = false;
  mutable bool out_unit_valid_ = false;
};

// Read-only memory-mapped feature tables for Jasmine conversion
// (Pack v2 tongrams lossless high-density format:
//  2-segment vocab.fc / uni.v2 / df.v2 / cwn1.v2, EF + PEF + Canonical Huffman
//  counts [log11 / log9 / log8], symmetric single-table w2v
//  [svdp5_nf4 / nf4 / int8], and thread-local direct-mapped TableCache).
class JasmineTables {
 public:
  static constexpr absl::string_view kCwnBosTok = "\x01" "BOS";
  static constexpr absl::string_view kCwnEosTok = "\x01" "EOS";

  JasmineTables();
  ~JasmineTables();

  static absl::StatusOr<std::unique_ptr<JasmineTables>> Open(
      absl::string_view dir, const std::atomic<bool>* cancel = nullptr);

  int32_t V() const { return v_; }
  int64_t N() const { return n_; }
  int64_t char_total() const { return char_total_; }
  int32_t BOS() const { return bos_; }
  int32_t EOS() const { return eos_; }
  int32_t vecs() const { return vecs_; }
  int32_t dim() const { return dim_; }
  int64_t tokens() const { return tokens_; }
  double uni_total() const { return uni_total_; }
  int64_t cwn_total() const { return cwn_total_; }
  const std::string& count_mode() const { return count_mode_; }

  bool has_pair() const { return false; }
  bool has_wng() const { return has_wng_; }
  bool has_cwn() const { return has_cwn_; }
  bool has_chr() const { return has_chr_; }
  bool has_vec_in() const { return has_vec_in_; }
  bool has_vec_out() const { return has_vec_out_; }
  bool has_vec_sym() const { return has_vec_sym_; }

  // Controls thread-local direct-mapped cache (enabled by default; toggleable
  // for parity testing and benchmarking).
  void set_cache_enabled(bool enabled) {
    cache_enabled_.store(enabled, std::memory_order_relaxed);
  }
  bool cache_enabled() const {
    return cache_enabled_.load(std::memory_order_relaxed);
  }

  // Invalidates all thread-local caches for this tables instance.
  void ClearCaches();

  // Releases clean page-cache pages of large cold tables on POSIX (no-op on
  // Windows). Returns number of mappings advised.
  int ReleaseColdPages() const;

  // Surface -> word id (digits normalized to '0'). Returns -1 if OOV.
  int32_t Id(absl::string_view word) const;
  // Already-normalized surface -> word id (cwn).
  int32_t CwnId(absl::string_view norm_w) const;
  // Raw vocabulary lookup (no digit normalization).
  int32_t RawVocabId(absl::string_view word) const;

  int64_t Uni(int32_t id) const;
  int64_t Df(int32_t id) const;

  int64_t Bigram(int32_t a, int32_t b) const;
  int64_t Trigram(int32_t a, int32_t b, int32_t c) const;
  // Combined lookup storing out = [c(a,b,c), c(a,b), c(b,c)].
  void WordTriAndBiCounts(int32_t a, int32_t b, int32_t c,
                          int64_t out[3]) const;

  int64_t Cwn1Count(int32_t id) const;
  int64_t Cwn2Count(int32_t a, int32_t b) const;
  int64_t Cwn3Count(int32_t a, int32_t b, int32_t c) const;
  // Combined lookup storing out = [cwn(a,b,c), cwn(a,b), cwn(b,c)].
  void CwnTriAndBiCounts(int32_t a, int32_t b, int32_t c,
                         int64_t out[3]) const;

  // Pack v2 removed pair tables; always returns 0.
  int64_t Pair(int32_t /*a*/, int32_t /*b*/) const { return 0; }

  int32_t CharId(uint32_t code_point) const;
  int64_t CharCount1(int32_t a) const;
  int64_t CharCount2(int32_t a, int32_t b) const;
  int64_t CharCount3(int32_t a, int32_t b, int32_t c) const;
  int64_t CharCount4(int32_t a, int32_t b, int32_t c, int32_t d) const;
  int64_t CharCount(absl::Span<const int32_t> ids, size_t from,
                    size_t to) const;

  // Shared zero-copy vector entry lookup (returns nullptr if missing/zero).
  std::shared_ptr<const VecEntry> GetVecEntry(int32_t id) const;
  absl::Span<const float> vec_sym_sign() const { return vec_sym_sign_; }

  // Convenience copy-out vector APIs (fills `out` and returns true if valid).
  bool Vector(int32_t id, std::vector<float>* out) const;
  bool VectorInRaw(int32_t id, std::vector<float>* out) const;
  bool VectorOut(int32_t id, std::vector<float>* out) const;
  bool VectorOutRaw(int32_t id, std::vector<float>* out) const;

  // Returns -ln(uni(word)/uni_total), or NaN if OOV/zero/"<X>".
  // Avoids polluting vocab cache with long OOV substrings (cp_len > 3).
  double SegCostOrNaN(absl::string_view word) const;
  std::optional<double> SegCost(absl::string_view word) const;
  double UnkSegCost() const;

 private:
  struct TableCache;

  // Elias-Fano (pack_v2_codecs.go EF 1:1 compatible).
  class EF {
   public:
    EF() = default;
    absl::Status Init(const MappedFile* m, size_t base_off,
                      size_t max_end = ~size_t{0});

    uint64_t n() const { return n_; }
    uint64_t u() const { return u_; }
    uint64_t Select1Pos(uint64_t i) const;
    uint64_t ValueAt(uint64_t i, uint64_t p1) const;
    uint64_t NextValueAfter(uint64_t i, uint64_t p1) const;
    uint64_t Get(uint64_t i) const;
    void GetPair(uint64_t i, uint64_t* lo, uint64_t* hi) const;

   private:
    uint64_t LowAt(uint64_t i) const;

    const MappedFile* m_ = nullptr;
    uint64_t n_ = 0;
    uint64_t u_ = 0;
    uint32_t l_ = 0;
    bool is_sel64_ = false;
    uint64_t sel_len_ = 0;
    uint64_t low_len_ = 0;
    uint64_t high_len_ = 0;
    size_t sel_off_ = 0;
    size_t low_off_ = 0;
    size_t high_off_ = 0;
    uint64_t low_mask_ = 0;
  };

  // Partitioned Elias-Fano (block=128, Full / Bitmap / Local EF).
  class PEF {
   public:
    PEF() = default;
    absl::Status Init(const MappedFile* m);

    uint64_t n() const { return n_; }
    int64_t Find(uint64_t lo, uint64_t hi_in, uint64_t target) const;

   private:
    bool LocalEFGet(size_t pay_start, size_t pay_end, uint32_t l,
                    uint64_t low_mask, size_t high_start, uint32_t idx,
                    uint64_t* out) const;

    const MappedFile* m_ = nullptr;
    uint64_t n_ = 0;
    EF block_first_;
    EF block_off_;
    size_t payload_off_ = 0;
  };

  // Block-64 Canonical Huffman with 10-bit direct LUT + 64-bit register buffer.
  class HuffCount {
   public:
    static constexpr int kMaxLen = 24;
    static constexpr int kLutBits = 10;
    static constexpr int kLutSize = 1 << kLutBits;

    HuffCount() = default;
    absl::Status Init(const MappedFile* m, size_t max_symbol_count = 65536);
    uint32_t Get(uint64_t pos) const;

   private:
    const MappedFile* m_ = nullptr;
    int max_len_ = 0;
    EF blk_off_;
    size_t data_off_ = 0;
    uint16_t lut_sym_[kLutSize] = {};
    uint8_t lut_len_[kLutSize] = {};
    uint32_t first_code_[kMaxLen + 2] = {};
    uint32_t first_idx_[kMaxLen + 2] = {};
    std::vector<uint16_t> syms_;
  };

  // DenseByte + 16-word Front-Coding + 21-bit permutation table (vocab.fc).
  class VocabV2 {
   public:
    VocabV2() = default;
    absl::Status Open(absl::string_view path);
    int32_t LookupUtf8(absl::string_view word) const;

   private:
    static constexpr int kBlockSize = 16;
    static constexpr uint32_t kDenseSingleMax = 192;

    bool ReadLen(size_t* o, uint32_t* out) const;
    int CompareDenseDirect(size_t o, uint32_t ln,
                           absl::Span<const uint16_t> target) const;
    bool ReadDense(size_t o, uint32_t n, uint16_t* dst, size_t* next_o) const;
    int32_t PermAt(int32_t lex_idx) const;

    MappedFile file_;
    int32_t v_ = 0;
    std::vector<uint16_t> lut_;
    int32_t blk_count_ = 0;
    size_t blk_off_base_ = 0;
    size_t data_base_ = 0;
    size_t perm_base_ = 0;
  };

  // 2-segment descending RLE + EF expanded into run arrays at load time.
  class UniV2 {
   public:
    UniV2() = default;
    absl::Status Open(absl::string_view path, int32_t max_vocab_ids);

    int64_t Get(int32_t id) const;
    int64_t total_sum() const { return total_sum_; }

   private:
    static int64_t LookupRun(const std::vector<int32_t>& starts,
                             const std::vector<int64_t>& vals, int32_t idx);

    int32_t vecs_ = 0;
    std::vector<int32_t> seg0_starts_;
    std::vector<int64_t> seg0_vals_;
    std::vector<int32_t> seg1_starts_;
    std::vector<int64_t> seg1_vals_;
    int64_t total_sum_ = 0;
  };

  // Block-64 sparse bit-packed uint64 array (df.v2 / cwn1.v2).
  class BlockSparseU64 {
   public:
    BlockSparseU64() = default;
    absl::Status Open(absl::string_view path);

    int32_t n() const { return n_; }
    uint64_t Get(int32_t id) const;

   private:
    MappedFile file_;
    int32_t n_ = 0;
    int32_t num_block_ = 0;
    size_t blk_off_base_ = 16;
    size_t data_base_ = 16;
  };

  struct VecStore {
    enum class Mode { kInt8, kNf4, kSvdp5Nf4 };
    Mode mode = Mode::kInt8;
    int32_t dim = 0;
    const MappedFile* data = nullptr;
    const MappedFile* scale = nullptr;
    std::vector<float> sym_weight;

    bool RawVector(int32_t row, std::vector<float>* out) const;
  };

  TableCache& GetCache() const;
  int32_t VocabIdCached(absl::string_view normed, bool cache_miss = true) const;
  uint32_t LookupW2Slot(TableCache& tc, int32_t a, int32_t b) const;
  uint32_t LookupCw2Slot(TableCache& tc, int32_t a, int32_t b) const;
  uint32_t LookupC2Slot(TableCache& tc, int32_t a, int32_t b) const;
  uint32_t LookupC3Slot(TableCache& tc, int32_t a, int32_t b, int32_t c) const;
  int64_t LookupC4Count(TableCache& tc, int32_t a, int32_t b, int32_t c,
                        int32_t d) const;
  int64_t C2PosRaw(int32_t a, int32_t b) const;
  int64_t C2RankRaw(int32_t a, int32_t b) const;
  int64_t C3PosRaw(int32_t a, int32_t b, int32_t c) const;
  int64_t C3RankRaw(int32_t a, int32_t b, int32_t c) const;

  const MappedFile* OpenRandomMapped(const std::string& path, bool cold,
                                     const std::atomic<bool>* cancel,
                                     absl::Status* status);

  uint64_t instance_id_ = 0;
  std::atomic<uint64_t> cache_epoch_{0};
  std::atomic<bool> cache_enabled_{true};

  int32_t v_ = 0;
  int64_t n_ = 0;
  int64_t char_total_ = 0;
  int64_t cwn_total_ = 0;
  int32_t bos_ = 0;
  int32_t eos_ = 0;
  int32_t vecs_ = 0;
  int32_t dim_ = 0;
  int64_t tokens_ = 0;
  double uni_total_ = 0.0;
  std::string count_mode_;

  bool has_wng_ = false;
  bool has_cwn_ = false;
  bool has_chr_ = false;
  bool has_vec_in_ = false;
  bool has_vec_out_ = false;
  bool has_vec_sym_ = false;

  // Owned mapped files (stable addresses for EF/PEF/HuffCount/VecStore).
  std::vector<std::unique_ptr<MappedFile>> owned_maps_;
  std::vector<const MappedFile*> cold_maps_;

  VocabV2 vocab_;
  UniV2 uni_;
  BlockSparseU64 df_delta_;

  // wng
  EF w1_off_;
  PEF w2_id_;
  HuffCount w2_cnt_;
  EF w2_child_;
  EF w3_base_;
  PEF w3_id_;
  HuffCount w3_cnt_;
  std::vector<int64_t> w2_lut_;
  std::vector<int64_t> w3_lut_;

  // cwn
  BlockSparseU64 cwn1_;
  EF cw1_off_;
  PEF cw2_id_;
  HuffCount cw2_cnt_;
  EF cw2_child_;
  EF cw3_base_;
  PEF cw3_id_;
  HuffCount cw3_cnt_;
  std::vector<int64_t> cw2_lut_;
  std::vector<int64_t> cw3_lut_;

  // chr
  int32_t char_count_m_ = 0;
  std::vector<int32_t> bmp_char_id_;
  std::unordered_map<uint32_t, int32_t> non_bmp_char_id_;
  std::vector<uint64_t> c1_count_;
  EF c1_child_;
  PEF c2_id_;
  HuffCount c2_cnt_;
  EF c2_child_;
  EF c3_base_;
  PEF c3_id_;
  HuffCount c3_cnt_;
  EF c3_child_;
  EF c4_base_;
  PEF c4_id_;
  HuffCount c4_cnt_;
  std::vector<int64_t> char_lut_;

  // w2v (symmetric single-table w2v_which=sym; row == vocab id 0..vecs-1)
  std::optional<VecStore> vec_in_;
  std::vector<float> vec_sym_sign_;
};

}  // namespace mozc::jasmine

#endif  // MOZC_CONVERTER_JASMINE_JASMINE_TABLES_H_
