#include "converter/jasmine/jasmine_tables.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"

namespace mozc::jasmine {
namespace {

constexpr std::array<float, 16> kNf4Levels = {
    -1.0f,
    -0.6961928009986877f,
    -0.5250730514526367f,
    -0.39491748809814453f,
    -0.28444138169288635f,
    -0.18477343022823334f,
    -0.09105003625154495f,
    0.0f,
    0.07958029955625534f,
    0.16093020141124725f,
    0.24611230194568634f,
    0.33791524171829224f,
    0.44070982933044434f,
    0.5626170039176941f,
    0.7229568362236023f,
    1.0f,
};

std::atomic<uint64_t> g_next_table_instance_id{1};

inline uint64_t ByteSwap64(uint64_t v) {
#if defined(_MSC_VER) && !defined(__clang__)
  return _byteswap_uint64(v);
#else
  return __builtin_bswap64(v);
#endif
}

inline uint32_t Mix64(uint64_t x) {
  x = (x ^ (x >> 33)) * 0xFF51AFD7ED558CCDULL;
  x = (x ^ (x >> 33)) * 0xC4CEB9FE1A85EC53ULL;
  return static_cast<uint32_t>(x ^ (x >> 33));
}

inline uint32_t HashStringView(absl::string_view s) {
  uint64_t h = 0xCBF29CE484222325ULL;
  for (unsigned char c : s) {
    h ^= c;
    h *= 0x100000001B3ULL;
  }
  return Mix64(h);
}

inline uint64_t Select1InWord(uint64_t w, int k) {
  while (k > 0) {
    w &= (w - 1);
    --k;
  }
  return static_cast<uint64_t>(std::countr_zero(w));
}

std::string JoinPath(absl::string_view dir, absl::string_view name) {
  if (dir.empty()) return std::string(name);
  char back = dir.back();
  if (back == '/' || back == '\\') {
    return absl::StrCat(dir, name);
  }
  return absl::StrCat(dir, "/", name);
}

bool IsCanceled(const std::atomic<bool>* cancel) {
  return cancel != nullptr && cancel->load(std::memory_order_acquire);
}

bool FileExists(const std::string& path) {
  std::error_code ec;
  return std::filesystem::is_regular_file(
      std::filesystem::u8path(path), ec);
}

constexpr size_t kMaxMetaTextBytes = 1ULL * 1024 * 1024;        // 1 MiB
constexpr size_t kMaxSmallTableBytes = 16ULL * 1024 * 1024;   // 16 MiB

absl::StatusOr<std::string> ReadTextFile(const std::string& path) {
  auto mf_or = MappedFile::Open(path);
  if (!mf_or.ok()) return mf_or.status();
  if (mf_or->size() > kMaxMetaTextBytes) {
    return absl::ResourceExhaustedError(
        absl::StrCat("text file exceeds maximum size: ", path));
  }
  return std::string(reinterpret_cast<const char*>(mf_or->data()),
                     mf_or->size());
}

absl::StatusOr<std::vector<uint32_t>> ReadUInt32File(const std::string& path) {
  auto mf_or = MappedFile::Open(path);
  if (!mf_or.ok()) return mf_or.status();
  if (mf_or->size() > kMaxSmallTableBytes) {
    return absl::ResourceExhaustedError(
        absl::StrCat("uint32 file exceeds maximum size: ", path));
  }
  if (mf_or->size() % 4 != 0) {
    return absl::InvalidArgumentError(
        absl::StrCat("uint32 file size not multiple of 4: ", path));
  }
  size_t n = mf_or->size() / 4;
  std::vector<uint32_t> out(n);
  if (n > 0) std::memcpy(out.data(), mf_or->data(), n * 4);
  return out;
}

absl::StatusOr<std::vector<uint64_t>> ReadUInt64File(const std::string& path) {
  auto mf_or = MappedFile::Open(path);
  if (!mf_or.ok()) return mf_or.status();
  if (mf_or->size() > kMaxSmallTableBytes) {
    return absl::ResourceExhaustedError(
        absl::StrCat("uint64 file exceeds maximum size: ", path));
  }
  if (mf_or->size() % 8 != 0) {
    return absl::InvalidArgumentError(
        absl::StrCat("uint64 file size not multiple of 8: ", path));
  }
  size_t n = mf_or->size() / 8;
  std::vector<uint64_t> out(n);
  if (n > 0) std::memcpy(out.data(), mf_or->data(), n * 8);
  return out;
}

absl::StatusOr<std::vector<float>> ReadFloatFile(const std::string& path) {
  auto mf_or = MappedFile::Open(path);
  if (!mf_or.ok()) return mf_or.status();
  if (mf_or->size() > kMaxSmallTableBytes) {
    return absl::ResourceExhaustedError(
        absl::StrCat("float file exceeds maximum size: ", path));
  }
  if (mf_or->size() % 4 != 0) {
    return absl::InvalidArgumentError(
        absl::StrCat("float file size not multiple of 4: ", path));
  }
  size_t n = mf_or->size() / 4;
  std::vector<float> out(n);
  if (n > 0) std::memcpy(out.data(), mf_or->data(), n * 4);
  return out;
}

uint32_t NextCodePoint(absl::string_view s, size_t* i) {
  const uint8_t c0 = static_cast<uint8_t>(s[*i]);
  if (c0 < 0x80) {
    ++(*i);
    return c0;
  }
  if ((c0 & 0xE0) == 0xC0 && *i + 1 < s.size()) {
    uint32_t cp =
        ((c0 & 0x1Fu) << 6) | (static_cast<uint8_t>(s[*i + 1]) & 0x3Fu);
    *i += 2;
    return cp;
  }
  if ((c0 & 0xF0) == 0xE0 && *i + 2 < s.size()) {
    uint32_t cp = ((c0 & 0x0Fu) << 12) |
                  ((static_cast<uint8_t>(s[*i + 1]) & 0x3Fu) << 6) |
                  (static_cast<uint8_t>(s[*i + 2]) & 0x3Fu);
    *i += 3;
    return cp;
  }
  if ((c0 & 0xF8) == 0xF0 && *i + 3 < s.size()) {
    uint32_t cp = ((c0 & 0x07u) << 18) |
                  ((static_cast<uint8_t>(s[*i + 1]) & 0x3Fu) << 12) |
                  ((static_cast<uint8_t>(s[*i + 2]) & 0x3Fu) << 6) |
                  (static_cast<uint8_t>(s[*i + 3]) & 0x3Fu);
    *i += 4;
    return cp;
  }
  ++(*i);
  return 0xFFFDu;
}

absl::StatusOr<int64_t> ParseI64(absl::string_view s) {
  int64_t v = 0;
  if (!absl::SimpleAtoi(s, &v)) {
    return absl::InvalidArgumentError(absl::StrCat("invalid int64: ", s));
  }
  return v;
}

absl::StatusOr<std::vector<float>> LoadAndValidateSymSign(
    const std::string& sign_path, int32_t dim) {
  if (!FileExists(sign_path)) {
    return absl::NotFoundError(
        absl::StrCat("w2v_which=sym requires vec_sym.sign: ", sign_path));
  }
  auto sign_or = ReadFloatFile(sign_path);
  if (!sign_or.ok()) return sign_or.status();
  if (static_cast<int32_t>(sign_or->size()) != dim) {
    return absl::InvalidArgumentError(
        absl::StrCat("vec_sym.sign len=", sign_or->size(), " != dim=", dim));
  }
  for (size_t i = 0; i < sign_or->size(); ++i) {
    float v = (*sign_or)[i];
    if (v != 1.0f && v != -1.0f) {
      return absl::InvalidArgumentError(
          absl::StrCat("vec_sym.sign[", i, "]=", v, " must be +1 or -1"));
    }
  }
  return sign_or;
}

absl::StatusOr<std::vector<float>> LoadAndValidateSymWeight(
    const std::string& weight_path, int32_t dim) {
  if (!FileExists(weight_path)) {
    return absl::NotFoundError(
        absl::StrCat("svdp5_nf4 requires vec_sym.weight: ", weight_path));
  }
  auto w_or = ReadFloatFile(weight_path);
  if (!w_or.ok()) return w_or.status();
  if (static_cast<int32_t>(w_or->size()) != dim) {
    return absl::InvalidArgumentError(
        absl::StrCat("vec_sym.weight len=", w_or->size(), " != dim=", dim));
  }
  for (size_t i = 0; i < w_or->size(); ++i) {
    float v = (*w_or)[i];
    if (!std::isfinite(v) || !(v > 0.0f)) {
      return absl::InvalidArgumentError(
          absl::StrCat("vec_sym.weight[", i, "]=", v, " must be finite > 0"));
    }
  }
  return w_or;
}

}  // namespace

// ---- Unicode & normalization helpers ----

std::vector<uint32_t> DecodeUtf8CodePoints(absl::string_view s) {
  std::vector<uint32_t> out;
  out.reserve(s.size());
  size_t i = 0;
  while (i < s.size()) {
    out.push_back(NextCodePoint(s, &i));
  }
  return out;
}

void AppendCodePointUtf8(uint32_t cp, std::string* out) {
  if (cp < 0x80) {
    out->push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

std::string SliceCodePointsUtf8(absl::Span<const uint32_t> cps, size_t start,
                                size_t len) {
  std::string out;
  out.reserve(len * 3);
  for (size_t i = 0; i < len; ++i) {
    AppendCodePointUtf8(cps[start + i], &out);
  }
  return out;
}

size_t CodePointCount(absl::string_view s) {
  size_t count = 0;
  size_t i = 0;
  while (i < s.size()) {
    NextCodePoint(s, &i);
    ++count;
  }
  return count;
}

uint32_t FirstCodePoint(absl::string_view s) {
  if (s.empty()) return 0;
  size_t i = 0;
  return NextCodePoint(s, &i);
}

uint32_t LastCodePoint(absl::string_view s) {
  if (s.empty()) return 0;
  size_t i = s.size() - 1;
  while (i > 0 && (static_cast<uint8_t>(s[i]) & 0xC0) == 0x80) {
    --i;
  }
  return NextCodePoint(s, &i);
}

bool NeedsNumClass(absl::string_view s) {
  for (size_t i = 0; i < s.size();) {
    const uint8_t b = static_cast<uint8_t>(s[i]);
    if (b < 0x80) {
      if (b >= '1' && b <= '9') return true;
      ++i;
    } else {
      uint32_t cp = NextCodePoint(s, &i);
      if (cp >= 0xFF10 && cp <= 0xFF19) return true;
    }
  }
  return false;
}

std::string NumClass(absl::string_view s) {
  if (!NeedsNumClass(s)) return std::string(s);
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    uint32_t cp = NextCodePoint(s, &i);
    if ((cp >= '0' && cp <= '9') || (cp >= 0xFF10 && cp <= 0xFF19)) {
      out.push_back('0');
    } else {
      AppendCodePointUtf8(cp, &out);
    }
  }
  return out;
}

std::string NormWord(absl::string_view s) {
  bool needs = false;
  for (size_t i = 0; i < s.size();) {
    const uint8_t b = static_cast<uint8_t>(s[i]);
    if (b < 0x80) {
      if (b >= '1' && b <= '9') {
        needs = true;
        break;
      }
      ++i;
    } else {
      uint32_t cp = NextCodePoint(s, &i);
      if ((cp >= 0xFF10 && cp <= 0xFF19) || (cp >= 0xFF21 && cp <= 0xFF3A) ||
          (cp >= 0xFF41 && cp <= 0xFF5A)) {
        needs = true;
        break;
      }
    }
  }
  if (!needs) return std::string(s);
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    uint32_t cp = NextCodePoint(s, &i);
    if ((cp >= '0' && cp <= '9') || (cp >= 0xFF10 && cp <= 0xFF19)) {
      out.push_back('0');
    } else if (cp >= 0xFF21 && cp <= 0xFF3A) {
      out.push_back(static_cast<char>('A' + (cp - 0xFF21)));
    } else if (cp >= 0xFF41 && cp <= 0xFF5A) {
      out.push_back(static_cast<char>('a' + (cp - 0xFF41)));
    } else {
      AppendCodePointUtf8(cp, &out);
    }
  }
  return out;
}

std::vector<int64_t> BuildLogQLut(int exact_max, int max_code,
                                  int64_t max_count_in) {
  const int64_t max_count = std::max<int64_t>(max_count_in, max_code);
  const double log_min = std::log(static_cast<double>(exact_max + 1));
  const double log_max = std::log(static_cast<double>(max_count));
  const double span = log_max - log_min;
  const double steps = static_cast<double>(max_code - (exact_max + 1));
  std::vector<int64_t> lut(static_cast<size_t>(max_code) + 1, 0);
  for (int i = 1; i <= exact_max; ++i) {
    lut[i] = i;
  }
  for (int code = exact_max + 1; code <= max_code; ++code) {
    const double t = static_cast<double>(code - (exact_max + 1)) / steps;
    const int64_t v =
        static_cast<int64_t>(std::floor(std::exp(log_min + t * span) + 0.5));
    lut[code] = std::max<int64_t>(v, exact_max + 1);
  }
  return lut;
}

// ---- VecEntry ----

absl::Span<const float> VecEntry::in_unit() const {
  if (!in_unit_done_) {
    in_unit_done_ = true;
    float s = 0.0f;
    for (float v : in_raw_) s += v * v;
    const float n = static_cast<float>(std::sqrt(static_cast<double>(s)));
    if (n > 0.0f) {
      const float d = std::max(n, 1e-8f);
      in_unit_.resize(in_raw_.size());
      for (size_t i = 0; i < in_raw_.size(); ++i) {
        in_unit_[i] = in_raw_[i] / d;
      }
      in_unit_valid_ = true;
    }
  }
  return in_unit_valid_ ? absl::MakeConstSpan(in_unit_)
                        : absl::Span<const float>();
}

absl::Span<const float> VecEntry::out_raw(absl::Span<const float> sign) const {
  if (!out_raw_done_) {
    out_raw_done_ = true;
    out_raw_.resize(in_raw_.size());
    for (size_t i = 0; i < in_raw_.size(); ++i) {
      out_raw_[i] = in_raw_[i] * sign[i];
    }
  }
  return out_raw_;
}

absl::Span<const float> VecEntry::out_unit(absl::Span<const float> sign) const {
  if (!out_unit_done_) {
    out_unit_done_ = true;
    absl::Span<const float> u = in_unit();
    if (!u.empty()) {
      out_unit_.resize(u.size());
      for (size_t i = 0; i < u.size(); ++i) {
        out_unit_[i] = u[i] * sign[i];
      }
      out_unit_valid_ = true;
    }
  }
  return out_unit_valid_ ? absl::MakeConstSpan(out_unit_)
                         : absl::Span<const float>();
}

// ---- Direct-mapped thread-local TableCache (~11 MiB, zero per-lookup alloc) ----

struct JasmineTables::TableCache {
  static constexpr size_t kVocabSize = 1u << 15;
  static constexpr size_t kVocabMask = kVocabSize - 1;
  static constexpr size_t kU1Size = 1u << 14;
  static constexpr size_t kU1Mask = kU1Size - 1;
  static constexpr size_t kVecSize = 1u << 10;
  static constexpr size_t kVecMask = kVecSize - 1;
  static constexpr size_t kC2Size = 1u << 15;
  static constexpr size_t kC2Mask = kC2Size - 1;
  static constexpr size_t kNgSize = 1u << 16;
  static constexpr size_t kNgMask = kNgSize - 1;

  uint64_t owner_id = 0;
  uint64_t owner_epoch = 0;

  std::vector<std::string> vocab_keys;
  std::vector<uint8_t> vocab_valid;
  std::vector<int32_t> vocab_vals;

  std::vector<int32_t> df_keys;
  std::vector<int64_t> df_vals;
  std::vector<int32_t> cwn1_keys;
  std::vector<int64_t> cwn1_vals;

  std::vector<int32_t> vec_keys;
  std::vector<std::shared_ptr<const VecEntry>> vec_vals;

  std::vector<uint64_t> w2_keys;
  std::vector<int64_t> w2_pos;
  std::vector<int64_t> w2_rank;
  std::vector<int64_t> w2_cnt;

  std::vector<uint64_t> w3_keys;
  std::vector<int64_t> w3_cnt;

  std::vector<uint64_t> cw2_keys;
  std::vector<int64_t> cw2_pos;
  std::vector<int64_t> cw2_rank;
  std::vector<int64_t> cw2_cnt;

  std::vector<uint64_t> cw3_keys;
  std::vector<int64_t> cw3_cnt;

  std::vector<uint64_t> c2_keys;
  std::vector<int64_t> c2_pos;
  std::vector<int64_t> c2_rank;
  std::vector<int64_t> c2_cnt;

  std::vector<uint64_t> c3_keys;
  std::vector<int64_t> c3_pos;
  std::vector<int64_t> c3_rank;
  std::vector<int64_t> c3_cnt;

  std::vector<uint64_t> c4_keys;
  std::vector<int64_t> c4_cnt;

  static constexpr uint64_t kEmptyKey64 = ~uint64_t{0};

  TableCache()
      : vocab_keys(kVocabSize),
        vocab_valid(kVocabSize, 0),
        vocab_vals(kVocabSize, -1),
        df_keys(kU1Size, -1),
        df_vals(kU1Size, 0),
        cwn1_keys(kU1Size, -1),
        cwn1_vals(kU1Size, 0),
        vec_keys(kVecSize, -1),
        vec_vals(kVecSize),
        w2_keys(kNgSize, kEmptyKey64),
        w2_pos(kNgSize, -1),
        w2_rank(kNgSize, -1),
        w2_cnt(kNgSize, 0),
        w3_keys(kNgSize, kEmptyKey64),
        w3_cnt(kNgSize, 0),
        cw2_keys(kNgSize, kEmptyKey64),
        cw2_pos(kNgSize, -1),
        cw2_rank(kNgSize, -1),
        cw2_cnt(kNgSize, 0),
        cw3_keys(kNgSize, kEmptyKey64),
        cw3_cnt(kNgSize, 0),
        c2_keys(kC2Size, kEmptyKey64),
        c2_pos(kC2Size, -1),
        c2_rank(kC2Size, -1),
        c2_cnt(kC2Size, 0),
        c3_keys(kNgSize, kEmptyKey64),
        c3_pos(kNgSize, -1),
        c3_rank(kNgSize, -1),
        c3_cnt(kNgSize, 0),
        c4_keys(kNgSize, kEmptyKey64),
        c4_cnt(kNgSize, 0) {}

  void Clear() {
    std::fill(vocab_valid.begin(), vocab_valid.end(), 0);
    std::fill(df_keys.begin(), df_keys.end(), -1);
    std::fill(cwn1_keys.begin(), cwn1_keys.end(), -1);
    std::fill(vec_keys.begin(), vec_keys.end(), -1);
    std::fill(vec_vals.begin(), vec_vals.end(), nullptr);
    std::fill(w2_keys.begin(), w2_keys.end(), kEmptyKey64);
    std::fill(w3_keys.begin(), w3_keys.end(), kEmptyKey64);
    std::fill(cw2_keys.begin(), cw2_keys.end(), kEmptyKey64);
    std::fill(cw3_keys.begin(), cw3_keys.end(), kEmptyKey64);
    std::fill(c2_keys.begin(), c2_keys.end(), kEmptyKey64);
    std::fill(c3_keys.begin(), c3_keys.end(), kEmptyKey64);
    std::fill(c4_keys.begin(), c4_keys.end(), kEmptyKey64);
  }
};

JasmineTables::JasmineTables()
    : instance_id_(g_next_table_instance_id.fetch_add(1, std::memory_order_relaxed)) {}

JasmineTables::~JasmineTables() = default;

JasmineTables::TableCache& JasmineTables::GetCache() const {
  thread_local std::unique_ptr<TableCache> tc;
  if (!tc) {
    tc = std::make_unique<TableCache>();
  }
  const uint64_t ep = cache_epoch_.load(std::memory_order_acquire);
  if (tc->owner_id != instance_id_ || tc->owner_epoch != ep) {
    tc->Clear();
    tc->owner_id = instance_id_;
    tc->owner_epoch = ep;
  }
  return *tc;
}

void JasmineTables::ClearCaches() {
  cache_epoch_.fetch_add(1, std::memory_order_release);
}

int JasmineTables::ReleaseColdPages() const {
  int applied = 0;
  for (const MappedFile* m : cold_maps_) {
    if (m->AdviseDontNeed()) ++applied;
  }
  return applied;
}

// ---- EF (Elias-Fano) ----

absl::Status JasmineTables::EF::Init(const MappedFile* m, size_t base_off,
                                     size_t max_end) {
  if (m == nullptr) {
    return absl::InvalidArgumentError("EF null mapped file");
  }
  const size_t limit = std::min(m->size(), max_end);
  if (base_off > limit || limit - base_off < 32) {
    return absl::InvalidArgumentError("EF header truncated");
  }
  m_ = m;
  n_ = m->UInt64AtByte(base_off);
  u_ = m->UInt64AtByte(base_off + 8);
  const uint32_t lf = m->UInt32AtByte(base_off + 16);
  l_ = lf & 0xFFu;
  if (l_ >= 64) {
    return absl::InvalidArgumentError("EF low bit width >= 64");
  }
  is_sel64_ = (lf & 0x100u) != 0;
  sel_len_ = m->UInt32AtByte(base_off + 20);
  low_len_ = m->UInt32AtByte(base_off + 24);
  high_len_ = m->UInt32AtByte(base_off + 28);

  const uint64_t sel_entry_size = is_sel64_ ? 8ULL : 4ULL;
  if (sel_len_ > static_cast<uint64_t>(limit) / sel_entry_size ||
      low_len_ > static_cast<uint64_t>(limit) / 8ULL ||
      high_len_ > static_cast<uint64_t>(limit) / 8ULL) {
    return absl::InvalidArgumentError("EF section length overflow");
  }
  const size_t sel_bytes = static_cast<size_t>(sel_len_ * sel_entry_size);
  const size_t low_bytes = static_cast<size_t>(low_len_ * 8ULL);
  const size_t high_bytes = static_cast<size_t>(high_len_ * 8ULL);

  sel_off_ = base_off + 32;
  if (sel_bytes > limit - sel_off_) {
    return absl::InvalidArgumentError("EF select section exceeds bounds");
  }
  low_off_ = sel_off_ + sel_bytes;
  if (low_bytes > limit - low_off_) {
    return absl::InvalidArgumentError("EF low section exceeds bounds");
  }
  high_off_ = low_off_ + low_bytes;
  if (high_bytes > limit - high_off_) {
    return absl::InvalidArgumentError("EF high section exceeds bounds");
  }
  if (n_ > 0) {
    const uint64_t need_sel = ((n_ - 1) >> 8) + 1;
    if (sel_len_ < need_sel) {
      return absl::InvalidArgumentError("EF select table smaller than n");
    }
    if (l_ > 0) {
      if (n_ > (std::numeric_limits<uint64_t>::max() - 63ULL) / l_) {
        return absl::InvalidArgumentError("EF low bit count overflow");
      }
      const uint64_t need_low_words = (n_ * l_ + 63ULL) >> 6;
      if (low_len_ < need_low_words) {
        return absl::InvalidArgumentError("EF low table smaller than n * l");
      }
    }
    if (high_len_ == 0) {
      return absl::InvalidArgumentError("EF high table empty for non-empty EF");
    }
  }
  low_mask_ = (l_ == 0) ? 0ULL : ((uint64_t{1} << l_) - 1ULL);
  return absl::OkStatus();
}

inline uint64_t JasmineTables::EF::LowAt(uint64_t i) const {
  if (l_ == 0 || m_ == nullptr || i >= n_) return 0;
  const uint64_t bp = i * l_;
  const uint64_t w = bp >> 6;
  if (w >= low_len_) return 0;
  const uint32_t off = static_cast<uint32_t>(bp & 63);
  uint64_t v = m_->UInt64AtByte(low_off_ + static_cast<size_t>(w) * 8) >> off;
  if (off + l_ > 64 && w + 1 < low_len_) {
    v |= m_->UInt64AtByte(low_off_ + static_cast<size_t>(w + 1) * 8)
         << (64 - off);
  }
  return v & low_mask_;
}

uint64_t JasmineTables::EF::Select1Pos(uint64_t i) const {
  if (m_ == nullptr || i >= n_) return 0;
  const uint64_t idx = i >> 8;
  if (idx >= sel_len_) return 0;
  const uint64_t pos =
      is_sel64_
          ? m_->UInt64AtByte(sel_off_ + static_cast<size_t>(idx) * 8)
          : static_cast<uint64_t>(
                m_->UInt32AtByte(sel_off_ + static_cast<size_t>(idx) * 4));
  int rem = static_cast<int>(i & 255);
  if (rem == 0) return pos;
  uint64_t wi = pos >> 6;
  if (wi >= high_len_) return pos;
  const uint32_t bit = static_cast<uint32_t>(pos & 63);
  uint64_t w =
      m_->UInt64AtByte(high_off_ + static_cast<size_t>(wi) * 8) &
      (~uint64_t{0} << bit);
  w &= (w - 1);  // Exclude the 1-bit at `pos` itself.
  while (true) {
    const int c = std::popcount(w);
    if (rem <= c) return (wi << 6) + Select1InWord(w, rem - 1);
    rem -= c;
    ++wi;
    if (wi >= high_len_) return high_len_ << 6;
    w = m_->UInt64AtByte(high_off_ + static_cast<size_t>(wi) * 8);
  }
}

inline uint64_t JasmineTables::EF::ValueAt(uint64_t i, uint64_t p1) const {
  if (p1 < i) return LowAt(i);
  return ((p1 - i) << l_) | LowAt(i);
}

uint64_t JasmineTables::EF::NextValueAfter(uint64_t i, uint64_t p1) const {
  if (m_ == nullptr || i + 1 >= n_) return 0;
  uint64_t wi = p1 >> 6;
  if (wi >= high_len_) return 0;
  const uint32_t bit = static_cast<uint32_t>(p1 & 63);
  uint64_t w = (bit < 63)
                   ? (m_->UInt64AtByte(high_off_ + static_cast<size_t>(wi) * 8) &
                      (~uint64_t{0} << (bit + 1)))
                   : 0ULL;
  while (w == 0) {
    ++wi;
    if (wi >= high_len_) return 0;
    w = m_->UInt64AtByte(high_off_ + static_cast<size_t>(wi) * 8);
  }
  const uint64_t p2 = (wi << 6) + static_cast<uint64_t>(std::countr_zero(w));
  if (p2 < i + 1) return LowAt(i + 1);
  return ((p2 - (i + 1)) << l_) | LowAt(i + 1);
}

uint64_t JasmineTables::EF::Get(uint64_t i) const {
  if (m_ == nullptr || i >= n_) return 0;
  const uint64_t p1 = Select1Pos(i);
  return ValueAt(i, p1);
}

void JasmineTables::EF::GetPair(uint64_t i, uint64_t* lo, uint64_t* hi) const {
  if (m_ == nullptr || i + 1 >= n_) {
    *lo = 0;
    *hi = 0;
    return;
  }
  const uint64_t p1 = Select1Pos(i);
  *lo = ValueAt(i, p1);
  *hi = NextValueAfter(i, p1);
}

// ---- PEF (Partitioned Elias-Fano, block=128) ----

absl::Status JasmineTables::PEF::Init(const MappedFile* m) {
  if (m == nullptr || m->size() < 32) {
    return absl::InvalidArgumentError("PEF file truncated");
  }
  m_ = m;
  n_ = m->UInt64AtByte(0);
  const uint64_t first_len_u64 = m->UInt64AtByte(16);
  const uint64_t off_len_u64 = m->UInt64AtByte(24);
  if (first_len_u64 > m->size() - 32 ||
      off_len_u64 > m->size() - 32 - first_len_u64) {
    return absl::InvalidArgumentError("PEF header exceeds file size");
  }
  const size_t first_len = static_cast<size_t>(first_len_u64);
  const size_t off_len = static_cast<size_t>(off_len_u64);
  if (auto st = block_first_.Init(m, 32, 32 + first_len); !st.ok()) {
    return st;
  }
  if (auto st = block_off_.Init(m, 32 + first_len, 32 + first_len + off_len);
      !st.ok()) {
    return st;
  }
  if (n_ > 0) {
    const uint64_t num_blocks = ((n_ - 1) >> 7) + 1;
    if (block_first_.n() < num_blocks || block_off_.n() < num_blocks + 1) {
      return absl::InvalidArgumentError("PEF block tables smaller than n");
    }
  }
  payload_off_ = 32 + first_len + off_len;
  return absl::OkStatus();
}

bool JasmineTables::PEF::LocalEFGet(size_t pay_start, size_t pay_end,
                                    uint32_t l, uint64_t low_mask,
                                    size_t high_start, uint32_t idx,
                                    uint64_t* out) const {
  if (m_ == nullptr || l > 64 || high_start > pay_end) return false;
  uint64_t lv = 0;
  if (l > 0) {
    const uint64_t bp = static_cast<uint64_t>(idx) * l;
    const size_t byte_off = static_cast<size_t>(bp >> 3);
    if (byte_off > pay_end - pay_start) return false;
    const size_t byte_pos = pay_start + byte_off;
    const uint32_t bit_off = static_cast<uint32_t>(bp & 7);
    if (bit_off + l <= 64) {
      lv = (m_->UInt64AtByteSafe(byte_pos) >> bit_off) & low_mask;
    } else {
      const uint64_t lo = m_->UInt64AtByteSafe(byte_pos) >> bit_off;
      const uint64_t hi = (byte_pos <= m_->size() && m_->size() - byte_pos > 8)
                              ? (m_->UInt64AtByteSafe(byte_pos + 8)
                                 << (64 - bit_off))
                              : 0ULL;
      lv = (lo | hi) & low_mask;
    }
  }
  int rem = static_cast<int>(idx);
  size_t wi = 0;
  while (wi * 8 < pay_end - high_start) {
    const uint64_t w = m_->UInt64AtByteSafe(high_start + wi * 8);
    const int c = std::popcount(w);
    if (rem < c) {
      const uint64_t hp = (wi << 6) + Select1InWord(w, rem);
      if (hp < idx) return false;
      const uint64_t high_part = (l >= 64) ? 0ULL : ((hp - idx) << l);
      *out = high_part | lv;
      return true;
    }
    rem -= c;
    ++wi;
  }
  return false;
}

int64_t JasmineTables::PEF::Find(uint64_t lo, uint64_t hi_in,
                                 uint64_t target) const {
  if (m_ == nullptr || lo >= hi_in || lo >= n_) return -1;
  const uint64_t hi = std::min(hi_in, n_);
  const uint64_t b_lo = lo >> 7;
  const uint64_t b_hi = (hi - 1) >> 7;
  uint64_t b = 0;
  uint64_t first = 0;
  if (b_lo == b_hi) {
    b = b_lo;
    first = block_first_.Get(b);
    if (target < first) return -1;
  } else {
    const uint64_t f_lo = block_first_.Get(b_lo);
    if (target < f_lo) return -1;
    uint64_t l = b_lo;
    uint64_t r = b_hi;
    uint64_t best_b = b_lo;
    uint64_t best_f = f_lo;
    while (l <= r) {
      const uint64_t mid = l + ((r - l) >> 1);
      const uint64_t fm = block_first_.Get(mid);
      if (fm <= target) {
        best_b = mid;
        best_f = fm;
        l = mid + 1;
      } else {
        if (mid == 0) break;
        r = mid - 1;
      }
    }
    b = best_b;
    first = best_f;
  }

  const uint64_t block_start = b << 7;
  const uint64_t block_end = std::min(block_start + 128, n_);
  const uint32_t k = static_cast<uint32_t>(block_end - block_start);
  const uint32_t idx_lo =
      (lo > block_start) ? static_cast<uint32_t>(lo - block_start) : 0;
  const uint32_t idx_hi =
      (hi < block_end) ? static_cast<uint32_t>(hi - block_start) : k;
  if (target == first) {
    return (idx_lo == 0) ? static_cast<int64_t>(block_start) : -1;
  }
  if (k == 1 || idx_hi <= 1) return -1;

  uint64_t off0 = 0;
  uint64_t off1 = 0;
  block_off_.GetPair(b, &off0, &off1);
  const size_t max_pay = m_->size() - payload_off_;
  if (off0 >= max_pay || off1 < off0 || off1 > max_pay) return -1;
  const size_t pay_abs = payload_off_ + static_cast<size_t>(off0);
  const size_t pay_end = payload_off_ + static_cast<size_t>(off1);
  if (pay_abs >= pay_end) return -1;
  const uint8_t tag = m_->Byte(pay_abs);
  const uint64_t delta = target - first;

  if (tag == 0xFF) {
    if (delta < k) {
      const uint32_t idx = static_cast<uint32_t>(delta);
      if (idx >= idx_lo && idx < idx_hi) {
        return static_cast<int64_t>(block_start + idx);
      }
    }
    return -1;
  }

  if (tag == 0xFE) {
    if (off1 < off0 + 1) return -1;
    const uint64_t bm_len = off1 - off0 - 1;
    const uint64_t bit_pos = delta - 1;
    if (bit_pos >= bm_len * 8) return -1;
    const size_t byte_idx = static_cast<size_t>(bit_pos >> 3);
    const uint32_t bit_off = static_cast<uint32_t>(bit_pos & 7);
    const size_t bm_start = pay_abs + 1;
    if (byte_idx >= pay_end - bm_start) return -1;
    if (((m_->Byte(bm_start + byte_idx) >> bit_off) & 1u) == 0) return -1;
    uint32_t rank = 1;
    size_t i = 0;
    while (i + 8 <= byte_idx) {
      rank += static_cast<uint32_t>(
          std::popcount(m_->UInt64AtByteSafe(bm_start + i)));
      i += 8;
    }
    while (i < byte_idx) {
      rank += static_cast<uint32_t>(std::popcount(m_->Byte(bm_start + i)));
      ++i;
    }
    if (bit_off > 0) {
      const uint8_t masked =
          m_->Byte(bm_start + byte_idx) & static_cast<uint8_t>((1u << bit_off) - 1u);
      rank += static_cast<uint32_t>(std::popcount(masked));
    }
    if (rank >= idx_lo && rank < idx_hi) {
      return static_cast<int64_t>(block_start + rank);
    }
    return -1;
  }

  // Mode 2: Local EF.
  const uint32_t l = tag;
  if (l > 64) return -1;
  const uint32_t m_cnt = k - 1;
  const size_t ef_start = pay_abs + 1;
  const size_t low_bytes = (static_cast<size_t>(m_cnt) * l + 7) >> 3;
  if (low_bytes > pay_end - ef_start) return -1;
  const size_t high_start = ef_start + low_bytes;
  const uint64_t low_mask =
      (l == 0) ? 0ULL : ((l == 64) ? ~uint64_t{0} : ((uint64_t{1} << l) - 1ULL));

  if (l == 64) {
    uint32_t lo_idx = std::max<uint32_t>(1, idx_lo);
    uint32_t hi_idx = idx_hi - 1;
    while (lo_idx <= hi_idx) {
      const uint32_t mid = (lo_idx + hi_idx) >> 1;
      uint64_t local_val = 0;
      if (!LocalEFGet(ef_start, pay_end, l, low_mask, high_start, mid - 1,
                      &local_val)) {
        return -1;
      }
      const uint64_t v = first + mid + local_val;
      if (v < target) {
        lo_idx = mid + 1;
      } else if (v > target) {
        if (mid == 0) break;
        hi_idx = mid - 1;
      } else {
        return static_cast<int64_t>(block_start + mid);
      }
    }
    return -1;
  }

  // 64-bit word-level single-pass scan with whole-word skipping.
  uint32_t cur_j = 0;
  uint64_t cur_h = 0;
  size_t byte_off = 0;
  const size_t high_len_bytes = pay_end - high_start;
  while (cur_j < m_cnt && byte_off < high_len_bytes) {
    if (delta < static_cast<uint64_t>(cur_j + 1)) return -1;
    const uint64_t rem_delta = delta - static_cast<uint64_t>(cur_j + 1);
    if (cur_h > (rem_delta >> l)) return -1;
    const uint64_t w = m_->UInt64AtByteSafe(high_start + byte_off);
    const uint32_t ones = static_cast<uint32_t>(std::popcount(w));
    const uint32_t zeros = 64 - ones;
    if (ones == 0) {
      cur_h += 64;
      byte_off += 8;
      continue;
    }
    const uint32_t next_j = cur_j + ones;
    if (next_j < m_cnt && delta >= static_cast<uint64_t>(next_j)) {
      const uint64_t min_rem = delta - static_cast<uint64_t>(next_j);
      if ((cur_h + zeros) < (min_rem >> l)) {
        cur_j = next_j;
        cur_h += zeros;
        byte_off += 8;
        continue;
      }
    }
    uint64_t rem_w = w;
    int prev_bit = -1;
    while (rem_w != 0 && cur_j < m_cnt) {
      const int bit = std::countr_zero(rem_w);
      cur_h += static_cast<uint64_t>(bit - prev_bit - 1);
      prev_bit = bit;
      if (delta < static_cast<uint64_t>(cur_j + 1)) return -1;
      const uint64_t need = delta - static_cast<uint64_t>(cur_j + 1);
      const uint64_t need_h = need >> l;
      if (cur_h > need_h) return -1;
      if (cur_h == need_h) {
        uint64_t low = 0;
        if (l > 0) {
          const uint64_t bp = static_cast<uint64_t>(cur_j) * l;
          const size_t bpos = ef_start + static_cast<size_t>(bp >> 3);
          const uint32_t bo = static_cast<uint32_t>(bp & 7);
          const uint64_t v0 = m_->UInt64AtByteSafe(bpos) >> bo;
          low = ((bo + l > 64)
                     ? (v0 | (m_->UInt64AtByteSafe(bpos + 8) << (64 - bo)))
                     : v0) &
                low_mask;
        }
        const uint64_t need_low = need & low_mask;
        if (low == need_low) {
          const uint32_t idx = cur_j + 1;
          return (idx >= idx_lo && idx < idx_hi)
                     ? static_cast<int64_t>(block_start + idx)
                     : -1;
        }
        if (low > need_low) return -1;
      }
      ++cur_j;
      rem_w &= (rem_w - 1);
    }
    cur_h += static_cast<uint64_t>(63 - prev_bit);
    byte_off += 8;
  }
  return -1;
}

// ---- HuffCount (block=64 Canonical Huffman) ----

absl::Status JasmineTables::HuffCount::Init(const MappedFile* m,
                                            size_t max_symbol_count) {
  if (m == nullptr || m->size() < 24) {
    return absl::InvalidArgumentError("HuffCount file truncated");
  }
  m_ = m;
  const uint32_t alpha = m->UInt32AtByte(8);
  const uint64_t ob_len_u64 = m->UInt64AtByte(16);
  if (alpha > 65536u) {
    return absl::InvalidArgumentError("HuffCount alphabet size exceeds 65536");
  }
  if (static_cast<size_t>(alpha) > m->size() - 24) {
    return absl::InvalidArgumentError("HuffCount code_lens exceed file size");
  }
  const size_t ob_off = 24 + static_cast<size_t>(alpha);
  if (ob_len_u64 > m->size() - ob_off) {
    return absl::InvalidArgumentError("HuffCount header exceeds file size");
  }
  const size_t ob_len = static_cast<size_t>(ob_len_u64);
  std::vector<uint8_t> code_lens(alpha);
  for (uint32_t i = 0; i < alpha; ++i) {
    code_lens[i] = m->Byte(24 + i);
  }
  if (auto st = blk_off_.Init(m, ob_off, ob_off + ob_len); !st.ok()) {
    return st;
  }
  data_off_ = ob_off + ob_len;

  uint32_t bl_count[kMaxLen + 1] = {};
  int ml = 0;
  size_t total_syms = 0;
  for (uint32_t s = 0; s < alpha; ++s) {
    const uint8_t l = code_lens[s];
    if (l > kMaxLen) {
      return absl::InvalidArgumentError("HuffCount code length exceeds 24");
    }
    if (l > 0) {
      if (s >= max_symbol_count) {
        return absl::InvalidArgumentError(
            "HuffCount active symbol exceeds LUT size");
      }
      ++bl_count[l];
      ++total_syms;
      if (l > ml) ml = l;
    }
  }
  max_len_ = ml;
  syms_.assign(total_syms, 0);
  std::memset(lut_sym_, 0, sizeof(lut_sym_));
  std::memset(lut_len_, 0, sizeof(lut_len_));
  std::memset(first_code_, 0, sizeof(first_code_));
  std::memset(first_idx_, 0, sizeof(first_idx_));

  uint32_t next_code[kMaxLen + 2] = {};
  uint64_t code = 0;
  uint32_t idx = 0;
  for (int l = 1; l <= max_len_; ++l) {
    code = (code + bl_count[l - 1]) << 1;
    const uint64_t max_codes_at_l = uint64_t{1} << l;
    if (code > max_codes_at_l || bl_count[l] > max_codes_at_l - code) {
      return absl::InvalidArgumentError("HuffCount violates Kraft inequality");
    }
    first_code_[l] = static_cast<uint32_t>(code);
    first_idx_[l] = idx;
    next_code[l] = idx;
    idx += bl_count[l];
  }
  first_code_[max_len_ + 1] = ~uint32_t{0};
  first_idx_[max_len_ + 1] = idx;

  for (uint32_t s = 0; s < alpha; ++s) {
    const uint8_t l = code_lens[s];
    if (l == 0) continue;
    const uint32_t pos = next_code[l]++;
    syms_[pos] = static_cast<uint16_t>(s);
    const uint32_t c = first_code_[l] + (pos - first_idx_[l]);
    if (l <= kLutBits) {
      const int shift = kLutBits - l;
      const uint32_t base = c << shift;
      const uint32_t rep = uint32_t{1} << shift;
      if (base > static_cast<uint32_t>(kLutSize) ||
          rep > static_cast<uint32_t>(kLutSize) - base) {
        return absl::InvalidArgumentError("HuffCount LUT overflow");
      }
      for (uint32_t k = 0; k < rep; ++k) {
        lut_sym_[base + k] = static_cast<uint16_t>(s);
        lut_len_[base + k] = l;
      }
    }
  }
  return absl::OkStatus();
}

uint32_t JasmineTables::HuffCount::Get(uint64_t pos) const {
  if (m_ == nullptr || max_len_ == 0) return 0;
  const uint64_t b = pos >> 6;
  if (b >= blk_off_.n()) return 0;
  const int rem = static_cast<int>(pos & 63);
  uint64_t cur_bit = blk_off_.Get(b);
  uint64_t buf = 0;
  int avail = 0;
  uint32_t sym = 0;
  for (int step = 0; step <= rem; ++step) {
    if (avail < 24) {
      const uint64_t byte_off = cur_bit >> 3;
      if (byte_off >= m_->size() - data_off_) return 0;
      const size_t bp = data_off_ + static_cast<size_t>(byte_off);
      const uint32_t bo = static_cast<uint32_t>(cur_bit & 7);
      buf = ByteSwap64(m_->UInt64AtByteSafe(bp)) << bo;
      avail = 64 - static_cast<int>(bo);
    }
    const uint32_t top = static_cast<uint32_t>(buf >> (64 - kLutBits));
    const uint8_t l0 = lut_len_[top];
    if (l0 > 0) {
      sym = lut_sym_[top];
      buf <<= l0;
      avail -= l0;
      cur_bit += l0;
    } else {
      const uint32_t w24 = static_cast<uint32_t>(buf >> 40);
      bool matched = false;
      for (int l = kLutBits + 1; l <= max_len_; ++l) {
        const uint32_t cnt = first_idx_[l + 1] - first_idx_[l];
        if (cnt == 0) continue;
        const uint32_t c = w24 >> (24 - l);
        const uint32_t fc = first_code_[l];
        if (c >= fc && c < fc + cnt) {
          sym = syms_[first_idx_[l] + (c - fc)];
          buf <<= l;
          avail -= l;
          cur_bit += l;
          matched = true;
          break;
        }
      }
      if (!matched) return 0;
    }
  }
  return sym;
}

// ---- VocabV2 (DenseByte + 16-word Front-Coding + 21-bit perm) ----

absl::Status JasmineTables::VocabV2::Open(absl::string_view path) {
  auto mf_or = MappedFile::Open(path, /*random_access=*/true);
  if (!mf_or.ok()) return mf_or.status();
  if (mf_or->size() < 24) {
    return absl::InvalidArgumentError(absl::StrCat("vocab.fc truncated: ", path));
  }
  const MappedFile& mf = *mf_or;
  const int32_t v = mf.Int32AtByte(0);
  const uint32_t lut_len = mf.UInt32AtByte(4);
  const int32_t blk_count = mf.Int32AtByte(8);
  const uint32_t data_len = mf.UInt32AtByte(12);
  if (v < 0 || blk_count < 0 || (v > 0 && blk_count == 0)) {
    return absl::InvalidArgumentError(
        absl::StrCat("vocab.fc invalid header counts: ", path));
  }
  const uint64_t lut_bytes = static_cast<uint64_t>(lut_len) * 2ULL;
  const uint64_t blk_off_bytes =
      (static_cast<uint64_t>(blk_count) + 1ULL) * 4ULL;
  const uint64_t perm_bytes =
      (static_cast<uint64_t>(v) * 21ULL + 7ULL) >> 3;
  const size_t fsize = mf.size();
  if (lut_bytes > fsize - 24) {
    return absl::InvalidArgumentError(absl::StrCat("vocab.fc lut OOB: ", path));
  }
  const size_t blk_off_base = 24 + static_cast<size_t>(lut_bytes);
  if (blk_off_bytes > fsize - blk_off_base) {
    return absl::InvalidArgumentError(
        absl::StrCat("vocab.fc block offsets OOB: ", path));
  }
  const size_t data_base = blk_off_base + static_cast<size_t>(blk_off_bytes);
  if (static_cast<uint64_t>(data_len) > fsize - data_base) {
    return absl::InvalidArgumentError(
        absl::StrCat("vocab.fc data exceeds file size: ", path));
  }
  const size_t perm_base = data_base + static_cast<size_t>(data_len);
  if (perm_bytes > fsize - perm_base) {
    return absl::InvalidArgumentError(
        absl::StrCat("vocab.fc perm table exceeds file size: ", path));
  }

  file_ = std::move(*mf_or);
  v_ = v;
  blk_count_ = blk_count;
  blk_off_base_ = blk_off_base;
  data_base_ = data_base;
  perm_base_ = perm_base;
  lut_.resize(lut_len);
  for (uint32_t i = 0; i < lut_len; ++i) {
    lut_[i] = file_.UInt16AtByte(24 + static_cast<size_t>(i) * 2);
  }
  return absl::OkStatus();
}

inline bool JasmineTables::VocabV2::ReadLen(size_t* o, uint32_t* out) const {
  if (*o >= perm_base_) return false;
  const uint8_t b = file_.Byte(*o);
  if (b < 255) {
    ++(*o);
    *out = b;
    return true;
  }
  if (perm_base_ - *o < 3) return false;
  *out = file_.UInt16AtByte(*o + 1);
  *o += 3;
  return true;
}

int JasmineTables::VocabV2::CompareDenseDirect(
    size_t o, uint32_t ln, absl::Span<const uint16_t> target) const {
  const uint32_t w_len = static_cast<uint32_t>(target.size());
  const uint32_t m_len = std::min(ln, w_len);
  const uint16_t* lt = lut_.data();
  const size_t lut_sz = lut_.size();
  const uint8_t* raw = file_.data();
  const size_t limit = perm_base_;
  for (uint32_t i = 0; i < m_len; ++i) {
    if (o >= limit) return -1;
    const uint8_t b = raw[o++];
    uint16_t ch = 0;
    if (b < kDenseSingleMax) {
      if (b >= lut_sz) return -1;
      ch = lt[b];
    } else if (b < 255) {
      if (o >= limit) return -1;
      const uint8_t b2 = raw[o++];
      const size_t idx =
          kDenseSingleMax + (static_cast<size_t>(b - kDenseSingleMax) << 8) + b2;
      if (idx >= lut_sz) return -1;
      ch = lt[idx];
    } else {
      if (limit - o < 2) return -1;
      ch = static_cast<uint16_t>(raw[o]) |
           (static_cast<uint16_t>(raw[o + 1]) << 8);
      o += 2;
    }
    if (ch != target[i]) {
      return static_cast<int>(ch) - static_cast<int>(target[i]);
    }
  }
  return static_cast<int>(ln) - static_cast<int>(w_len);
}

bool JasmineTables::VocabV2::ReadDense(size_t o, uint32_t n, uint16_t* dst,
                                       size_t* next_o) const {
  const uint16_t* lt = lut_.data();
  const size_t lut_sz = lut_.size();
  const uint8_t* raw = file_.data();
  const size_t limit = perm_base_;
  for (uint32_t i = 0; i < n; ++i) {
    if (o >= limit) return false;
    const uint8_t b = raw[o++];
    if (b < kDenseSingleMax) {
      if (b >= lut_sz) return false;
      dst[i] = lt[b];
    } else if (b < 255) {
      if (o >= limit) return false;
      const uint8_t b2 = raw[o++];
      const size_t idx =
          kDenseSingleMax + (static_cast<size_t>(b - kDenseSingleMax) << 8) + b2;
      if (idx >= lut_sz) return false;
      dst[i] = lt[idx];
    } else {
      if (limit - o < 2) return false;
      dst[i] = static_cast<uint16_t>(raw[o]) |
               (static_cast<uint16_t>(raw[o + 1]) << 8);
      o += 2;
    }
  }
  *next_o = o;
  return true;
}

inline int32_t JasmineTables::VocabV2::PermAt(int32_t lex_idx) const {
  if (lex_idx < 0 || lex_idx >= v_) return -1;
  const uint64_t bp = static_cast<uint64_t>(lex_idx) * 21ULL;
  const size_t byte_pos = perm_base_ + static_cast<size_t>(bp >> 3);
  const uint32_t bit_off = static_cast<uint32_t>(bp & 7);
  const uint32_t v = file_.UInt32AtByteSafe(byte_pos);
  return static_cast<int32_t>((v >> bit_off) & 0x1FFFFFu);
}

int32_t JasmineTables::VocabV2::LookupUtf8(absl::string_view word) const {
  if (v_ <= 0 || blk_count_ <= 0) return -1;

  // Encode UTF-8 query to UTF-16LE on stack (heap fallback for >128 code units).
  uint16_t target_stack[128];
  std::vector<uint16_t> target_heap;
  size_t tlen = 0;
  auto push_u16 = [&](uint16_t cu) {
    if (tlen < 128 && target_heap.empty()) {
      target_stack[tlen++] = cu;
    } else {
      if (target_heap.empty()) {
        target_heap.assign(target_stack, target_stack + tlen);
      }
      target_heap.push_back(cu);
      ++tlen;
    }
  };
  for (size_t i = 0; i < word.size();) {
    uint32_t cp = NextCodePoint(word, &i);
    if (cp <= 0xFFFFu) {
      push_u16(static_cast<uint16_t>(cp));
    } else {
      cp -= 0x10000u;
      push_u16(static_cast<uint16_t>(0xD800u | (cp >> 10)));
      push_u16(static_cast<uint16_t>(0xDC00u | (cp & 0x3FFu)));
    }
  }
  const uint16_t* target_ptr =
      target_heap.empty() ? target_stack : target_heap.data();
  absl::Span<const uint16_t> target(target_ptr, tlen);

  // Binary search block heads with early-exit direct dense comparison.
  int32_t lo = 0;
  int32_t hi = blk_count_ - 1;
  int32_t best = -1;
  while (lo <= hi) {
    const int32_t mid = lo + ((hi - lo) >> 1);
    const size_t rel_off = static_cast<size_t>(
        file_.UInt32AtByte(blk_off_base_ + static_cast<size_t>(mid) * 4));
    if (rel_off >= perm_base_ - data_base_) return -1;
    size_t o = data_base_ + rel_off;
    uint32_t ln = 0;
    if (!ReadLen(&o, &ln)) return -1;
    if (CompareDenseDirect(o, ln, target) <= 0) {
      best = mid;
      lo = mid + 1;
    } else {
      hi = mid - 1;
    }
  }
  if (best < 0) return -1;

  // Linear scan within the 16-word front-coded block.
  uint16_t buf_stack[128];
  std::vector<uint16_t> buf_heap;
  uint16_t* buf = buf_stack;
  size_t buf_cap = 128;
  auto ensure_buf = [&](size_t need, size_t keep) {
    if (need <= buf_cap) return;
    const size_t next_cap = std::max(need, buf_cap * 2);
    if (buf_heap.empty()) {
      buf_heap.resize(next_cap);
      const size_t copy_n = std::min(keep, buf_cap);
      if (copy_n > 0) std::memcpy(buf_heap.data(), buf_stack, copy_n * 2);
    } else {
      buf_heap.resize(next_cap);
    }
    buf = buf_heap.data();
    buf_cap = next_cap;
  };

  const int32_t s = best * kBlockSize;
  const int32_t e = std::min(s + kBlockSize, v_);
  const size_t best_rel = static_cast<size_t>(
      file_.UInt32AtByte(blk_off_base_ + static_cast<size_t>(best) * 4));
  if (best_rel >= perm_base_ - data_base_) return -1;
  size_t o = data_base_ + best_rel;
  int32_t found = -1;
  uint32_t prev_len = 0;
  for (int32_t idx = s; idx < e; ++idx) {
    uint32_t ln = 0;
    if (idx == s) {
      if (!ReadLen(&o, &ln)) return -1;
      ensure_buf(ln, 0);
      if (!ReadDense(o, ln, buf, &o)) return -1;
    } else {
      uint32_t lcp = 0;
      uint32_t suf_len = 0;
      if (!ReadLen(&o, &lcp) || !ReadLen(&o, &suf_len)) return -1;
      if (lcp > prev_len) return -1;
      if (suf_len > std::numeric_limits<uint32_t>::max() - lcp) return -1;
      ln = lcp + suf_len;
      ensure_buf(ln, lcp);
      if (!ReadDense(o, suf_len, buf + lcp, &o)) return -1;
    }
    prev_len = ln;
    const uint32_t m_len = std::min(ln, static_cast<uint32_t>(tlen));
    int cmp = 0;
    for (uint32_t k = 0; k < m_len; ++k) {
      if (buf[k] != target_ptr[k]) {
        cmp = static_cast<int>(buf[k]) - static_cast<int>(target_ptr[k]);
        break;
      }
    }
    if (cmp == 0) {
      cmp = static_cast<int>(ln) - static_cast<int>(tlen);
    }
    if (cmp == 0) {
      found = PermAt(idx);
    } else if (cmp > 0) {
      break;
    }
  }
  return found;
}

// ---- UniV2 (2-segment descending RLE + EF expanded at startup) ----

absl::Status JasmineTables::UniV2::Open(absl::string_view path,
                                        int32_t max_vocab_ids) {
  auto mf_or = MappedFile::Open(path);
  if (!mf_or.ok()) return mf_or.status();
  const MappedFile& m = *mf_or;
  if (m.size() < 40) {
    return absl::InvalidArgumentError(absl::StrCat("uni.v2 truncated: ", path));
  }
  const int32_t vecs = m.Int32AtByte(4);
  const int32_t seg0_runs = m.Int32AtByte(12);
  const size_t s0a = m.UInt32AtByte(16);
  const size_t s0b = m.UInt32AtByte(20);
  const int32_t seg1_runs = m.Int32AtByte(28);
  const size_t s1a = m.UInt32AtByte(32);
  if (vecs < 0 || seg0_runs < 0 || seg1_runs < 0 || max_vocab_ids < 0) {
    return absl::InvalidArgumentError(
        absl::StrCat("uni.v2 invalid negative header field: ", path));
  }
  if (vecs > max_vocab_ids || seg0_runs > vecs ||
      seg1_runs > max_vocab_ids - vecs) {
    return absl::InvalidArgumentError(
        absl::StrCat("uni.v2 run count exceeds vocab size: ", path));
  }

  size_t o = 40;
  if (s0a > m.size() - o) {
    return absl::InvalidArgumentError(absl::StrCat("uni.v2 s0a OOB: ", path));
  }
  EF e0s, e0v, e1s, e1v;
  if (auto st = e0s.Init(&m, o, o + s0a); !st.ok()) return st;
  o += s0a;
  if (s0b > m.size() - o) {
    return absl::InvalidArgumentError(absl::StrCat("uni.v2 s0b OOB: ", path));
  }
  if (auto st = e0v.Init(&m, o, o + s0b); !st.ok()) return st;
  o += s0b;
  if (s1a > m.size() - o) {
    return absl::InvalidArgumentError(absl::StrCat("uni.v2 s1a OOB: ", path));
  }
  if (auto st = e1s.Init(&m, o, o + s1a); !st.ok()) return st;
  o += s1a;
  if (auto st = e1v.Init(&m, o, m.size()); !st.ok()) return st;

  auto decode_segment = [&](const EF& es, const EF& ev, int32_t runs,
                            int32_t max_start, std::vector<int32_t>* starts,
                            std::vector<int64_t>* vals,
                            const char* seg_name) -> absl::Status {
    starts->clear();
    vals->clear();
    if (runs == 0) return absl::OkStatus();
    if (es.n() < static_cast<uint64_t>(runs) + 1 ||
        ev.n() < static_cast<uint64_t>(runs)) {
      return absl::InvalidArgumentError(absl::StrCat(
          "uni.v2 ", seg_name, " run count exceeds EF size: ", path));
    }
    starts->resize(static_cast<size_t>(runs) + 1);
    vals->resize(static_cast<size_t>(runs));
    for (int32_t r = 0; r <= runs; ++r) {
      const uint64_t raw = es.Get(static_cast<uint64_t>(r));
      if (raw > static_cast<uint64_t>(max_start)) {
        return absl::InvalidArgumentError(
            absl::StrCat("uni.v2 ", seg_name, " start out of range: ", path));
      }
      const int32_t s_val = static_cast<int32_t>(raw);
      if (r > 0 && s_val < (*starts)[r - 1]) {
        return absl::InvalidArgumentError(
            absl::StrCat("uni.v2 ", seg_name, " starts not monotonic: ", path));
      }
      (*starts)[r] = s_val;
    }
    for (int32_t r = 0; r < runs; ++r) {
      const uint64_t raw_v = ev.Get(static_cast<uint64_t>(runs - 1 - r));
      if (raw_v > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        return absl::InvalidArgumentError(
            absl::StrCat("uni.v2 ", seg_name, " value overflow: ", path));
      }
      (*vals)[r] = static_cast<int64_t>(raw_v);
    }
    return absl::OkStatus();
  };

  std::vector<int32_t> s0_starts, s1_starts;
  std::vector<int64_t> s0_vals, s1_vals;
  if (auto st = decode_segment(e0s, e0v, seg0_runs, vecs, &s0_starts, &s0_vals,
                               "seg0");
      !st.ok()) {
    return st;
  }
  if (auto st = decode_segment(e1s, e1v, seg1_runs, max_vocab_ids - vecs,
                               &s1_starts, &s1_vals, "seg1");
      !st.ok()) {
    return st;
  }

  int64_t sum = 0;
  auto accumulate = [&](const std::vector<int32_t>& starts,
                        const std::vector<int64_t>& vals) -> absl::Status {
    for (size_t r = 0; r < vals.size(); ++r) {
      const int64_t len =
          static_cast<int64_t>(starts[r + 1]) - static_cast<int64_t>(starts[r]);
      const int64_t val = vals[r];
      if (len > 0 && val > std::numeric_limits<int64_t>::max() / len) {
        return absl::InvalidArgumentError(
            absl::StrCat("uni.v2 sum overflow: ", path));
      }
      const int64_t term = len * val;
      if (term > std::numeric_limits<int64_t>::max() - sum) {
        return absl::InvalidArgumentError(
            absl::StrCat("uni.v2 sum overflow: ", path));
      }
      sum += term;
    }
    return absl::OkStatus();
  };
  if (auto st = accumulate(s0_starts, s0_vals); !st.ok()) return st;
  if (auto st = accumulate(s1_starts, s1_vals); !st.ok()) return st;

  vecs_ = vecs;
  seg0_starts_ = std::move(s0_starts);
  seg0_vals_ = std::move(s0_vals);
  seg1_starts_ = std::move(s1_starts);
  seg1_vals_ = std::move(s1_vals);
  total_sum_ = sum;
  return absl::OkStatus();
}

int64_t JasmineTables::UniV2::LookupRun(const std::vector<int32_t>& starts,
                                        const std::vector<int64_t>& vals,
                                        int32_t idx) {
  if (vals.empty()) return 0;
  int32_t lo = 0;
  int32_t hi = static_cast<int32_t>(vals.size()) - 1;
  int32_t best = 0;
  while (lo <= hi) {
    const int32_t mid = lo + ((hi - lo) >> 1);
    if (starts[mid] <= idx) {
      best = mid;
      lo = mid + 1;
    } else {
      hi = mid - 1;
    }
  }
  return vals[best];
}

int64_t JasmineTables::UniV2::Get(int32_t id) const {
  if (id < 0) return 0;
  if (id < vecs_) {
    return LookupRun(seg0_starts_, seg0_vals_, id);
  }
  return LookupRun(seg1_starts_, seg1_vals_, id - vecs_);
}

// ---- BlockSparseU64 (df.v2 / cwn1.v2) ----

absl::Status JasmineTables::BlockSparseU64::Open(absl::string_view path) {
  auto mf_or = MappedFile::Open(path, /*random_access=*/true);
  if (!mf_or.ok()) return mf_or.status();
  if (mf_or->size() < 16) {
    return absl::InvalidArgumentError(
        absl::StrCat("BlockSparseU64 truncated: ", path));
  }
  const int32_t n = mf_or->Int32AtByte(0);
  const int32_t num_block = mf_or->Int32AtByte(4);
  if (n < 0 || num_block < 0) {
    return absl::InvalidArgumentError(
        absl::StrCat("BlockSparseU64 negative header count: ", path));
  }
  if (n > 0) {
    const uint64_t need_blocks = (static_cast<uint64_t>(n) + 63ULL) >> 6;
    if (static_cast<uint64_t>(num_block) < need_blocks) {
      return absl::InvalidArgumentError(
          absl::StrCat("BlockSparseU64 num_block smaller than n: ", path));
    }
  }
  const uint64_t off_bytes = (static_cast<uint64_t>(num_block) + 1ULL) * 4ULL;
  if (off_bytes > mf_or->size() - 16) {
    return absl::InvalidArgumentError(
        absl::StrCat("BlockSparseU64 header exceeds file size: ", path));
  }
  file_ = std::move(*mf_or);
  n_ = n;
  num_block_ = num_block;
  blk_off_base_ = 16;
  data_base_ = 16 + static_cast<size_t>(off_bytes);
  return absl::OkStatus();
}

uint64_t JasmineTables::BlockSparseU64::Get(int32_t id) const {
  if (id < 0 || id >= n_) return 0;
  const uint32_t b = static_cast<uint32_t>(id) >> 6;
  if (b >= static_cast<uint32_t>(num_block_)) return 0;
  const uint32_t bit = static_cast<uint32_t>(id) & 63u;
  const size_t rel_o = static_cast<size_t>(
      file_.UInt32AtByte(blk_off_base_ + static_cast<size_t>(b) * 4));
  if (rel_o >= file_.size() - data_base_) return 0;
  const size_t o = data_base_ + rel_o;
  const uint8_t bw = file_.Byte(o);
  if (bw == 0xFF || bw == 0 || bw > 64) return 0;
  if (!file_.HasRange(o + 1, 8)) return 0;
  const uint64_t mask = file_.UInt64AtByte(o + 1);
  if (((mask >> bit) & 1ULL) == 0) return 0;
  const uint32_t rank =
      static_cast<uint32_t>(std::popcount(mask & ((uint64_t{1} << bit) - 1ULL)));
  const size_t pay = o + 9;
  const uint64_t bp = static_cast<uint64_t>(rank) * bw;
  const uint64_t rel_byte = bp >> 3;
  if (rel_byte >= file_.size() - pay) return 0;
  const size_t byte_pos = pay + static_cast<size_t>(rel_byte);
  const uint32_t bit_off = static_cast<uint32_t>(bp & 7);
  const uint64_t val_mask =
      (bw == 64) ? ~uint64_t{0} : ((uint64_t{1} << bw) - 1ULL);
  if (bit_off + bw <= 64) {
    return (file_.UInt64AtByteSafe(byte_pos) >> bit_off) & val_mask;
  }
  const uint64_t lo = file_.UInt64AtByteSafe(byte_pos) >> bit_off;
  const uint64_t hi = (file_.size() - byte_pos > 8)
                          ? (file_.UInt64AtByteSafe(byte_pos + 8)
                             << (64 - bit_off))
                          : 0ULL;
  return (lo | hi) & val_mask;
}

// ---- VecStore (int8 / nf4 / svdp5_nf4) ----

bool JasmineTables::VecStore::RawVector(int32_t row,
                                        std::vector<float>* out) const {
  if (row < 0 || dim <= 0 || scale == nullptr || data == nullptr) return false;
  const size_t row_u = static_cast<size_t>(row);
  const size_t dim_u = static_cast<size_t>(dim);
  if (!scale->HasRange(row_u * 4, 4) || row_u > scale->size() / 4) return false;
  out->resize(dim_u);
  float* x = out->data();
  const float amax = scale->Float(row_u);
  if (!(amax > 0.0f)) return false;

  switch (mode) {
    case Mode::kInt8: {
      if (row_u > data->size() / dim_u ||
          !data->HasRange(row_u * dim_u, dim_u)) {
        return false;
      }
      const float sc = amax / 127.0f;
      const size_t base = row_u * dim_u;
      const int8_t* src = reinterpret_cast<const int8_t*>(data->data() + base);
      for (int32_t i = 0; i < dim; ++i) {
        x[i] = static_cast<float>(src[i]) * sc;
      }
      break;
    }
    case Mode::kNf4: {
      const size_t half = dim_u >> 1;
      if (half == 0 || row_u > data->size() / half ||
          !data->HasRange(row_u * half, half)) {
        return false;
      }
      const size_t base = row_u * half;
      const uint8_t* src = data->data() + base;
      for (size_t i = 0; i < half; ++i) {
        const uint8_t b = src[i];
        const size_t o = i << 1;
        x[o] = kNf4Levels[b & 0x0Fu] * amax;
        x[o + 1] = kNf4Levels[(b >> 4) & 0x0Fu] * amax;
      }
      break;
    }
    case Mode::kSvdp5Nf4: {
      const size_t half = dim_u >> 1;
      if (half == 0 || sym_weight.size() < dim_u ||
          row_u > data->size() / half ||
          !data->HasRange(row_u * half, half)) {
        return false;
      }
      const size_t base = row_u * half;
      const uint8_t* src = data->data() + base;
      const float* w = sym_weight.data();
      for (size_t i = 0; i < half; ++i) {
        const uint8_t b = src[i];
        const size_t o = i << 1;
        x[o] = (kNf4Levels[b & 0x0Fu] * amax) * w[o];
        x[o + 1] = (kNf4Levels[(b >> 4) & 0x0Fu] * amax) * w[o + 1];
      }
      break;
    }
  }
  float s = 0.0f;
  for (int32_t i = 0; i < dim; ++i) s += x[i] * x[i];
  return (s > 0.0f);
}

// ---- JasmineTables::Open ----

const MappedFile* JasmineTables::OpenRandomMapped(
    const std::string& path, bool cold, const std::atomic<bool>* cancel,
    absl::Status* status) {
  if (IsCanceled(cancel)) {
    *status = absl::CancelledError("JasmineTables::Open canceled");
    return nullptr;
  }
  auto mf_or = MappedFile::Open(path, /*random_access=*/true);
  if (!mf_or.ok()) {
    *status = mf_or.status();
    return nullptr;
  }
  auto ptr = std::make_unique<MappedFile>(std::move(*mf_or));
  const MappedFile* raw = ptr.get();
  owned_maps_.push_back(std::move(ptr));
  if (cold) cold_maps_.push_back(raw);
  return raw;
}

absl::StatusOr<std::unique_ptr<JasmineTables>> JasmineTables::Open(
    absl::string_view dir, const std::atomic<bool>* cancel) {
  if (IsCanceled(cancel)) {
    return absl::CancelledError("JasmineTables::Open canceled");
  }
  auto t = std::make_unique<JasmineTables>();

  // 1. Parse meta.txt (Pack v2 only).
  auto meta_text_or = ReadTextFile(JoinPath(dir, "meta.txt"));
  if (!meta_text_or.ok()) return meta_text_or.status();
  std::unordered_map<std::string, std::string> meta;
  {
    const std::string& txt = *meta_text_or;
    size_t pos = 0;
    while (pos < txt.size()) {
      size_t eol = txt.find('\n', pos);
      if (eol == std::string::npos) eol = txt.size();
      absl::string_view line(txt.data() + pos, eol - pos);
      pos = (eol < txt.size()) ? eol + 1 : txt.size();
      if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
      size_t eq = line.find('=');
      if (eq != absl::string_view::npos) {
        absl::string_view k = line.substr(0, eq);
        absl::string_view v = line.substr(eq + 1);
        while (!k.empty() && (k.front() == ' ' || k.front() == '\t'))
          k.remove_prefix(1);
        while (!k.empty() && (k.back() == ' ' || k.back() == '\t'))
          k.remove_suffix(1);
        while (!v.empty() && (v.front() == ' ' || v.front() == '\t'))
          v.remove_prefix(1);
        while (!v.empty() && (v.back() == ' ' || v.back() == '\t'))
          v.remove_suffix(1);
        meta[std::string(k)] = std::string(v);
      }
    }
  }

  auto req_i64 = [&](const char* k) -> absl::StatusOr<int64_t> {
    auto it = meta.find(k);
    if (it == meta.end()) {
      return absl::InvalidArgumentError(absl::StrCat("meta.txt missing ", k));
    }
    return ParseI64(it->second);
  };
  auto opt_i64 = [&](const char* k, int64_t def) -> int64_t {
    auto it = meta.find(k);
    if (it == meta.end()) return def;
    int64_t v = def;
    return absl::SimpleAtoi(it->second, &v) ? v : def;
  };
  auto opt_str = [&](const char* k, absl::string_view def) -> std::string {
    auto it = meta.find(k);
    return it == meta.end() ? std::string(def) : it->second;
  };

  const int64_t pack_ver = opt_i64("pack_version", 0);
  if (pack_ver != 2) {
    return absl::InvalidArgumentError(absl::StrCat(
        "expected Pack v2 (pack_version=2) in ", dir, "/meta.txt, got ",
        pack_ver));
  }

  auto v_or = req_i64("V");
  auto n_or = req_i64("N");
  auto idb_or = req_i64("id_bits");
  auto chb_or = req_i64("char_bits");
  if (!v_or.ok()) return v_or.status();
  if (!n_or.ok()) return n_or.status();
  if (!idb_or.ok()) return idb_or.status();
  if (!chb_or.ok()) return chb_or.status();

  if (*idb_or != 21 || *chb_or != 16) {
    return absl::InvalidArgumentError(absl::StrCat(
        "unexpected Pack v2 packing in meta.txt: id_bits=", *idb_or,
        " char_bits=", *chb_or));
  }

  if (*v_or < 0 || *n_or < 0) {
    return absl::InvalidArgumentError("meta.txt has negative V or N");
  }
  const int64_t vecs_raw = opt_i64("vecs", 0);
  const int64_t dim_raw = opt_i64("dim", 0);
  if (vecs_raw < 0 || dim_raw < 0 ||
      vecs_raw > std::numeric_limits<int32_t>::max() ||
      dim_raw > std::numeric_limits<int32_t>::max()) {
    return absl::InvalidArgumentError("meta.txt has invalid vecs or dim");
  }
  if (*v_or + 2 > (1 << 21)) {
    return absl::InvalidArgumentError(
        absl::StrCat("V+2=", *v_or + 2, " exceeds 21-bit ID range"));
  }
  t->v_ = static_cast<int32_t>(*v_or);
  t->n_ = *n_or;
  t->char_total_ = opt_i64("char_total", 0);
  t->vecs_ = static_cast<int32_t>(vecs_raw);
  t->dim_ = static_cast<int32_t>(dim_raw);
  t->count_mode_ = opt_str("count_mode", "log11");
  t->bos_ = t->v_;
  t->eos_ = t->v_ + 1;

  auto make_lut =
      [&](const char* meta_key) -> absl::StatusOr<std::vector<int64_t>> {
    if (t->count_mode_ == "log11") {
      return BuildLogQLut(31, 2047, opt_i64(meta_key, 2047));
    }
    if (t->count_mode_ == "log9") {
      return BuildLogQLut(15, 511, opt_i64(meta_key, 511));
    }
    if (t->count_mode_ == "log8") {
      return BuildLogQLut(15, 255, opt_i64(meta_key, 255));
    }
    return absl::InvalidArgumentError(
        absl::StrCat("unsupported count_mode=", t->count_mode_));
  };

  // 2. Vocab & 1-gram fixed tables (vocab.fc, uni.v2, df.v2).
  if (IsCanceled(cancel)) {
    return absl::CancelledError("JasmineTables::Open canceled");
  }
  if (auto st = t->vocab_.Open(JoinPath(dir, "vocab.fc")); !st.ok()) return st;
  if (IsCanceled(cancel)) {
    return absl::CancelledError("JasmineTables::Open canceled");
  }
  if (auto st = t->uni_.Open(JoinPath(dir, "uni.v2"), t->v_ + 2); !st.ok()) {
    return st;
  }
  if (IsCanceled(cancel)) {
    return absl::CancelledError("JasmineTables::Open canceled");
  }
  if (auto st = t->df_delta_.Open(JoinPath(dir, "df.v2")); !st.ok()) return st;

  absl::Status st;
  auto open_map = [&](absl::string_view fname, bool cold) -> const MappedFile* {
    return t->OpenRandomMapped(JoinPath(dir, fname), cold, cancel, &st);
  };

  // 3. wng (optional: w1.off.ef .. w3.cnt).
  if (IsCanceled(cancel)) {
    return absl::CancelledError("JasmineTables::Open canceled");
  }
  if (FileExists(JoinPath(dir, "w1.off.ef"))) {
    t->has_wng_ = true;
    const MappedFile* w1_m = open_map("w1.off.ef", false);
    if (!w1_m) return st;
    const MappedFile* w2_id_m = open_map("w2.id.pef", false);
    if (!w2_id_m) return st;
    const MappedFile* w2_cnt_m = open_map("w2.cnt", false);
    if (!w2_cnt_m) return st;
    const MappedFile* w2_ch_m = open_map("w2.child.ef", false);
    if (!w2_ch_m) return st;
    const MappedFile* w3_base_m = open_map("w3.base.ef", true);
    if (!w3_base_m) return st;
    const MappedFile* w3_id_m = open_map("w3.id.pef", true);
    if (!w3_id_m) return st;
    const MappedFile* w3_cnt_m = open_map("w3.cnt", true);
    if (!w3_cnt_m) return st;

    auto w2l = make_lut("log_max_w2");
    if (!w2l.ok()) return w2l.status();
    auto w3l = make_lut("log_max_w3");
    if (!w3l.ok()) return w3l.status();
    t->w2_lut_ = std::move(*w2l);
    t->w3_lut_ = std::move(*w3l);

    if (auto s = t->w1_off_.Init(w1_m, 0); !s.ok()) return s;
    if (auto s = t->w2_id_.Init(w2_id_m); !s.ok()) return s;
    if (auto s = t->w2_cnt_.Init(w2_cnt_m, t->w2_lut_.size()); !s.ok()) return s;
    if (auto s = t->w2_child_.Init(w2_ch_m, 0); !s.ok()) return s;
    if (auto s = t->w3_base_.Init(w3_base_m, 0); !s.ok()) return s;
    if (auto s = t->w3_id_.Init(w3_id_m); !s.ok()) return s;
    if (auto s = t->w3_cnt_.Init(w3_cnt_m, t->w3_lut_.size()); !s.ok()) return s;
  }

  // 4. cwn (optional: cw1.off.ef + cwn1.v2).
  if (IsCanceled(cancel)) {
    return absl::CancelledError("JasmineTables::Open canceled");
  }
  if (FileExists(JoinPath(dir, "cw1.off.ef")) &&
      FileExists(JoinPath(dir, "cwn1.v2"))) {
    t->has_cwn_ = true;
    if (auto cs = t->cwn1_.Open(JoinPath(dir, "cwn1.v2")); !cs.ok()) return cs;
    const MappedFile* cw1_m = open_map("cw1.off.ef", false);
    if (!cw1_m) return st;
    const MappedFile* cw2_id_m = open_map("cw2.id.pef", false);
    if (!cw2_id_m) return st;
    const MappedFile* cw2_cnt_m = open_map("cw2.cnt", false);
    if (!cw2_cnt_m) return st;
    const MappedFile* cw2_ch_m = open_map("cw2.child.ef", false);
    if (!cw2_ch_m) return st;
    const MappedFile* cw3_base_m = open_map("cw3.base.ef", true);
    if (!cw3_base_m) return st;
    const MappedFile* cw3_id_m = open_map("cw3.id.pef", true);
    if (!cw3_id_m) return st;
    const MappedFile* cw3_cnt_m = open_map("cw3.cnt", true);
    if (!cw3_cnt_m) return st;

    auto cw2l = make_lut("log_max_cw2");
    if (!cw2l.ok()) return cw2l.status();
    auto cw3l = make_lut("log_max_cw3");
    if (!cw3l.ok()) return cw3l.status();
    t->cw2_lut_ = std::move(*cw2l);
    t->cw3_lut_ = std::move(*cw3l);

    if (auto s = t->cw1_off_.Init(cw1_m, 0); !s.ok()) return s;
    if (auto s = t->cw2_id_.Init(cw2_id_m); !s.ok()) return s;
    if (auto s = t->cw2_cnt_.Init(cw2_cnt_m, t->cw2_lut_.size()); !s.ok()) return s;
    if (auto s = t->cw2_child_.Init(cw2_ch_m, 0); !s.ok()) return s;
    if (auto s = t->cw3_base_.Init(cw3_base_m, 0); !s.ok()) return s;
    if (auto s = t->cw3_id_.Init(cw3_id_m); !s.ok()) return s;
    if (auto s = t->cw3_cnt_.Init(cw3_cnt_m, t->cw3_lut_.size()); !s.ok()) return s;

    const int64_t explicit_total = opt_i64("cword_total", 0);
    if (explicit_total > 0) {
      t->cwn_total_ = explicit_total;
    } else {
      int64_t ct = 0;
      for (int32_t i = 0; i < t->cwn1_.n(); ++i) {
        if ((i & 4095) == 0 && IsCanceled(cancel)) {
          return absl::CancelledError("JasmineTables::Open canceled");
        }
        if (i != t->bos_) ct += static_cast<int64_t>(t->cwn1_.Get(i));
      }
      t->cwn_total_ = ct;
    }
  }

  // 5. chr (optional: chars.bin).
  if (IsCanceled(cancel)) {
    return absl::CancelledError("JasmineTables::Open canceled");
  }
  t->bmp_char_id_.assign(65536, -1);
  if (FileExists(JoinPath(dir, "chars.bin"))) {
    t->has_chr_ = true;
    auto ch_or = ReadUInt32File(JoinPath(dir, "chars.bin"));
    if (!ch_or.ok()) return ch_or.status();
    t->char_count_m_ = static_cast<int32_t>(ch_or->size());
    if (t->char_count_m_ >= 65535) {
      return absl::InvalidArgumentError(absl::StrCat(
          "chars=", t->char_count_m_, " exceeds 16-bit sentinel budget"));
    }
    for (int32_t i = 0; i < t->char_count_m_; ++i) {
      const uint32_t cp = (*ch_or)[i];
      if (cp <= 65535u) {
        t->bmp_char_id_[cp] = i;
      } else {
        t->non_bmp_char_id_[cp] = i;
      }
    }
    auto c1_or = ReadUInt64File(JoinPath(dir, "c1.cnt"));
    if (!c1_or.ok()) return c1_or.status();
    if (c1_or->size() < static_cast<size_t>(t->char_count_m_)) {
      return absl::InvalidArgumentError("c1.cnt smaller than chars.bin");
    }
    t->c1_count_ = std::move(*c1_or);

    const MappedFile* c1_ch_m = open_map("c1.child.ef", false);
    if (!c1_ch_m) return st;
    const MappedFile* c2_id_m = open_map("c2.id.pef", false);
    if (!c2_id_m) return st;
    const MappedFile* c2_cnt_m = open_map("c2.cnt", false);
    if (!c2_cnt_m) return st;
    const MappedFile* c2_ch_m = open_map("c2.child.ef", false);
    if (!c2_ch_m) return st;
    const MappedFile* c3_base_m = open_map("c3.base.ef", false);
    if (!c3_base_m) return st;
    const MappedFile* c3_id_m = open_map("c3.id.pef", false);
    if (!c3_id_m) return st;
    const MappedFile* c3_cnt_m = open_map("c3.cnt", false);
    if (!c3_cnt_m) return st;
    const MappedFile* c3_ch_m = open_map("c3.child.ef", false);
    if (!c3_ch_m) return st;
    const MappedFile* c4_base_m = open_map("c4.base.ef", true);
    if (!c4_base_m) return st;
    const MappedFile* c4_id_m = open_map("c4.id.pef", true);
    if (!c4_id_m) return st;
    const MappedFile* c4_cnt_m = open_map("c4.cnt", true);
    if (!c4_cnt_m) return st;

    auto cl = make_lut("log_max_char");
    if (!cl.ok()) return cl.status();
    t->char_lut_ = std::move(*cl);

    if (auto s = t->c1_child_.Init(c1_ch_m, 0); !s.ok()) return s;
    if (auto s = t->c2_id_.Init(c2_id_m); !s.ok()) return s;
    if (auto s = t->c2_cnt_.Init(c2_cnt_m, t->char_lut_.size()); !s.ok()) return s;
    if (auto s = t->c2_child_.Init(c2_ch_m, 0); !s.ok()) return s;
    if (auto s = t->c3_base_.Init(c3_base_m, 0); !s.ok()) return s;
    if (auto s = t->c3_id_.Init(c3_id_m); !s.ok()) return s;
    if (auto s = t->c3_cnt_.Init(c3_cnt_m, t->char_lut_.size()); !s.ok()) return s;
    if (auto s = t->c3_child_.Init(c3_ch_m, 0); !s.ok()) return s;
    if (auto s = t->c4_base_.Init(c4_base_m, 0); !s.ok()) return s;
    if (auto s = t->c4_id_.Init(c4_id_m); !s.ok()) return s;
    if (auto s = t->c4_cnt_.Init(c4_cnt_m, t->char_lut_.size()); !s.ok()) return s;
  }

  // 6. Word2Vec (symmetric single-table w2v_which=sym; svdp5_nf4 / nf4 / int8).
  if (IsCanceled(cancel)) {
    return absl::CancelledError("JasmineTables::Open canceled");
  }
  const std::string w2v_mode = opt_str("w2v_mode", "none");
  const std::string w2v_which = opt_str("w2v_which", "none");
  if (w2v_which == "sym" && w2v_mode != "none" && t->dim_ > 0 && t->vecs_ > 0) {
    const std::string scale_path = JoinPath(dir, "vec_in.scale");
    if (!FileExists(scale_path)) {
      return absl::NotFoundError(
          absl::StrCat("w2v_which=sym requires vec_in.scale in ", dir));
    }
    VecStore vs;
    vs.dim = t->dim_;
    uint64_t row_bytes = 0;
    if (w2v_mode == "int8") {
      vs.mode = VecStore::Mode::kInt8;
      row_bytes = static_cast<uint64_t>(t->dim_);
      vs.data = open_map("vec_in.i8", true);
      if (!vs.data) return st;
    } else if (w2v_mode == "nf4") {
      if (t->dim_ % 2 != 0) {
        return absl::InvalidArgumentError(
            absl::StrCat("nf4 requires even dim, got ", t->dim_));
      }
      vs.mode = VecStore::Mode::kNf4;
      row_bytes = static_cast<uint64_t>(t->dim_ / 2);
      vs.data = open_map("vec_in.nf4", true);
      if (!vs.data) return st;
    } else if (w2v_mode == "svdp5_nf4") {
      if (t->dim_ % 2 != 0) {
        return absl::InvalidArgumentError(
            absl::StrCat("svdp5_nf4 requires even dim, got ", t->dim_));
      }
      vs.mode = VecStore::Mode::kSvdp5Nf4;
      row_bytes = static_cast<uint64_t>(t->dim_ / 2);
      vs.data = open_map("vec_in.nf4", true);
      if (!vs.data) return st;
      auto w_or =
          LoadAndValidateSymWeight(JoinPath(dir, "vec_sym.weight"), t->dim_);
      if (!w_or.ok()) return w_or.status();
      vs.sym_weight = std::move(*w_or);
    } else {
      return absl::InvalidArgumentError(
          absl::StrCat("unsupported Pack v2 w2v_mode=", w2v_mode));
    }
    vs.scale = open_map("vec_in.scale", true);
    if (!vs.scale) return st;
    const uint64_t need_scale_bytes = static_cast<uint64_t>(t->vecs_) * 4ULL;
    if (vs.scale->size() < need_scale_bytes) {
      return absl::InvalidArgumentError(
          absl::StrCat("vec_in.scale size ", vs.scale->size(),
                       " smaller than expected ", need_scale_bytes));
    }
    if (row_bytes == 0 ||
        static_cast<uint64_t>(t->vecs_) > vs.data->size() / row_bytes) {
      return absl::InvalidArgumentError(
          absl::StrCat("w2v data file smaller than vecs * row_bytes"));
    }

    auto sign_or =
        LoadAndValidateSymSign(JoinPath(dir, "vec_sym.sign"), t->dim_);
    if (!sign_or.ok()) return sign_or.status();
    t->vec_in_ = std::move(vs);
    t->vec_sym_sign_ = std::move(*sign_or);
  } else if (w2v_which == "sym") {
    return absl::InvalidArgumentError(absl::StrCat(
        "w2v_which=sym specified in ", dir,
        "/meta.txt but vecs/dim/mode invalid"));
  }

  t->has_vec_in_ = t->vec_in_.has_value();
  t->has_vec_sym_ = t->has_vec_in_ && !t->vec_sym_sign_.empty();
  t->has_vec_out_ = t->has_vec_sym_;

  t->uni_total_ = static_cast<double>(t->uni_.total_sum());
  t->tokens_ = t->uni_.total_sum() + t->n_;
  return t;
}

// ---- Lookups ----

int32_t JasmineTables::VocabIdCached(absl::string_view normed,
                                     bool cache_miss) const {
  if (!cache_enabled_.load(std::memory_order_relaxed)) {
    return vocab_.LookupUtf8(normed);
  }
  TableCache& tc = GetCache();
  const size_t slot = HashStringView(normed) & TableCache::kVocabMask;
  if (tc.vocab_valid[slot] && tc.vocab_keys[slot] == normed) {
    return tc.vocab_vals[slot];
  }
  const int32_t v = vocab_.LookupUtf8(normed);
  if (v >= 0 || cache_miss) {
    tc.vocab_keys[slot].assign(normed.data(), normed.size());
    tc.vocab_valid[slot] = 1;
    tc.vocab_vals[slot] = v;
  }
  return v;
}

int32_t JasmineTables::Id(absl::string_view word) const {
  if (!NeedsNumClass(word)) {
    return VocabIdCached(word, /*cache_miss=*/true);
  }
  std::string nc = NumClass(word);
  return VocabIdCached(nc, /*cache_miss=*/true);
}

int32_t JasmineTables::CwnId(absl::string_view norm_w) const {
  if (norm_w == kCwnBosTok) return bos_;
  if (norm_w == kCwnEosTok) return eos_;
  return VocabIdCached(norm_w, /*cache_miss=*/true);
}

int32_t JasmineTables::RawVocabId(absl::string_view word) const {
  return VocabIdCached(word, /*cache_miss=*/true);
}

int64_t JasmineTables::Uni(int32_t id) const {
  if (id < 0 || id >= v_) return 0;
  return uni_.Get(id);
}

int64_t JasmineTables::Df(int32_t id) const {
  if (id < 0 || id >= v_) return 0;
  if (!cache_enabled_.load(std::memory_order_relaxed)) {
    return uni_.Get(id) - static_cast<int64_t>(df_delta_.Get(id));
  }
  TableCache& tc = GetCache();
  const size_t slot = static_cast<size_t>(id) & TableCache::kU1Mask;
  if (tc.df_keys[slot] == id) return tc.df_vals[slot];
  const int64_t v = uni_.Get(id) - static_cast<int64_t>(df_delta_.Get(id));
  tc.df_keys[slot] = id;
  tc.df_vals[slot] = v;
  return v;
}

// ---- wng ----

uint32_t JasmineTables::LookupW2Slot(TableCache& tc, int32_t a,
                                     int32_t b) const {
  const uint64_t key =
      (static_cast<uint64_t>(a) << 21) | static_cast<uint64_t>(b);
  const uint32_t slot = Mix64(key) & static_cast<uint32_t>(TableCache::kNgMask);
  if (tc.w2_keys[slot] == key) return slot;
  uint64_t lo = 0;
  uint64_t hi = 0;
  w1_off_.GetPair(static_cast<uint64_t>(a), &lo, &hi);
  const int64_t pos =
      (lo < hi) ? w2_id_.Find(lo, hi,
                              static_cast<uint64_t>(a) *
                                      static_cast<uint64_t>(v_ + 2) +
                                  static_cast<uint64_t>(b))
                : -1;
  const int64_t rank = (pos >= 0) ? (pos - static_cast<int64_t>(lo)) : -1;
  const int64_t cnt =
      (pos >= 0) ? w2_lut_[w2_cnt_.Get(static_cast<uint64_t>(pos))] : 0;
  tc.w2_keys[slot] = key;
  tc.w2_pos[slot] = pos;
  tc.w2_rank[slot] = rank;
  tc.w2_cnt[slot] = cnt;
  return slot;
}

int64_t JasmineTables::Bigram(int32_t a, int32_t b) const {
  const int32_t bound = v_ + 2;
  if (!has_wng_ || a < 0 || b < 0 || a >= bound || b >= bound) return 0;
  if (a == bos_ && b == bos_) return n_;
  if (cache_enabled_.load(std::memory_order_relaxed)) {
    TableCache& tc = GetCache();
    return tc.w2_cnt[LookupW2Slot(tc, a, b)];
  }
  uint64_t lo = 0;
  uint64_t hi = 0;
  w1_off_.GetPair(static_cast<uint64_t>(a), &lo, &hi);
  if (lo >= hi) return 0;
  const int64_t pos =
      w2_id_.Find(lo, hi,
                  static_cast<uint64_t>(a) * static_cast<uint64_t>(bound) +
                      static_cast<uint64_t>(b));
  return (pos < 0) ? 0 : w2_lut_[w2_cnt_.Get(static_cast<uint64_t>(pos))];
}

int64_t JasmineTables::Trigram(int32_t a, int32_t b, int32_t c) const {
  const int32_t bound = v_ + 2;
  if (!has_wng_ || a < 0 || b < 0 || c < 0 || a >= bound || b >= bound ||
      c >= bound) {
    return 0;
  }
  if (a == bos_ && b == bos_ && c == bos_) return n_;
  if (cache_enabled_.load(std::memory_order_relaxed)) {
    TableCache& tc = GetCache();
    const uint64_t tri_key = (static_cast<uint64_t>(a) << 42) |
                             (static_cast<uint64_t>(b) << 21) |
                             static_cast<uint64_t>(c);
    const uint32_t s_tri =
        Mix64(tri_key) & static_cast<uint32_t>(TableCache::kNgMask);
    if (tc.w3_keys[s_tri] == tri_key) return tc.w3_cnt[s_tri];
    const int64_t ab_pos = tc.w2_pos[LookupW2Slot(tc, a, b)];
    int64_t cnt = 0;
    if (ab_pos >= 0) {
      const int64_t bc_rank = tc.w2_rank[LookupW2Slot(tc, b, c)];
      if (bc_rank >= 0) {
        uint64_t lo = 0;
        uint64_t hi = 0;
        w2_child_.GetPair(static_cast<uint64_t>(ab_pos), &lo, &hi);
        if (lo < hi) {
          const int64_t q =
              w3_id_.Find(lo, hi,
                          w3_base_.Get(static_cast<uint64_t>(ab_pos)) +
                              static_cast<uint64_t>(bc_rank));
          if (q >= 0) cnt = w3_lut_[w3_cnt_.Get(static_cast<uint64_t>(q))];
        }
      }
    }
    tc.w3_keys[s_tri] = tri_key;
    tc.w3_cnt[s_tri] = cnt;
    return cnt;
  }

  uint64_t a_lo = 0, a_hi = 0;
  w1_off_.GetPair(static_cast<uint64_t>(a), &a_lo, &a_hi);
  if (a_lo >= a_hi) return 0;
  const int64_t ab_pos =
      w2_id_.Find(a_lo, a_hi,
                  static_cast<uint64_t>(a) * static_cast<uint64_t>(bound) +
                      static_cast<uint64_t>(b));
  if (ab_pos < 0) return 0;
  uint64_t lo = 0, hi = 0;
  w2_child_.GetPair(static_cast<uint64_t>(ab_pos), &lo, &hi);
  if (lo >= hi) return 0;
  uint64_t b_lo = 0, b_hi = 0;
  w1_off_.GetPair(static_cast<uint64_t>(b), &b_lo, &b_hi);
  if (b_lo >= b_hi) return 0;
  const int64_t bc_pos =
      w2_id_.Find(b_lo, b_hi,
                  static_cast<uint64_t>(b) * static_cast<uint64_t>(bound) +
                      static_cast<uint64_t>(c));
  if (bc_pos < 0) return 0;
  const uint64_t bc_rank = static_cast<uint64_t>(bc_pos) - b_lo;
  const int64_t q =
      w3_id_.Find(lo, hi, w3_base_.Get(static_cast<uint64_t>(ab_pos)) + bc_rank);
  return (q < 0) ? 0 : w3_lut_[w3_cnt_.Get(static_cast<uint64_t>(q))];
}

void JasmineTables::WordTriAndBiCounts(int32_t a, int32_t b, int32_t c,
                                       int64_t out[3]) const {
  out[0] = 0;
  out[1] = 0;
  out[2] = 0;
  if (!has_wng_) return;
  const int32_t bound = v_ + 2;
  if (cache_enabled_.load(std::memory_order_relaxed)) {
    TableCache& tc = GetCache();
    int64_t ab_pos = -1;
    if (a >= 0 && a < bound && b >= 0 && b < bound) {
      const uint32_t s_ab = LookupW2Slot(tc, a, b);
      ab_pos = tc.w2_pos[s_ab];
      out[1] = (a == bos_ && b == bos_) ? n_ : tc.w2_cnt[s_ab];
    }
    int64_t bc_rank = -1;
    if (b >= 0 && b < bound && c >= 0 && c < bound) {
      const uint32_t s_bc = LookupW2Slot(tc, b, c);
      bc_rank = tc.w2_rank[s_bc];
      out[2] = (b == bos_ && c == bos_) ? n_ : tc.w2_cnt[s_bc];
    }
    if (a == bos_ && b == bos_ && c == bos_) {
      out[0] = n_;
    } else if (ab_pos >= 0 && bc_rank >= 0) {
      const uint64_t tri_key = (static_cast<uint64_t>(a) << 42) |
                               (static_cast<uint64_t>(b) << 21) |
                               static_cast<uint64_t>(c);
      const uint32_t s_tri =
          Mix64(tri_key) & static_cast<uint32_t>(TableCache::kNgMask);
      if (tc.w3_keys[s_tri] == tri_key) {
        out[0] = tc.w3_cnt[s_tri];
      } else {
        int64_t cnt = 0;
        uint64_t lo = 0, hi = 0;
        w2_child_.GetPair(static_cast<uint64_t>(ab_pos), &lo, &hi);
        if (lo < hi) {
          const int64_t q =
              w3_id_.Find(lo, hi,
                          w3_base_.Get(static_cast<uint64_t>(ab_pos)) +
                              static_cast<uint64_t>(bc_rank));
          if (q >= 0) cnt = w3_lut_[w3_cnt_.Get(static_cast<uint64_t>(q))];
        }
        tc.w3_keys[s_tri] = tri_key;
        tc.w3_cnt[s_tri] = cnt;
        out[0] = cnt;
      }
    }
    return;
  }

  int64_t ab_pos = -1;
  if (a >= 0 && a < bound && b >= 0 && b < bound) {
    uint64_t lo = 0, hi = 0;
    w1_off_.GetPair(static_cast<uint64_t>(a), &lo, &hi);
    if (lo < hi) {
      ab_pos =
          w2_id_.Find(lo, hi,
                      static_cast<uint64_t>(a) * static_cast<uint64_t>(bound) +
                          static_cast<uint64_t>(b));
    }
    out[1] = (a == bos_ && b == bos_)
                 ? n_
                 : ((ab_pos >= 0)
                        ? w2_lut_[w2_cnt_.Get(static_cast<uint64_t>(ab_pos))]
                        : 0);
  }
  int64_t bc_rank = -1;
  if (b >= 0 && b < bound && c >= 0 && c < bound) {
    uint64_t lo = 0, hi = 0;
    w1_off_.GetPair(static_cast<uint64_t>(b), &lo, &hi);
    int64_t bc_pos = -1;
    if (lo < hi) {
      bc_pos =
          w2_id_.Find(lo, hi,
                      static_cast<uint64_t>(b) * static_cast<uint64_t>(bound) +
                          static_cast<uint64_t>(c));
      if (bc_pos >= 0) bc_rank = bc_pos - static_cast<int64_t>(lo);
    }
    out[2] = (b == bos_ && c == bos_)
                 ? n_
                 : ((bc_pos >= 0)
                        ? w2_lut_[w2_cnt_.Get(static_cast<uint64_t>(bc_pos))]
                        : 0);
  }
  if (a == bos_ && b == bos_ && c == bos_) {
    out[0] = n_;
  } else if (ab_pos >= 0 && bc_rank >= 0) {
    uint64_t lo = 0, hi = 0;
    w2_child_.GetPair(static_cast<uint64_t>(ab_pos), &lo, &hi);
    if (lo < hi) {
      const int64_t q = w3_id_.Find(
          lo, hi,
          w3_base_.Get(static_cast<uint64_t>(ab_pos)) +
              static_cast<uint64_t>(bc_rank));
      if (q >= 0) out[0] = w3_lut_[w3_cnt_.Get(static_cast<uint64_t>(q))];
    }
  }
}

// ---- cwn ----

int64_t JasmineTables::Cwn1Count(int32_t id) const {
  if (!has_cwn_ || id < 0) return 0;
  if (id == bos_) return n_;
  if (id >= cwn1_.n()) return 0;
  if (!cache_enabled_.load(std::memory_order_relaxed)) {
    return static_cast<int64_t>(cwn1_.Get(id));
  }
  TableCache& tc = GetCache();
  const size_t slot = static_cast<size_t>(id) & TableCache::kU1Mask;
  if (tc.cwn1_keys[slot] == id) return tc.cwn1_vals[slot];
  const int64_t v = static_cast<int64_t>(cwn1_.Get(id));
  tc.cwn1_keys[slot] = id;
  tc.cwn1_vals[slot] = v;
  return v;
}

uint32_t JasmineTables::LookupCw2Slot(TableCache& tc, int32_t a,
                                      int32_t b) const {
  const uint64_t key =
      (static_cast<uint64_t>(a) << 21) | static_cast<uint64_t>(b);
  const uint32_t slot = Mix64(key) & static_cast<uint32_t>(TableCache::kNgMask);
  if (tc.cw2_keys[slot] == key) return slot;
  uint64_t lo = 0, hi = 0;
  cw1_off_.GetPair(static_cast<uint64_t>(a), &lo, &hi);
  const int64_t pos =
      (lo < hi) ? cw2_id_.Find(lo, hi,
                               static_cast<uint64_t>(a) *
                                       static_cast<uint64_t>(v_ + 2) +
                                   static_cast<uint64_t>(b))
                : -1;
  const int64_t rank = (pos >= 0) ? (pos - static_cast<int64_t>(lo)) : -1;
  const int64_t cnt =
      (pos >= 0) ? cw2_lut_[cw2_cnt_.Get(static_cast<uint64_t>(pos))] : 0;
  tc.cw2_keys[slot] = key;
  tc.cw2_pos[slot] = pos;
  tc.cw2_rank[slot] = rank;
  tc.cw2_cnt[slot] = cnt;
  return slot;
}

int64_t JasmineTables::Cwn2Count(int32_t a, int32_t b) const {
  const int32_t bound = v_ + 2;
  if (!has_cwn_ || a < 0 || b < 0 || a >= bound || b >= bound) return 0;
  if (a == bos_ && b == bos_) return n_;
  if (cache_enabled_.load(std::memory_order_relaxed)) {
    TableCache& tc = GetCache();
    return tc.cw2_cnt[LookupCw2Slot(tc, a, b)];
  }
  uint64_t lo = 0, hi = 0;
  cw1_off_.GetPair(static_cast<uint64_t>(a), &lo, &hi);
  if (lo >= hi) return 0;
  const int64_t pos =
      cw2_id_.Find(lo, hi,
                   static_cast<uint64_t>(a) * static_cast<uint64_t>(bound) +
                       static_cast<uint64_t>(b));
  return (pos < 0) ? 0 : cw2_lut_[cw2_cnt_.Get(static_cast<uint64_t>(pos))];
}

int64_t JasmineTables::Cwn3Count(int32_t a, int32_t b, int32_t c) const {
  const int32_t bound = v_ + 2;
  if (!has_cwn_ || a < 0 || b < 0 || c < 0 || a >= bound || b >= bound ||
      c >= bound) {
    return 0;
  }
  if (a == bos_ && b == bos_ && c == bos_) return n_;
  if (cache_enabled_.load(std::memory_order_relaxed)) {
    TableCache& tc = GetCache();
    const uint64_t tri_key = (static_cast<uint64_t>(a) << 42) |
                             (static_cast<uint64_t>(b) << 21) |
                             static_cast<uint64_t>(c);
    const uint32_t s_tri =
        Mix64(tri_key) & static_cast<uint32_t>(TableCache::kNgMask);
    if (tc.cw3_keys[s_tri] == tri_key) return tc.cw3_cnt[s_tri];
    const int64_t ab_pos = tc.cw2_pos[LookupCw2Slot(tc, a, b)];
    int64_t cnt = 0;
    if (ab_pos >= 0) {
      const int64_t bc_rank = tc.cw2_rank[LookupCw2Slot(tc, b, c)];
      if (bc_rank >= 0) {
        uint64_t lo = 0, hi = 0;
        cw2_child_.GetPair(static_cast<uint64_t>(ab_pos), &lo, &hi);
        if (lo < hi) {
          const int64_t q =
              cw3_id_.Find(lo, hi,
                           cw3_base_.Get(static_cast<uint64_t>(ab_pos)) +
                               static_cast<uint64_t>(bc_rank));
          if (q >= 0) cnt = cw3_lut_[cw3_cnt_.Get(static_cast<uint64_t>(q))];
        }
      }
    }
    tc.cw3_keys[s_tri] = tri_key;
    tc.cw3_cnt[s_tri] = cnt;
    return cnt;
  }

  uint64_t a_lo = 0, a_hi = 0;
  cw1_off_.GetPair(static_cast<uint64_t>(a), &a_lo, &a_hi);
  if (a_lo >= a_hi) return 0;
  const int64_t ab_pos =
      cw2_id_.Find(a_lo, a_hi,
                   static_cast<uint64_t>(a) * static_cast<uint64_t>(bound) +
                       static_cast<uint64_t>(b));
  if (ab_pos < 0) return 0;
  uint64_t lo = 0, hi = 0;
  cw2_child_.GetPair(static_cast<uint64_t>(ab_pos), &lo, &hi);
  if (lo >= hi) return 0;
  uint64_t b_lo = 0, b_hi = 0;
  cw1_off_.GetPair(static_cast<uint64_t>(b), &b_lo, &b_hi);
  if (b_lo >= b_hi) return 0;
  const int64_t bc_pos =
      cw2_id_.Find(b_lo, b_hi,
                   static_cast<uint64_t>(b) * static_cast<uint64_t>(bound) +
                       static_cast<uint64_t>(c));
  if (bc_pos < 0) return 0;
  const uint64_t bc_rank = static_cast<uint64_t>(bc_pos) - b_lo;
  const int64_t q = cw3_id_.Find(
      lo, hi, cw3_base_.Get(static_cast<uint64_t>(ab_pos)) + bc_rank);
  return (q < 0) ? 0 : cw3_lut_[cw3_cnt_.Get(static_cast<uint64_t>(q))];
}

void JasmineTables::CwnTriAndBiCounts(int32_t a, int32_t b, int32_t c,
                                      int64_t out[3]) const {
  out[0] = 0;
  out[1] = 0;
  out[2] = 0;
  if (!has_cwn_) return;
  const int32_t bound = v_ + 2;
  if (cache_enabled_.load(std::memory_order_relaxed)) {
    TableCache& tc = GetCache();
    int64_t ab_pos = -1;
    if (a >= 0 && a < bound && b >= 0 && b < bound) {
      const uint32_t s_ab = LookupCw2Slot(tc, a, b);
      ab_pos = tc.cw2_pos[s_ab];
      out[1] = (a == bos_ && b == bos_) ? n_ : tc.cw2_cnt[s_ab];
    }
    int64_t bc_rank = -1;
    if (b >= 0 && b < bound && c >= 0 && c < bound) {
      const uint32_t s_bc = LookupCw2Slot(tc, b, c);
      bc_rank = tc.cw2_rank[s_bc];
      out[2] = (b == bos_ && c == bos_) ? n_ : tc.cw2_cnt[s_bc];
    }
    if (a == bos_ && b == bos_ && c == bos_) {
      out[0] = n_;
    } else if (ab_pos >= 0 && bc_rank >= 0) {
      const uint64_t tri_key = (static_cast<uint64_t>(a) << 42) |
                               (static_cast<uint64_t>(b) << 21) |
                               static_cast<uint64_t>(c);
      const uint32_t s_tri =
          Mix64(tri_key) & static_cast<uint32_t>(TableCache::kNgMask);
      if (tc.cw3_keys[s_tri] == tri_key) {
        out[0] = tc.cw3_cnt[s_tri];
      } else {
        int64_t cnt = 0;
        uint64_t lo = 0, hi = 0;
        cw2_child_.GetPair(static_cast<uint64_t>(ab_pos), &lo, &hi);
        if (lo < hi) {
          const int64_t q =
              cw3_id_.Find(lo, hi,
                           cw3_base_.Get(static_cast<uint64_t>(ab_pos)) +
                               static_cast<uint64_t>(bc_rank));
          if (q >= 0) cnt = cw3_lut_[cw3_cnt_.Get(static_cast<uint64_t>(q))];
        }
        tc.cw3_keys[s_tri] = tri_key;
        tc.cw3_cnt[s_tri] = cnt;
        out[0] = cnt;
      }
    }
    return;
  }

  int64_t ab_pos = -1;
  if (a >= 0 && a < bound && b >= 0 && b < bound) {
    uint64_t lo = 0, hi = 0;
    cw1_off_.GetPair(static_cast<uint64_t>(a), &lo, &hi);
    if (lo < hi) {
      ab_pos =
          cw2_id_.Find(lo, hi,
                       static_cast<uint64_t>(a) * static_cast<uint64_t>(bound) +
                           static_cast<uint64_t>(b));
    }
    out[1] = (a == bos_ && b == bos_)
                 ? n_
                 : ((ab_pos >= 0)
                        ? cw2_lut_[cw2_cnt_.Get(static_cast<uint64_t>(ab_pos))]
                        : 0);
  }
  int64_t bc_rank = -1;
  if (b >= 0 && b < bound && c >= 0 && c < bound) {
    uint64_t lo = 0, hi = 0;
    cw1_off_.GetPair(static_cast<uint64_t>(b), &lo, &hi);
    int64_t bc_pos = -1;
    if (lo < hi) {
      bc_pos =
          cw2_id_.Find(lo, hi,
                       static_cast<uint64_t>(b) * static_cast<uint64_t>(bound) +
                           static_cast<uint64_t>(c));
      if (bc_pos >= 0) bc_rank = bc_pos - static_cast<int64_t>(lo);
    }
    out[2] = (b == bos_ && c == bos_)
                 ? n_
                 : ((bc_pos >= 0)
                        ? cw2_lut_[cw2_cnt_.Get(static_cast<uint64_t>(bc_pos))]
                        : 0);
  }
  if (a == bos_ && b == bos_ && c == bos_) {
    out[0] = n_;
  } else if (ab_pos >= 0 && bc_rank >= 0) {
    uint64_t lo = 0, hi = 0;
    cw2_child_.GetPair(static_cast<uint64_t>(ab_pos), &lo, &hi);
    if (lo < hi) {
      const int64_t q = cw3_id_.Find(
          lo, hi,
          cw3_base_.Get(static_cast<uint64_t>(ab_pos)) +
              static_cast<uint64_t>(bc_rank));
      if (q >= 0) out[0] = cw3_lut_[cw3_cnt_.Get(static_cast<uint64_t>(q))];
    }
  }
}

// ---- chr ----

int32_t JasmineTables::CharId(uint32_t code_point) const {
  if (!has_chr_) return -1;
  if (code_point <= 65535u) return bmp_char_id_[code_point];
  auto it = non_bmp_char_id_.find(code_point);
  return (it == non_bmp_char_id_.end()) ? -1 : it->second;
}

uint32_t JasmineTables::LookupC2Slot(TableCache& tc, int32_t a,
                                     int32_t b) const {
  const uint64_t key =
      (static_cast<uint64_t>(a) << 16) | static_cast<uint64_t>(b);
  const uint32_t slot = Mix64(key) & static_cast<uint32_t>(TableCache::kC2Mask);
  if (tc.c2_keys[slot] == key) return slot;
  uint64_t lo = 0, hi = 0;
  c1_child_.GetPair(static_cast<uint64_t>(a), &lo, &hi);
  const int64_t pos =
      (lo < hi) ? c2_id_.Find(lo, hi,
                              static_cast<uint64_t>(a) *
                                      static_cast<uint64_t>(char_count_m_) +
                                  static_cast<uint64_t>(b))
                : -1;
  const int64_t rank = (pos >= 0) ? (pos - static_cast<int64_t>(lo)) : -1;
  const int64_t cnt =
      (pos >= 0) ? char_lut_[c2_cnt_.Get(static_cast<uint64_t>(pos))] : 0;
  tc.c2_keys[slot] = key;
  tc.c2_pos[slot] = pos;
  tc.c2_rank[slot] = rank;
  tc.c2_cnt[slot] = cnt;
  return slot;
}

uint32_t JasmineTables::LookupC3Slot(TableCache& tc, int32_t a, int32_t b,
                                     int32_t c) const {
  const uint64_t key = (static_cast<uint64_t>(a) << 32) |
                       (static_cast<uint64_t>(b) << 16) |
                       static_cast<uint64_t>(c);
  const uint32_t slot = Mix64(key) & static_cast<uint32_t>(TableCache::kNgMask);
  if (tc.c3_keys[slot] == key) return slot;
  const int64_t ab_pos = tc.c2_pos[LookupC2Slot(tc, a, b)];
  int64_t pos = -1;
  int64_t rank = -1;
  int64_t cnt = 0;
  if (ab_pos >= 0) {
    const int64_t bc_rank = tc.c2_rank[LookupC2Slot(tc, b, c)];
    if (bc_rank >= 0) {
      uint64_t lo = 0, hi = 0;
      c2_child_.GetPair(static_cast<uint64_t>(ab_pos), &lo, &hi);
      if (lo < hi) {
        pos = c3_id_.Find(lo, hi,
                          c3_base_.Get(static_cast<uint64_t>(ab_pos)) +
                              static_cast<uint64_t>(bc_rank));
        if (pos >= 0) {
          rank = pos - static_cast<int64_t>(lo);
          cnt = char_lut_[c3_cnt_.Get(static_cast<uint64_t>(pos))];
        }
      }
    }
  }
  tc.c3_keys[slot] = key;
  tc.c3_pos[slot] = pos;
  tc.c3_rank[slot] = rank;
  tc.c3_cnt[slot] = cnt;
  return slot;
}

int64_t JasmineTables::LookupC4Count(TableCache& tc, int32_t a, int32_t b,
                                     int32_t c, int32_t d) const {
  const uint64_t key = (static_cast<uint64_t>(a) << 48) |
                       (static_cast<uint64_t>(b) << 32) |
                       (static_cast<uint64_t>(c) << 16) |
                       static_cast<uint64_t>(d);
  const uint32_t slot = Mix64(key) & static_cast<uint32_t>(TableCache::kNgMask);
  if (tc.c4_keys[slot] == key) return tc.c4_cnt[slot];
  const int64_t abc_pos = tc.c3_pos[LookupC3Slot(tc, a, b, c)];
  int64_t cnt = 0;
  if (abc_pos >= 0) {
    const int64_t bcd_rank = tc.c3_rank[LookupC3Slot(tc, b, c, d)];
    if (bcd_rank >= 0) {
      uint64_t lo = 0, hi = 0;
      c3_child_.GetPair(static_cast<uint64_t>(abc_pos), &lo, &hi);
      if (lo < hi) {
        const int64_t p4 =
            c4_id_.Find(lo, hi,
                        c4_base_.Get(static_cast<uint64_t>(abc_pos)) +
                            static_cast<uint64_t>(bcd_rank));
        if (p4 >= 0) cnt = char_lut_[c4_cnt_.Get(static_cast<uint64_t>(p4))];
      }
    }
  }
  tc.c4_keys[slot] = key;
  tc.c4_cnt[slot] = cnt;
  return cnt;
}

int64_t JasmineTables::C2PosRaw(int32_t a, int32_t b) const {
  uint64_t lo = 0, hi = 0;
  c1_child_.GetPair(static_cast<uint64_t>(a), &lo, &hi);
  if (lo >= hi) return -1;
  return c2_id_.Find(
      lo, hi,
      static_cast<uint64_t>(a) * static_cast<uint64_t>(char_count_m_) +
          static_cast<uint64_t>(b));
}

int64_t JasmineTables::C2RankRaw(int32_t a, int32_t b) const {
  uint64_t lo = 0, hi = 0;
  c1_child_.GetPair(static_cast<uint64_t>(a), &lo, &hi);
  if (lo >= hi) return -1;
  const int64_t pos = c2_id_.Find(
      lo, hi,
      static_cast<uint64_t>(a) * static_cast<uint64_t>(char_count_m_) +
          static_cast<uint64_t>(b));
  return (pos < 0) ? -1 : (pos - static_cast<int64_t>(lo));
}

int64_t JasmineTables::C3PosRaw(int32_t a, int32_t b, int32_t c) const {
  const int64_t p2 = C2PosRaw(a, b);
  if (p2 < 0) return -1;
  uint64_t lo = 0, hi = 0;
  c2_child_.GetPair(static_cast<uint64_t>(p2), &lo, &hi);
  if (lo >= hi) return -1;
  const int64_t bc_rank = C2RankRaw(b, c);
  if (bc_rank < 0) return -1;
  return c3_id_.Find(lo, hi,
                     c3_base_.Get(static_cast<uint64_t>(p2)) +
                         static_cast<uint64_t>(bc_rank));
}

int64_t JasmineTables::C3RankRaw(int32_t a, int32_t b, int32_t c) const {
  const int64_t p2 = C2PosRaw(a, b);
  if (p2 < 0) return -1;
  uint64_t lo = 0, hi = 0;
  c2_child_.GetPair(static_cast<uint64_t>(p2), &lo, &hi);
  if (lo >= hi) return -1;
  const int64_t bc_rank = C2RankRaw(b, c);
  if (bc_rank < 0) return -1;
  const int64_t pos = c3_id_.Find(lo, hi,
                                  c3_base_.Get(static_cast<uint64_t>(p2)) +
                                      static_cast<uint64_t>(bc_rank));
  return (pos < 0) ? -1 : (pos - static_cast<int64_t>(lo));
}

int64_t JasmineTables::CharCount1(int32_t a) const {
  if (!has_chr_ || a < 0 || a >= char_count_m_) return 0;
  return static_cast<int64_t>(c1_count_[a]);
}

int64_t JasmineTables::CharCount2(int32_t a, int32_t b) const {
  if (!has_chr_ || a < 0 || a >= char_count_m_ || b < 0 || b >= char_count_m_) {
    return 0;
  }
  if (cache_enabled_.load(std::memory_order_relaxed)) {
    TableCache& tc = GetCache();
    return tc.c2_cnt[LookupC2Slot(tc, a, b)];
  }
  const int64_t p2 = C2PosRaw(a, b);
  return (p2 < 0) ? 0 : char_lut_[c2_cnt_.Get(static_cast<uint64_t>(p2))];
}

int64_t JasmineTables::CharCount3(int32_t a, int32_t b, int32_t c) const {
  if (!has_chr_ || a < 0 || a >= char_count_m_ || b < 0 || b >= char_count_m_ ||
      c < 0 || c >= char_count_m_) {
    return 0;
  }
  if (cache_enabled_.load(std::memory_order_relaxed)) {
    TableCache& tc = GetCache();
    return tc.c3_cnt[LookupC3Slot(tc, a, b, c)];
  }
  const int64_t p3 = C3PosRaw(a, b, c);
  return (p3 < 0) ? 0 : char_lut_[c3_cnt_.Get(static_cast<uint64_t>(p3))];
}

int64_t JasmineTables::CharCount4(int32_t a, int32_t b, int32_t c,
                                  int32_t d) const {
  if (!has_chr_ || a < 0 || a >= char_count_m_ || b < 0 || b >= char_count_m_ ||
      c < 0 || c >= char_count_m_ || d < 0 || d >= char_count_m_) {
    return 0;
  }
  if (cache_enabled_.load(std::memory_order_relaxed)) {
    return LookupC4Count(GetCache(), a, b, c, d);
  }
  const int64_t p3 = C3PosRaw(a, b, c);
  if (p3 < 0) return 0;
  uint64_t lo = 0, hi = 0;
  c3_child_.GetPair(static_cast<uint64_t>(p3), &lo, &hi);
  if (lo >= hi) return 0;
  const int64_t bcd_rank = C3RankRaw(b, c, d);
  if (bcd_rank < 0) return 0;
  const int64_t p4 = c4_id_.Find(lo, hi,
                                 c4_base_.Get(static_cast<uint64_t>(p3)) +
                                     static_cast<uint64_t>(bcd_rank));
  return (p4 < 0) ? 0 : char_lut_[c4_cnt_.Get(static_cast<uint64_t>(p4))];
}

int64_t JasmineTables::CharCount(absl::Span<const int32_t> ids, size_t from,
                                 size_t to) const {
  if (!has_chr_ || to <= from) return 0;
  const size_t len = to - from;
  switch (len) {
    case 1:
      return CharCount1(ids[from]);
    case 2:
      return CharCount2(ids[from], ids[from + 1]);
    case 3:
      return CharCount3(ids[from], ids[from + 1], ids[from + 2]);
    case 4:
      return CharCount4(ids[from], ids[from + 1], ids[from + 2], ids[from + 3]);
    default:
      return 0;
  }
}

// ---- Word2Vec ----

std::shared_ptr<const VecEntry> JasmineTables::GetVecEntry(int32_t id) const {
  if (!vec_in_.has_value() || id < 0 || id >= vecs_) return nullptr;
  if (!cache_enabled_.load(std::memory_order_relaxed)) {
    std::vector<float> raw;
    if (!vec_in_->RawVector(id, &raw)) return nullptr;
    return std::make_shared<VecEntry>(std::move(raw));
  }
  TableCache& tc = GetCache();
  const size_t slot = static_cast<size_t>(id) & TableCache::kVecMask;
  if (tc.vec_keys[slot] == id) return tc.vec_vals[slot];
  std::vector<float> raw;
  std::shared_ptr<const VecEntry> entry;
  if (vec_in_->RawVector(id, &raw)) {
    entry = std::make_shared<VecEntry>(std::move(raw));
  }
  tc.vec_keys[slot] = id;
  tc.vec_vals[slot] = entry;
  return entry;
}

bool JasmineTables::Vector(int32_t id, std::vector<float>* out) const {
  auto e = GetVecEntry(id);
  if (!e) return false;
  absl::Span<const float> u = e->in_unit();
  if (u.empty()) return false;
  out->assign(u.begin(), u.end());
  return true;
}

bool JasmineTables::VectorInRaw(int32_t id, std::vector<float>* out) const {
  auto e = GetVecEntry(id);
  if (!e) return false;
  absl::Span<const float> r = e->in_raw();
  out->assign(r.begin(), r.end());
  return true;
}

bool JasmineTables::VectorOut(int32_t id, std::vector<float>* out) const {
  if (!has_vec_sym_) return false;
  auto e = GetVecEntry(id);
  if (!e) return false;
  absl::Span<const float> u = e->out_unit(vec_sym_sign_);
  if (u.empty()) return false;
  out->assign(u.begin(), u.end());
  return true;
}

bool JasmineTables::VectorOutRaw(int32_t id, std::vector<float>* out) const {
  if (!has_vec_sym_) return false;
  auto e = GetVecEntry(id);
  if (!e) return false;
  absl::Span<const float> r = e->out_raw(vec_sym_sign_);
  out->assign(r.begin(), r.end());
  return true;
}

// ---- Left-context segmentation cost ----

double JasmineTables::SegCostOrNaN(absl::string_view word) const {
  if (word == "<X>") return std::numeric_limits<double>::quiet_NaN();
  // Do not pollute vocab cache with long OOV substrings.
  const bool cache_miss = (CodePointCount(word) <= 3);
  const int32_t i = VocabIdCached(word, cache_miss);
  if (i < 0) return std::numeric_limits<double>::quiet_NaN();
  const int64_t u = Uni(i);
  if (u <= 0) return std::numeric_limits<double>::quiet_NaN();
  return -std::log(static_cast<double>(u) / uni_total_);
}

std::optional<double> JasmineTables::SegCost(absl::string_view word) const {
  const double c = SegCostOrNaN(word);
  if (std::isnan(c)) return std::nullopt;
  return c;
}

double JasmineTables::UnkSegCost() const {
  return -std::log(0.1 / uni_total_);
}

}  // namespace mozc::jasmine
