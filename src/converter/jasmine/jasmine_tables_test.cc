#include "converter/jasmine/jasmine_tables.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "absl/cleanup/cleanup.h"
#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "base/thread.h"
#include "converter/jasmine/jasmine_engine.h"
#include "converter/jasmine/jasmine_reranker.h"
#include "converter/jasmine/lightgbm_model.h"
#include "testing/gunit.h"
#include "testing/mozctest.h"

namespace mozc::jasmine {
namespace {

namespace fs = std::filesystem;

void WriteBytes(const fs::path& p, const void* data, size_t n) {
  std::ofstream ofs(p, std::ios::binary);
  ASSERT_TRUE(ofs.good()) << p.string();
  if (n > 0) ofs.write(reinterpret_cast<const char*>(data), n);
}

void WriteText(const fs::path& p, const std::string& s) {
  WriteBytes(p, s.data(), s.size());
}

void WriteFloats(const fs::path& p, const std::vector<float>& vals) {
  WriteBytes(p, vals.data(), vals.size() * 4);
}

template <typename T>
void AppendLE(std::vector<uint8_t>* buf, T v) {
  const size_t pos = buf->size();
  buf->resize(pos + sizeof(T));
  std::memcpy(buf->data() + pos, &v, sizeof(T));
}

// Encodes monotonic uint64 sequence to Pack v2 EF binary format.
std::vector<uint8_t> EncodeEF(const std::vector<uint64_t>& vals) {
  const uint64_t n = vals.size();
  const uint64_t u = (n > 0) ? (vals.back() + 1) : 1;
  uint32_t l = 0;
  if (n > 0 && u > n) {
    const uint64_t ratio = u / n;
    while ((uint64_t{1} << (l + 1)) <= ratio) ++l;
  }
  const uint64_t low_bits = n * l;
  std::vector<uint64_t> low_words((low_bits + 63) / 64 + 1, 0);
  const uint64_t low_mask = (l == 0) ? 0ULL : ((uint64_t{1} << l) - 1ULL);
  const uint64_t max_high = (n > 0) ? ((vals.back() >> l) + n + 1) : 1;
  std::vector<uint64_t> high_words((max_high + 63) / 64 + 1, 0);
  std::vector<uint32_t> sel;
  for (uint64_t i = 0; i < n; ++i) {
    const uint64_t v = vals[i];
    if (l > 0) {
      const uint64_t lv = v & low_mask;
      const uint64_t bp = i * l;
      const size_t w = static_cast<size_t>(bp >> 6);
      const uint32_t off = static_cast<uint32_t>(bp & 63);
      low_words[w] |= (lv << off);
      if (off + l > 64) low_words[w + 1] |= (lv >> (64 - off));
    }
    const uint64_t pos = (v >> l) + i;
    high_words[pos >> 6] |= (uint64_t{1} << (pos & 63));
    if ((i & 255) == 0) sel.push_back(static_cast<uint32_t>(pos));
  }

  std::vector<uint8_t> buf;
  AppendLE<uint64_t>(&buf, n);
  AppendLE<uint64_t>(&buf, u);
  AppendLE<uint32_t>(&buf, l);
  AppendLE<uint32_t>(&buf, static_cast<uint32_t>(sel.size()));
  AppendLE<uint32_t>(&buf, static_cast<uint32_t>(low_words.size()));
  AppendLE<uint32_t>(&buf, static_cast<uint32_t>(high_words.size()));
  for (uint32_t p : sel) AppendLE<uint32_t>(&buf, p);
  for (uint64_t w : low_words) AppendLE<uint64_t>(&buf, w);
  for (uint64_t w : high_words) AppendLE<uint64_t>(&buf, w);
  return buf;
}

// Encodes strictly increasing uint64 sequence to Pack v2 PEF binary format
// (exercising Full 0xFF, Bitmap 0xFE, and Local EF modes).
std::vector<uint8_t> EncodePEF(const std::vector<uint64_t>& vals) {
  const uint64_t n = vals.size();
  const uint32_t num_blocks = static_cast<uint32_t>((n + 127) / 128);
  std::vector<uint64_t> firsts(num_blocks, 0);
  std::vector<uint64_t> offs(num_blocks + 1, 0);
  std::vector<uint8_t> payload;

  for (uint32_t b = 0; b < num_blocks; ++b) {
    offs[b] = payload.size();
    const uint64_t s = static_cast<uint64_t>(b) * 128;
    const uint64_t e = std::min<uint64_t>(s + 128, n);
    const int k = static_cast<int>(e - s);
    const uint64_t first = vals[s];
    firsts[b] = first;
    if (k == 1) continue;
    const int m = k - 1;
    const uint64_t span = vals[e - 1] - first;
    const uint64_t S = span - static_cast<uint64_t>(m);
    if (S == 0) {
      payload.push_back(0xFF);
      continue;
    }
    uint32_t l = 0;
    if (S > static_cast<uint64_t>(m)) {
      const uint64_t ratio = S / static_cast<uint64_t>(m);
      while ((uint64_t{1} << (l + 1)) <= ratio) ++l;
      if (l > 56) l = 56;
    }
    const size_t ef_low_bytes = (static_cast<size_t>(m) * l + 7) / 8;
    const size_t ef_high_bits = static_cast<size_t>(m) + static_cast<size_t>(S >> l) + 1;
    const size_t ef_high_bytes = (ef_high_bits + 7) / 8;
    const size_t ef_total = ef_low_bytes + ef_high_bytes;
    const size_t bm_bytes = static_cast<size_t>((span + 7) / 8);

    if (span <= 2048 && bm_bytes < ef_total) {
      payload.push_back(0xFE);
      const size_t base = payload.size();
      payload.resize(base + bm_bytes, 0);
      for (int i = 1; i < k; ++i) {
        const uint64_t bit = vals[s + i] - first - 1;
        payload[base + static_cast<size_t>(bit >> 3)] |=
            static_cast<uint8_t>(1u << (bit & 7));
      }
      continue;
    }
    payload.push_back(static_cast<uint8_t>(l));
    const size_t low_start = payload.size();
    payload.resize(low_start + ef_low_bytes + ef_high_bytes, 0);
    const uint64_t low_mask = (l == 0) ? 0ULL : ((uint64_t{1} << l) - 1ULL);
    const size_t high_start = low_start + ef_low_bytes;
    for (int i = 0; i < m; ++i) {
      const uint64_t d = (vals[s + i + 1] - first) - static_cast<uint64_t>(i + 1);
      if (l > 0) {
        const uint64_t lv = d & low_mask;
        const size_t bp = static_cast<size_t>(i) * l;
        for (uint32_t bit = 0; bit < l; ++bit) {
          if ((lv >> bit) & 1ULL) {
            const size_t p = bp + bit;
            payload[low_start + (p >> 3)] |= static_cast<uint8_t>(1u << (p & 7));
          }
        }
      }
      const size_t hp = static_cast<size_t>(d >> l) + static_cast<size_t>(i);
      payload[high_start + (hp >> 3)] |= static_cast<uint8_t>(1u << (hp & 7));
    }
  }
  offs[num_blocks] = payload.size();

  auto fb = EncodeEF(firsts);
  auto ob = EncodeEF(offs);
  std::vector<uint8_t> buf;
  AppendLE<uint64_t>(&buf, n);
  AppendLE<uint32_t>(&buf, num_blocks);
  AppendLE<uint32_t>(&buf, 128);
  AppendLE<uint64_t>(&buf, fb.size());
  AppendLE<uint64_t>(&buf, ob.size());
  buf.insert(buf.end(), fb.begin(), fb.end());
  buf.insert(buf.end(), ob.begin(), ob.end());
  buf.insert(buf.end(), payload.begin(), payload.end());
  return buf;
}

// Encodes count codes using fixed-width canonical Huffman (simple valid table
// for synthetic unit tests).
std::vector<uint8_t> EncodeHuffFixed(const std::vector<uint16_t>& codes,
                                     uint32_t alpha, uint8_t bit_len) {
  std::vector<uint8_t> lens(alpha, 0);
  uint32_t used = 1u << bit_len;
  for (uint32_t s = 0; s < std::min(alpha, used); ++s) lens[s] = bit_len;

  const size_t num_blocks = (codes.size() + 63) / 64;
  std::vector<uint64_t> blk_off(num_blocks + 1, 0);
  std::vector<uint8_t> data;
  uint64_t acc = 0;
  int acc_bits = 0;
  uint64_t bit_pos = 0;
  for (size_t b = 0; b < num_blocks; ++b) {
    blk_off[b] = bit_pos;
    const size_t s = b * 64;
    const size_t e = std::min(s + 64, codes.size());
    for (size_t i = s; i < e; ++i) {
      acc = (acc << bit_len) | codes[i];
      acc_bits += bit_len;
      bit_pos += bit_len;
      while (acc_bits >= 8) {
        acc_bits -= 8;
        data.push_back(static_cast<uint8_t>((acc >> acc_bits) & 0xFF));
      }
    }
  }
  blk_off[num_blocks] = bit_pos;
  if (acc_bits > 0) {
    data.push_back(static_cast<uint8_t>((acc << (8 - acc_bits)) & 0xFF));
  }
  data.resize(data.size() + 8, 0);

  auto ob = EncodeEF(blk_off);
  std::vector<uint8_t> buf;
  AppendLE<uint64_t>(&buf, codes.size());
  AppendLE<uint32_t>(&buf, alpha);
  AppendLE<uint32_t>(&buf, bit_len);
  AppendLE<uint64_t>(&buf, ob.size());
  buf.insert(buf.end(), lens.begin(), lens.end());
  buf.insert(buf.end(), ob.begin(), ob.end());
  buf.insert(buf.end(), data.begin(), data.end());
  return buf;
}

void WriteVocabV2(const fs::path& file,
                  const std::vector<std::pair<std::u16string, int32_t>>& lex) {
  std::vector<uint16_t> lut;
  auto lut_idx = [&](uint16_t ch) -> uint8_t {
    for (size_t i = 0; i < lut.size(); ++i) {
      if (lut[i] == ch) return static_cast<uint8_t>(i);
    }
    lut.push_back(ch);
    return static_cast<uint8_t>(lut.size() - 1);
  };
  std::vector<uint8_t> data;
  for (size_t idx = 0; idx < lex.size(); ++idx) {
    const auto& cur = lex[idx].first;
    if (idx == 0) {
      data.push_back(static_cast<uint8_t>(cur.size()));
      for (char16_t ch : cur) data.push_back(lut_idx(static_cast<uint16_t>(ch)));
    } else {
      const auto& prev = lex[idx - 1].first;
      size_t lcp = 0;
      const size_t m = std::min(prev.size(), cur.size());
      while (lcp < m && prev[lcp] == cur[lcp]) ++lcp;
      data.push_back(static_cast<uint8_t>(lcp));
      data.push_back(static_cast<uint8_t>(cur.size() - lcp));
      for (size_t k = lcp; k < cur.size(); ++k) {
        data.push_back(lut_idx(static_cast<uint16_t>(cur[k])));
      }
    }
  }
  std::vector<uint8_t> perm((lex.size() * 21 + 7) / 8 + 8, 0);
  for (size_t idx = 0; idx < lex.size(); ++idx) {
    const uint64_t bp = idx * 21;
    const size_t byte_pos = static_cast<size_t>(bp >> 3);
    const uint32_t bit_off = static_cast<uint32_t>(bp & 7);
    const uint64_t shifted = static_cast<uint64_t>(lex[idx].second) << bit_off;
    for (int k = 0; k < 4; ++k) {
      perm[byte_pos + k] |= static_cast<uint8_t>((shifted >> (k * 8)) & 0xFF);
    }
  }

  std::vector<uint8_t> buf;
  AppendLE<uint32_t>(&buf, static_cast<uint32_t>(lex.size()));
  AppendLE<uint32_t>(&buf, static_cast<uint32_t>(lut.size()));
  AppendLE<uint32_t>(&buf, 1);
  AppendLE<uint32_t>(&buf, static_cast<uint32_t>(data.size()));
  AppendLE<uint32_t>(&buf, static_cast<uint32_t>(perm.size()));
  AppendLE<uint32_t>(&buf, 16);
  for (uint16_t ch : lut) AppendLE<uint16_t>(&buf, ch);
  AppendLE<uint32_t>(&buf, 0);
  AppendLE<uint32_t>(&buf, static_cast<uint32_t>(data.size()));
  buf.insert(buf.end(), data.begin(), data.end());
  buf.insert(buf.end(), perm.begin(), perm.end());
  WriteBytes(file, buf.data(), buf.size());
}

void WriteUniV2(const fs::path& file, const std::vector<uint64_t>& uni,
                int32_t vecs) {
  auto encode_seg = [](const std::vector<uint64_t>& seg) {
    struct SegOut {
      uint32_t runs = 0;
      std::vector<uint8_t> starts;
      std::vector<uint8_t> rvals;
    };
    SegOut out;
    if (seg.empty()) {
      out.starts = EncodeEF({});
      out.rvals = EncodeEF({});
      return out;
    }
    std::vector<uint64_t> starts;
    std::vector<uint64_t> vals;
    for (size_t i = 0; i < seg.size(); ++i) {
      if (i == 0 || seg[i] != seg[i - 1]) {
        starts.push_back(i);
        vals.push_back(seg[i]);
      }
    }
    starts.push_back(seg.size());
    std::vector<uint64_t> rev(vals.rbegin(), vals.rend());
    out.runs = static_cast<uint32_t>(vals.size());
    out.starts = EncodeEF(starts);
    out.rvals = EncodeEF(rev);
    return out;
  };
  std::vector<uint64_t> seg0(uni.begin(), uni.begin() + vecs);
  std::vector<uint64_t> seg1(uni.begin() + vecs, uni.end());
  auto s0 = encode_seg(seg0);
  auto s1 = encode_seg(seg1);

  std::vector<uint8_t> buf;
  AppendLE<uint32_t>(&buf, static_cast<uint32_t>(uni.size()));
  AppendLE<uint32_t>(&buf, static_cast<uint32_t>(vecs));
  AppendLE<uint32_t>(&buf, static_cast<uint32_t>(seg0.size()));
  AppendLE<uint32_t>(&buf, s0.runs);
  AppendLE<uint32_t>(&buf, static_cast<uint32_t>(s0.starts.size()));
  AppendLE<uint32_t>(&buf, static_cast<uint32_t>(s0.rvals.size()));
  AppendLE<uint32_t>(&buf, static_cast<uint32_t>(seg1.size()));
  AppendLE<uint32_t>(&buf, s1.runs);
  AppendLE<uint32_t>(&buf, static_cast<uint32_t>(s1.starts.size()));
  AppendLE<uint32_t>(&buf, static_cast<uint32_t>(s1.rvals.size()));
  buf.insert(buf.end(), s0.starts.begin(), s0.starts.end());
  buf.insert(buf.end(), s0.rvals.begin(), s0.rvals.end());
  buf.insert(buf.end(), s1.starts.begin(), s1.starts.end());
  buf.insert(buf.end(), s1.rvals.begin(), s1.rvals.end());
  WriteBytes(file, buf.data(), buf.size());
}

void WriteBlockSparseU64(const fs::path& file,
                         const std::vector<uint64_t>& vals) {
  const uint32_t n = static_cast<uint32_t>(vals.size());
  const uint32_t nb = (n + 63) / 64;
  std::vector<uint32_t> offs(nb + 1, 0);
  std::vector<uint8_t> data;
  for (uint32_t b = 0; b < nb; ++b) {
    offs[b] = static_cast<uint32_t>(data.size());
    const uint32_t s = b * 64;
    const uint32_t e = std::min(s + 64, n);
    uint64_t mask = 0;
    uint64_t max_v = 0;
    std::vector<uint64_t> nz;
    for (uint32_t i = s; i < e; ++i) {
      if (vals[i] != 0) {
        mask |= (uint64_t{1} << (i - s));
        nz.push_back(vals[i]);
        if (vals[i] > max_v) max_v = vals[i];
      }
    }
    if (nz.empty()) {
      data.push_back(0xFF);
      continue;
    }
    uint8_t bw = 1;
    while (bw < 64 && (uint64_t{1} << bw) <= max_v) ++bw;
    data.push_back(bw);
    AppendLE<uint64_t>(&data, mask);
    const size_t base = data.size();
    data.resize(base + (nz.size() * bw + 7) / 8, 0);
    for (size_t ri = 0; ri < nz.size(); ++ri) {
      const size_t bp = ri * bw;
      for (uint8_t k = 0; k < bw; ++k) {
        if ((nz[ri] >> k) & 1ULL) {
          const size_t p = bp + k;
          data[base + (p >> 3)] |= static_cast<uint8_t>(1u << (p & 7));
        }
      }
    }
  }
  offs[nb] = static_cast<uint32_t>(data.size());

  std::vector<uint8_t> buf;
  AppendLE<uint32_t>(&buf, n);
  AppendLE<uint32_t>(&buf, nb);
  AppendLE<uint32_t>(&buf, static_cast<uint32_t>(data.size()));
  AppendLE<uint32_t>(&buf, 64);
  for (uint32_t o : offs) AppendLE<uint32_t>(&buf, o);
  buf.insert(buf.end(), data.begin(), data.end());
  WriteBytes(file, buf.data(), buf.size());
}

void WriteMinimalPackV2(const fs::path& dir, int dim, int vecs,
                        const std::string& w2v_mode,
                        const std::string& w2v_which, int pack_version = 2) {
  fs::create_directories(dir);
  std::string meta =
      "pack_version=" + std::to_string(pack_version) + "\n"
      "V=2\nN=100\nvecs=" + std::to_string(vecs) + "\n"
      "char_total=0\ndim=" + std::to_string(dim) + "\n"
      "id_bits=21\nchar_bits=16\ncount_mode=log11\n"
      "w2v_mode=" + w2v_mode + "\nw2v_which=" + w2v_which + "\npair=0\n";
  WriteText(dir / "meta.txt", meta);
  WriteVocabV2(dir / "vocab.fc", {{u"あ", 0}, {u"い", 1}});
  WriteUniV2(dir / "uni.v2", {50, 30}, vecs);
  // df_delta = [40, 25] => df = [10, 5]
  WriteBlockSparseU64(dir / "df.v2", {40, 25});
}

TEST(JasmineEngineTest, BackgroundLoadIsPublishedAtCommandBoundary) {
  // The test target's discovery paths are relative to this isolated directory.
  const auto tmp = testing::MakeTempDirectoryOrDie();
  const fs::path original = fs::current_path();
  absl::Cleanup restore = [&] { fs::current_path(original); };
  fs::current_path(fs::u8path(tmp.path()));
  WriteMinimalPackV2(".", 0, 0, "none", "none");
  WriteText("model.txt",
            "tree\nversion=v4\nfeature_names=mozc.la_gap\n\n"
            "Tree=0\nnum_leaves=1\nleaf_value=0.0\nend of trees\n");

  JasmineEngine engine;
  engine.ConfigureForTesting(".", "model.txt");
  auto load = engine.PrepareBackgroundLoad();
  ASSERT_TRUE(load);
  EXPECT_FALSE(engine.PrepareBackgroundLoad());
  engine.ActivateIfPrepared();
  EXPECT_FALSE(engine.IsAvailable());

  Thread worker(std::move(load));
  worker.Join();
  EXPECT_FALSE(engine.IsAvailable());
  engine.ActivateIfPrepared();
  ASSERT_TRUE(engine.IsAvailable());
  EXPECT_EQ(engine.loaded_data_dir(), ".");
  EXPECT_FALSE(engine.PrepareBackgroundLoad());

  JasmineEngine synchronous;
  synchronous.ConfigureForTesting(".", "model.txt");
  ASSERT_TRUE(synchronous.IsAvailable());
  const std::vector<JasmineReranker::Word> words = {{0, 1, 1, "あ", 1, 1, 0}};
  auto connection = [](int32_t, int32_t) { return 0; };
  const auto path = engine.ConvertPath("", 1, words, connection);
  ASSERT_TRUE(path.has_value());
  EXPECT_EQ(path, synchronous.ConvertPath("", 1, words, connection));
}

TEST(JasmineEngineTest, BackgroundLoadCanBeCanceledBeforeExecution) {
  const auto tmp = testing::MakeTempDirectoryOrDie();
  const fs::path original = fs::current_path();
  absl::Cleanup restore = [&] { fs::current_path(original); };
  fs::current_path(fs::u8path(tmp.path()));
  WriteMinimalPackV2(".", 0, 0, "none", "none");
  WriteText("model.txt",
            "tree\nversion=v4\nfeature_names=mozc.la_gap\n\n"
            "Tree=0\nnum_leaves=1\nleaf_value=0.0\nend of trees\n");

  JasmineEngine engine;
  engine.ConfigureForTesting(".", "model.txt");
  auto load = engine.PrepareBackgroundLoad();
  ASSERT_TRUE(load);
  engine.CancelBackgroundLoad();

  Thread worker(std::move(load));
  worker.Join();
  engine.ActivateIfPrepared();
  EXPECT_FALSE(engine.IsAvailable());
  EXPECT_TRUE(engine.loaded_data_dir().empty());
  EXPECT_FALSE(engine.PrepareBackgroundLoad());
}

TEST(JasmineEngineTest, BackgroundLoadHandleCancelsAndJoinsOnDestruction) {
  const auto tmp = testing::MakeTempDirectoryOrDie();
  const fs::path original = fs::current_path();
  absl::Cleanup restore = [&] { fs::current_path(original); };
  fs::current_path(fs::u8path(tmp.path()));
  WriteMinimalPackV2(".", 0, 0, "none", "none");
  std::string model = "tree\nversion=v4\nfeature_names=mozc.la_gap\n\n";
  for (int i = 0; i < 1000; ++i) {
    model += "Tree=" + std::to_string(i) +
             "\nnum_leaves=1\nleaf_value=0.0\n";
  }
  model += "end of trees\n";
  WriteText("model.txt", model);

  JasmineEngine engine;
  engine.ConfigureForTesting(".", "model.txt");
  {
    JasmineEngine::BackgroundLoad loader = engine.StartBackgroundLoad();
    ASSERT_TRUE(loader.Joinable());
    // Leaving scope cancels and joins the worker without hanging.
  }
  engine.ActivateIfPrepared();
  EXPECT_FALSE(engine.IsAvailable());
  EXPECT_FALSE(engine.PrepareBackgroundLoad());
}

TEST(JasmineEngineTest, IgnoresDebugEnvironmentVariables) {
  const auto tmp = testing::MakeTempDirectoryOrDie();
  const fs::path dir = fs::u8path(tmp.path());
  WriteMinimalPackV2(dir, 0, 0, "none", "none");
  WriteText(dir / "model.txt",
            "tree\nversion=v4\nfeature_names=mozc.la_gap\n\n"
            "Tree=0\nnum_leaves=1\nleaf_value=0.0\nend of trees\n");

#ifdef _WIN32
  auto set_env = [](const char* k, const char* v) {
    _putenv_s(k, v != nullptr ? v : "");
  };
#else
  auto set_env = [](const char* k, const char* v) {
    if (v != nullptr) {
      setenv(k, v, 1);
    } else {
      unsetenv(k);
    }
  };
#endif
  const char* prev_dir_raw = std::getenv("JASMINE_DATA_DIR");
  const char* prev_model_raw = std::getenv("JASMINE_MODEL_PATH");
  std::string prev_dir = prev_dir_raw ? prev_dir_raw : "";
  std::string prev_model = prev_model_raw ? prev_model_raw : "";
  const bool had_prev_dir = prev_dir_raw != nullptr;
  const bool had_prev_model = prev_model_raw != nullptr;
  absl::Cleanup restore_env = [&] {
    set_env("JASMINE_DATA_DIR", had_prev_dir ? prev_dir.c_str() : nullptr);
    set_env("JASMINE_MODEL_PATH",
            had_prev_model ? prev_model.c_str() : nullptr);
  };

  set_env("JASMINE_DATA_DIR", tmp.path().c_str());
  set_env("JASMINE_MODEL_PATH", (dir / "model.txt").string().c_str());

  JasmineEngine engine;
  (void)engine.IsAvailable();
  EXPECT_NE(engine.loaded_data_dir(), tmp.path());
}

TEST(JasmineTablesTest, OpenAndModelParseRespectCancellation) {
  const auto tmp = testing::MakeTempDirectoryOrDie();
  const fs::path dir = fs::u8path(tmp.path());
  WriteMinimalPackV2(dir, 0, 0, "none", "none");
  const std::string model_text =
      "tree\nversion=v4\nfeature_names=mozc.la_gap\n\n"
      "Tree=0\nnum_leaves=1\nleaf_value=0.0\nend of trees\n";
  WriteText(dir / "model.txt", model_text);

  std::atomic<bool> cancel{true};
  auto t_or = JasmineTables::Open(tmp.path(), &cancel);
  EXPECT_TRUE(absl::IsCancelled(t_or.status())) << t_or.status();

  auto mf_or = LightGbmModel::LoadFromFile((dir / "model.txt").string(), &cancel);
  EXPECT_TRUE(absl::IsCancelled(mf_or.status())) << mf_or.status();

  auto mp_or = LightGbmModel::Parse(model_text, &cancel);
  EXPECT_TRUE(absl::IsCancelled(mp_or.status())) << mp_or.status();
}

TEST(JasmineTablesTest, NormalizationAndLogQLut) {
  EXPECT_EQ(NumClass("東京2026年１２月"), "東京0000年00月");
  EXPECT_EQ(NormWord("ＡＢｃ１２３"), "ABc000");
  EXPECT_EQ(CodePointCount("日本語A"), 4);
  EXPECT_EQ(FirstCodePoint("日本語"), 0x65E5u);
  EXPECT_EQ(LastCodePoint("日本語"), 0x8A9Eu);

  auto lut11 = BuildLogQLut(31, 2047, 6648299992LL);
  ASSERT_EQ(lut11.size(), 2048);
  EXPECT_EQ(lut11[0], 0);
  EXPECT_EQ(lut11[1], 1);
  EXPECT_EQ(lut11[31], 31);
  EXPECT_EQ(lut11[32], 32);
  EXPECT_EQ(lut11[2047], 6648299992LL);

  auto lut8 = BuildLogQLut(15, 255, 6648299992LL);
  ASSERT_EQ(lut8.size(), 256);
  EXPECT_EQ(lut8[15], 15);
  EXPECT_EQ(lut8[255], 6648299992LL);
}

TEST(JasmineTablesTest, PackV2VectorsSymInt8Nf4Svdp5) {
  const fs::path tmp = fs::temp_directory_path() / "jasmine_mozc_packv2_vec";
  fs::remove_all(tmp);

  // 1) int8 sym (256d)
  {
    const fs::path d = tmp / "int8";
    const int dim = 256;
    WriteMinimalPackV2(d, dim, /*vecs=*/1, "int8", "sym");
    std::vector<int8_t> q(dim);
    for (int i = 0; i < dim; ++i) q[i] = static_cast<int8_t>((i % 200) - 100);
    std::vector<float> sign(dim);
    for (int i = 0; i < dim; ++i) sign[i] = (i % 2 == 0) ? 1.0f : -1.0f;
    WriteBytes(d / "vec_in.i8", q.data(), q.size());
    WriteFloats(d / "vec_in.scale", {2.5f});
    WriteFloats(d / "vec_sym.sign", sign);

    auto t_or = JasmineTables::Open(d.string());
    ASSERT_TRUE(t_or.ok()) << t_or.status();
    auto& t = **t_or;
    EXPECT_EQ(t.V(), 2);
    EXPECT_EQ(t.vecs(), 1);
    EXPECT_EQ(t.dim(), dim);
    EXPECT_FALSE(t.has_pair());
    EXPECT_TRUE(t.has_vec_in());
    EXPECT_TRUE(t.has_vec_sym());
    EXPECT_TRUE(t.has_vec_out());
    EXPECT_EQ(t.Id("あ"), 0);
    EXPECT_EQ(t.Id("い"), 1);
    EXPECT_EQ(t.Id("う"), -1);
    EXPECT_EQ(t.Uni(0), 50);
    EXPECT_EQ(t.Uni(1), 30);
    EXPECT_EQ(t.Df(0), 10);
    EXPECT_EQ(t.Df(1), 5);

    std::vector<float> in_raw, out_raw, in_unit, out_unit;
    ASSERT_TRUE(t.VectorInRaw(0, &in_raw));
    ASSERT_TRUE(t.VectorOutRaw(0, &out_raw));
    ASSERT_TRUE(t.Vector(0, &in_unit));
    ASSERT_TRUE(t.VectorOut(0, &out_unit));
    for (int i = 0; i < dim; ++i) {
      EXPECT_FLOAT_EQ(out_raw[i], in_raw[i] * sign[i]);
      EXPECT_FLOAT_EQ(out_unit[i], in_unit[i] * sign[i]);
    }
    EXPECT_FALSE(t.Vector(1, &in_unit));
    EXPECT_FALSE(t.VectorOut(1, &out_unit));
  }

  // 2) svdp5_nf4 sym (256d, 384d, 512d) exact 0-ULP check
  constexpr std::array<float, 16> kNf4 = {
      -1.0f,         -0.6961928009986877f, -0.5250730514526367f,
      -0.39491748809814453f, -0.28444138169288635f, -0.18477343022823334f,
      -0.09105003625154495f, 0.0f,         0.07958029955625534f,
      0.16093020141124725f,  0.24611230194568634f,  0.33791524171829224f,
      0.44070982933044434f,  0.5626170039176941f,   0.7229568362236023f,
      1.0f,
  };
  for (int dim : {256, 384, 512}) {
    const fs::path d = tmp / ("svdp5_" + std::to_string(dim));
    WriteMinimalPackV2(d, dim, /*vecs=*/1, "svdp5_nf4", "sym");
    std::vector<float> sign(dim), weight(dim);
    for (int i = 0; i < dim; ++i) {
      sign[i] = (i % 3 == 0) ? -1.0f : 1.0f;
      weight[i] = 0.25f + static_cast<float>(i % 17) * 0.07f;
    }
    const float amax = 1.75f;
    std::vector<uint8_t> packed(dim / 2);
    for (int i = 0; i < dim / 2; ++i) {
      const uint8_t lo = static_cast<uint8_t>((i % 15) + 1);
      const uint8_t hi = static_cast<uint8_t>(((i * 5 + 2) % 15) + 1);
      packed[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    WriteBytes(d / "vec_in.nf4", packed.data(), packed.size());
    WriteFloats(d / "vec_in.scale", {amax});
    WriteFloats(d / "vec_sym.weight", weight);
    WriteFloats(d / "vec_sym.sign", sign);

    auto t_or = JasmineTables::Open(d.string());
    ASSERT_TRUE(t_or.ok()) << t_or.status();
    auto& t = **t_or;

    std::vector<float> in_raw, out_raw, in_unit, out_unit;
    ASSERT_TRUE(t.VectorInRaw(0, &in_raw));
    ASSERT_TRUE(t.VectorOutRaw(0, &out_raw));
    ASSERT_TRUE(t.Vector(0, &in_unit));
    ASSERT_TRUE(t.VectorOut(0, &out_unit));
    for (int j = 0; j < dim; ++j) {
      const uint8_t b = packed[j >> 1];
      const uint8_t code = (j & 1) == 0 ? (b & 0x0F) : (b >> 4);
      const float exp_in = (kNf4[code] * amax) * weight[j];
      const float exp_out = exp_in * sign[j];
      EXPECT_EQ(in_raw[j], exp_in);
      EXPECT_EQ(out_raw[j], exp_out);
      EXPECT_EQ(out_unit[j], in_unit[j] * sign[j]);
    }

    // Verify cache-off parity as well.
    t.ClearCaches();
    t.set_cache_enabled(false);
    std::vector<float> in_raw2, out_raw2;
    ASSERT_TRUE(t.VectorInRaw(0, &in_raw2));
    ASSERT_TRUE(t.VectorOutRaw(0, &out_raw2));
    EXPECT_EQ(in_raw2, in_raw);
    EXPECT_EQ(out_raw2, out_raw);
  }

  // 3) Error cases: v1 rejected, opq rejected, missing/bad weight, bad sign.
  {
    const fs::path d = tmp / "v1";
    WriteMinimalPackV2(d, 0, 0, "none", "none", /*pack_version=*/1);
    EXPECT_FALSE(JasmineTables::Open(d.string()).ok());
  }
  {
    const fs::path d = tmp / "opq";
    WriteMinimalPackV2(d, 256, 1, "opq", "sym");
    WriteFloats(d / "vec_sym.sign", std::vector<float>(256, 1.0f));
    EXPECT_FALSE(JasmineTables::Open(d.string()).ok());
  }
  {
    const fs::path d = tmp / "svdp5_bad_w";
    WriteMinimalPackV2(d, 256, 1, "svdp5_nf4", "sym");
    WriteBytes(d / "vec_in.nf4", std::vector<uint8_t>(128, 0x11).data(), 128);
    WriteFloats(d / "vec_in.scale", {1.0f});
    std::vector<float> bad_w(256, 1.0f);
    bad_w[42] = 0.0f;
    WriteFloats(d / "vec_sym.weight", bad_w);
    WriteFloats(d / "vec_sym.sign", std::vector<float>(256, 1.0f));
    EXPECT_FALSE(JasmineTables::Open(d.string()).ok());
  }
  {
    const fs::path d = tmp / "none_ok";
    WriteMinimalPackV2(d, 0, 0, "none", "none");
    auto t_or = JasmineTables::Open(d.string());
    ASSERT_TRUE(t_or.ok()) << t_or.status();
    EXPECT_FALSE((*t_or)->has_vec_in());
    EXPECT_FALSE((*t_or)->has_vec_out());
  }

  fs::remove_all(tmp);
}

TEST(JasmineTablesTest, PackV2NgramCodecsAndCacheParity) {
  const fs::path tmp = fs::temp_directory_path() / "jasmine_mozc_packv2_ng";
  fs::remove_all(tmp);
  fs::create_directories(tmp);

  // V=3 ("日本"=0, "語"=1, "0"=2), BOS=3, EOS=4, bound=5.
  WriteVocabV2(tmp / "vocab.fc", {{u"0", 2}, {u"日本", 0}, {u"語", 1}});
  WriteUniV2(tmp / "uni.v2", {200, 100, 50}, /*vecs=*/0);
  WriteBlockSparseU64(tmp / "df.v2", {50, 20, 10});

  // wng: w2 entries:
  //   a=0: b=1 (cnt=12), b=4(EOS, cnt=7)
  //   a=1: b=4(EOS, cnt=9)
  //   a=3(BOS): b=0 (cnt=15)
  // w2 keys = a*5 + b:
  //   pos 0: 0*5+1 = 1  (rank 0 under a=0)
  //   pos 1: 0*5+4 = 4  (rank 1 under a=0)
  //   pos 2: 1*5+4 = 9  (rank 0 under a=1)
  //   pos 3: 3*5+0 = 15 (rank 0 under a=3)
  auto w1_off = EncodeEF({0, 2, 3, 3, 4, 4});
  auto w2_id = EncodePEF({1, 4, 9, 15});
  auto w2_cnt = EncodeHuffFixed({12, 7, 9, 15}, 256, 8);
  // w3:
  //   under ab=(0,1) [pos 0]: c=4(EOS) -> bc=(1,4) has rank 0 under b=1.
  //   under ab=(3,0) [pos 3]: c=1 -> bc=(0,1) has rank 0 under b=0;
  //                           c=4 -> bc=(0,4) has rank 1 under b=0.
  auto w2_child = EncodeEF({0, 1, 1, 1, 3});
  auto w3_base = EncodeEF({0, 10, 10, 10});
  auto w3_id = EncodePEF({0, 10, 11});
  auto w3_cnt = EncodeHuffFixed({5, 11, 4}, 256, 8);

  WriteBytes(tmp / "w1.off.ef", w1_off.data(), w1_off.size());
  WriteBytes(tmp / "w2.id.pef", w2_id.data(), w2_id.size());
  WriteBytes(tmp / "w2.cnt", w2_cnt.data(), w2_cnt.size());
  WriteBytes(tmp / "w2.child.ef", w2_child.data(), w2_child.size());
  WriteBytes(tmp / "w3.base.ef", w3_base.data(), w3_base.size());
  WriteBytes(tmp / "w3.id.pef", w3_id.data(), w3_id.size());
  WriteBytes(tmp / "w3.cnt", w3_cnt.data(), w3_cnt.size());

  // chr: chars = ['日'(0), '本'(1), '語'(2)], M=3.
  std::vector<uint32_t> chars = {0x65E5u, 0x672Cu, 0x8A9Eu};
  std::vector<uint64_t> c1_cnt = {500, 400, 300};
  WriteBytes(tmp / "chars.bin", chars.data(), chars.size() * 4);
  WriteBytes(tmp / "c1.cnt", c1_cnt.data(), c1_cnt.size() * 8);
  // c2: (0,1)->pos 0 cnt=14, (1,2)->pos 1 cnt=10
  auto c1_child = EncodeEF({0, 1, 2, 2});
  auto c2_id = EncodePEF({0 * 3 + 1, 1 * 3 + 2});
  auto c2_cnt = EncodeHuffFixed({14, 10}, 256, 8);
  // c3: (0,1,2): ab=pos0, bc=(1,2) rank=0 -> key=0, cnt=8
  auto c2_child = EncodeEF({0, 1, 1});
  auto c3_base = EncodeEF({0, 10});
  auto c3_id = EncodePEF({0});
  auto c3_cnt = EncodeHuffFixed({8}, 256, 8);
  auto c3_child = EncodeEF({0, 0});
  auto c4_base = EncodeEF({0});
  auto c4_id = EncodePEF({});
  auto c4_cnt = EncodeHuffFixed({}, 256, 8);

  WriteBytes(tmp / "c1.child.ef", c1_child.data(), c1_child.size());
  WriteBytes(tmp / "c2.id.pef", c2_id.data(), c2_id.size());
  WriteBytes(tmp / "c2.cnt", c2_cnt.data(), c2_cnt.size());
  WriteBytes(tmp / "c2.child.ef", c2_child.data(), c2_child.size());
  WriteBytes(tmp / "c3.base.ef", c3_base.data(), c3_base.size());
  WriteBytes(tmp / "c3.id.pef", c3_id.data(), c3_id.size());
  WriteBytes(tmp / "c3.cnt", c3_cnt.data(), c3_cnt.size());
  WriteBytes(tmp / "c3.child.ef", c3_child.data(), c3_child.size());
  WriteBytes(tmp / "c4.base.ef", c4_base.data(), c4_base.size());
  WriteBytes(tmp / "c4.id.pef", c4_id.data(), c4_id.size());
  WriteBytes(tmp / "c4.cnt", c4_cnt.data(), c4_cnt.size());

  WriteText(tmp / "meta.txt",
            "pack_version=2\nV=3\nN=1000\nchar_total=1200\nvecs=0\ndim=0\n"
            "id_bits=21\nchar_bits=16\ncount_mode=log8\n"
            "w2v_mode=none\nw2v_which=none\n"
            "log_max_w2=1000\nlog_max_w3=1000\nlog_max_char=1000\n");

  auto t_or = JasmineTables::Open(tmp.string());
  ASSERT_TRUE(t_or.ok()) << t_or.status();
  auto& t = **t_or;

  auto check_all = [&]() {
    EXPECT_EQ(t.Id("日本"), 0);
    EXPECT_EQ(t.Id("語"), 1);
    EXPECT_EQ(t.Id("7"), 2);
    EXPECT_EQ(t.Bigram(t.BOS(), t.BOS()), 1000);
    EXPECT_EQ(t.Trigram(t.BOS(), t.BOS(), t.BOS()), 1000);
    EXPECT_EQ(t.Bigram(0, 1), 12);
    EXPECT_EQ(t.Bigram(0, t.EOS()), 7);
    EXPECT_EQ(t.Bigram(1, 0), 0);
    EXPECT_EQ(t.Trigram(0, 1, t.EOS()), 5);
    EXPECT_EQ(t.Trigram(t.BOS(), 0, 1), 11);
    EXPECT_EQ(t.Trigram(t.BOS(), 0, t.EOS()), 4);
    EXPECT_EQ(t.Trigram(t.BOS(), 1, t.EOS()), 0);

    int64_t tri[3];
    t.WordTriAndBiCounts(t.BOS(), 0, 1, tri);
    EXPECT_EQ(tri[0], 11);
    EXPECT_EQ(tri[1], 15);
    EXPECT_EQ(tri[2], 12);

    const int32_t c0 = t.CharId(0x65E5u);
    const int32_t c1 = t.CharId(0x672Cu);
    const int32_t c2 = t.CharId(0x8A9Eu);
    EXPECT_EQ(c0, 0);
    EXPECT_EQ(c1, 1);
    EXPECT_EQ(c2, 2);
    EXPECT_EQ(t.CharCount1(c0), 500);
    EXPECT_EQ(t.CharCount2(c0, c1), 14);
    EXPECT_EQ(t.CharCount3(c0, c1, c2), 8);
    EXPECT_EQ(t.CharCount3(c1, c2, c0), 0);
  };

  // Cache ON (cold + warm) and Cache OFF must match identically.
  t.set_cache_enabled(true);
  t.ClearCaches();
  check_all();
  check_all();
  t.set_cache_enabled(false);
  check_all();

  t_or->reset();
  fs::remove_all(tmp);
}

TEST(LightGbmModelTest, FlattenedTreeMissingAndBatchZeroUlpParity) {
  const std::string txt = R"(tree
version=v4
feature_names=f0 f1

Tree=0
num_leaves=3
split_feature=0 1
threshold=1.5 -inf
decision_type=10 2
left_child=-1 1
right_child=-2 -3
leaf_value=10.0 20.0 30.0

Tree=1
num_leaves=1
leaf_value=0.25

Tree=2
num_leaves=2
split_feature=1
threshold=0.5
decision_type=6
left_child=-1
right_child=-2
leaf_value=-1.5 2.5
end of trees
)";
  auto m_or = LightGbmModel::Parse(txt);
  ASSERT_TRUE(m_or.ok()) << m_or.status();
  ASSERT_EQ(m_or->tree_count(), 3);

  const double kNan = std::numeric_limits<double>::quiet_NaN();
  // Tree 0: f0=1.0 <= 1.5 -> 10.0; Tree 1: 0.25; Tree 2: missingType=1, f1=0.0
  // <= 1e-35 -> default_left(true) -> -1.5. Total = 8.75.
  EXPECT_DOUBLE_EQ(m_or->RawScore({1.0, 0.0}), 8.75);
  // Tree 0: f0=NaN, decision=10 (missingType=2, defaultLeft=true) -> 10.0;
  // Tree 1: 0.25; Tree 2: f1=1.0 > 0.5 -> 2.5. Total = 12.75.
  EXPECT_DOUBLE_EQ(m_or->RawScore({kNan, 1.0}), 12.75);
  // Tree 0: f0=2.0 > 1.5 -> 20.0; Tree 1: 0.25; Tree 2: f1=0.2 <= 0.5 -> -1.5.
  EXPECT_DOUBLE_EQ(m_or->RawScore({2.0, 0.2}), 18.75);

  // Batch RawScoresFlat must be 0-ULP bit-identical to RawScore.
  const double xs[6] = {1.0, 0.0, kNan, 1.0, 2.0, 0.2};
  double batch_out[3] = {};
  m_or->RawScoresFlat(xs, 2, 3, batch_out);
  for (int i = 0; i < 3; ++i) {
    const double single = m_or->RawScore(absl::MakeConstSpan(xs + i * 2, 2));
    EXPECT_EQ(std::bit_cast<uint64_t>(batch_out[i]),
              std::bit_cast<uint64_t>(single));
  }

  // Short input spans must safely return 0.0 instead of reading out of bounds.
  EXPECT_DOUBLE_EQ(m_or->RawScore({1.0}), 0.0);
  double short_out[1] = {42.0};
  m_or->RawScoresFlat(xs, /*stride=*/1, /*count=*/1, short_out);
  EXPECT_DOUBLE_EQ(short_out[0], 0.0);
}

TEST(LightGbmModelTest, RejectsMalformedAndCyclicTrees) {
  // Out-of-range split_feature (negative and >= num_features).
  EXPECT_FALSE(LightGbmModel::Parse(R"(tree
feature_names=f0 f1
Tree=0
num_leaves=2
split_feature=2
threshold=0.5
decision_type=2
left_child=-1
right_child=-2
leaf_value=1.0 2.0
end of trees
)").ok());

  EXPECT_FALSE(LightGbmModel::Parse(R"(tree
feature_names=f0 f1
Tree=0
num_leaves=2
split_feature=-1
threshold=0.5
decision_type=2
left_child=-1
right_child=-2
leaf_value=1.0 2.0
end of trees
)").ok());

  // Out-of-range internal child node index.
  EXPECT_FALSE(LightGbmModel::Parse(R"(tree
feature_names=f0
Tree=0
num_leaves=2
split_feature=0
threshold=0.5
decision_type=2
left_child=1
right_child=-2
leaf_value=1.0 2.0
end of trees
)").ok());

  // Out-of-range leaf index (~(-3) == 2 >= num_leaves=2).
  EXPECT_FALSE(LightGbmModel::Parse(R"(tree
feature_names=f0
Tree=0
num_leaves=2
split_feature=0
threshold=0.5
decision_type=2
left_child=-1
right_child=-3
leaf_value=1.0 2.0
end of trees
)").ok());

  // Self-loop cycle (0 -> 0).
  EXPECT_FALSE(LightGbmModel::Parse(R"(tree
feature_names=f0
Tree=0
num_leaves=2
split_feature=0
threshold=0.5
decision_type=2
left_child=0
right_child=-1
leaf_value=1.0 2.0
end of trees
)").ok());

  // Multi-node cycle (0 -> 1 -> 0).
  EXPECT_FALSE(LightGbmModel::Parse(R"(tree
feature_names=f0
Tree=0
num_leaves=3
split_feature=0 0
threshold=0.5 0.5
decision_type=2 2
left_child=1 0
right_child=-1 -2
leaf_value=1.0 2.0 3.0
end of trees
)").ok());

  // Invalid num_leaves <= 0.
  EXPECT_FALSE(LightGbmModel::Parse(R"(tree
feature_names=f0
Tree=0
num_leaves=0
leaf_value=1.0
end of trees
)").ok());
}

TEST(MappedFileTest, BoundsAndOverflowSafeReads) {
  const fs::path tmp = fs::temp_directory_path() / "jasmine_mozc_mapped_safe";
  fs::remove_all(tmp);
  fs::create_directories(tmp);
  const std::array<uint8_t, 5> bytes = {0x11, 0x22, 0x33, 0x44, 0x55};
  WriteBytes(tmp / "small.bin", bytes.data(), bytes.size());

  auto mf_or = MappedFile::Open((tmp / "small.bin").string());
  ASSERT_TRUE(mf_or.ok()) << mf_or.status();
  const MappedFile& mf = *mf_or;

  EXPECT_EQ(mf.UInt32AtByteSafe(0), 0x44332211u);
  EXPECT_EQ(mf.UInt32AtByteSafe(3), 0x00005544u);
  EXPECT_EQ(mf.UInt32AtByteSafe(5), 0u);
  EXPECT_EQ(mf.UInt32AtByteSafe(std::numeric_limits<size_t>::max() - 1), 0u);
  EXPECT_EQ(mf.UInt64AtByteSafe(std::numeric_limits<size_t>::max() - 2), 0ULL);
  EXPECT_EQ(mf.Byte(100), 0u);
  EXPECT_EQ(mf.UInt64AtByte(0), 0ULL);

  mf_or = MappedFile();
  fs::remove_all(tmp);
}

TEST(MappedFileTest, RejectsUncAndDevicePathsOnWindows) {
#ifdef _WIN32
  EXPECT_TRUE(absl::IsInvalidArgument(
      MappedFile::Open("\\\\example.invalid\\share\\file.bin").status()));
  EXPECT_TRUE(absl::IsInvalidArgument(
      MappedFile::Open("//example.invalid/share/file.bin").status()));
  EXPECT_TRUE(absl::IsInvalidArgument(
      MappedFile::Open("\\\\.\\NUL").status()));
#endif
}

TEST(JasmineTablesSecurityTest, RejectsOversizedMetaTxt) {
  const auto tmp = testing::MakeTempDirectoryOrDie();
  const fs::path dir = fs::u8path(tmp.path());
  WriteMinimalPackV2(dir, 0, 0, "none", "none");
  std::string huge_meta(1024 * 1024 + 64, 'a');
  WriteText(dir / "meta.txt", huge_meta);
  auto st = JasmineTables::Open(tmp.path()).status();
  EXPECT_TRUE(absl::IsResourceExhausted(st)) << st;
}

TEST(JasmineTablesSecurityTest, RejectsCorruptHeadersKraftAndTruncatedData) {
  const fs::path base = fs::temp_directory_path() / "jasmine_mozc_sec_tests";
  fs::remove_all(base);
  fs::create_directories(base);

  auto make_valid_minimal_pack = [&](const fs::path& dir) {
    fs::remove_all(dir);
    fs::create_directories(dir);
    WriteVocabV2(dir / "vocab.fc", {{u"a", 0}, {u"b", 1}});
    WriteUniV2(dir / "uni.v2", {100, 50}, /*vecs=*/0);
    WriteBlockSparseU64(dir / "df.v2", {10, 5});
    WriteText(dir / "meta.txt",
              "pack_version=2\nV=2\nN=100\nchar_total=0\nvecs=0\ndim=0\n"
              "id_bits=21\nchar_bits=16\ncount_mode=log8\n"
              "w2v_mode=none\nw2v_which=none\n");
  };

  // 1. VocabV2 with huge lut_len exceeding file size must be rejected before
  // allocating or reading out of bounds.
  {
    const fs::path dir = base / "vocab_huge_lut";
    make_valid_minimal_pack(dir);
    std::vector<uint8_t> bad_vocab;
    AppendLE<uint32_t>(&bad_vocab, 2);           // v
    AppendLE<uint32_t>(&bad_vocab, 0x40000000u); // huge lut_len
    AppendLE<uint32_t>(&bad_vocab, 1);           // blk_count
    AppendLE<uint32_t>(&bad_vocab, 0);           // data_len
    AppendLE<uint32_t>(&bad_vocab, 0);           // perm_len
    AppendLE<uint32_t>(&bad_vocab, 16);
    WriteBytes(dir / "vocab.fc", bad_vocab.data(), bad_vocab.size());
    EXPECT_FALSE(JasmineTables::Open(dir.string()).ok());
  }

  // 2. VocabV2 with corrupt front-coding (lcp > 128 > prev_len) must not
  // stack-OOB-read and should cleanly return -1 on lookup.
  {
    const fs::path dir = base / "vocab_bad_lcp";
    make_valid_minimal_pack(dir);
    std::vector<uint8_t> data;
    // Word 0: length 1, lut[0]='a'
    data.push_back(1);
    data.push_back(0);
    // Word 1: corrupt lcp=200 (> 128 stack buffer & > prev_len=1), suf_len=1
    data.push_back(200);
    data.push_back(1);
    data.push_back(0);
    std::vector<uint8_t> perm(16, 0);
    std::vector<uint8_t> buf;
    AppendLE<uint32_t>(&buf, 2);                   // v
    AppendLE<uint32_t>(&buf, 1);                   // lut_len
    AppendLE<uint32_t>(&buf, 1);                   // blk_count
    AppendLE<uint32_t>(&buf, static_cast<uint32_t>(data.size()));
    AppendLE<uint32_t>(&buf, static_cast<uint32_t>(perm.size()));
    AppendLE<uint32_t>(&buf, 16);
    AppendLE<uint16_t>(&buf, static_cast<uint16_t>('a'));
    AppendLE<uint32_t>(&buf, 0);
    AppendLE<uint32_t>(&buf, static_cast<uint32_t>(data.size()));
    buf.insert(buf.end(), data.begin(), data.end());
    buf.insert(buf.end(), perm.begin(), perm.end());
    WriteBytes(dir / "vocab.fc", buf.data(), buf.size());

    auto t_or = JasmineTables::Open(dir.string());
    ASSERT_TRUE(t_or.ok()) << t_or.status();
    EXPECT_EQ((*t_or)->Id("z"), -1);
    t_or->reset();
  }

  // 3. HuffCount violating Kraft inequality (3 symbols of length 1) and
  // overflow ob_len must be rejected without OOB write into lut_sym_.
  {
    const fs::path dir = base / "huff_kraft";
    make_valid_minimal_pack(dir);
    auto w1_off = EncodeEF({0, 1, 1, 1, 1});
    auto w2_id = EncodePEF({1});
    auto w2_child = EncodeEF({0, 0});
    auto w3_base = EncodeEF({0});
    auto w3_id = EncodePEF({});
    auto w3_cnt = EncodeHuffFixed({}, 256, 8);
    WriteBytes(dir / "w1.off.ef", w1_off.data(), w1_off.size());
    WriteBytes(dir / "w2.id.pef", w2_id.data(), w2_id.size());
    WriteBytes(dir / "w2.child.ef", w2_child.data(), w2_child.size());
    WriteBytes(dir / "w3.base.ef", w3_base.data(), w3_base.size());
    WriteBytes(dir / "w3.id.pef", w3_id.data(), w3_id.size());
    WriteBytes(dir / "w3.cnt", w3_cnt.data(), w3_cnt.size());

    // Craft w2.cnt with 3 symbols of code_len=1 (violates Kraft: 3/2 > 1).
    auto ob = EncodeEF({0, 0});
    std::vector<uint8_t> bad_huff;
    AppendLE<uint64_t>(&bad_huff, 1);
    AppendLE<uint32_t>(&bad_huff, 4);
    AppendLE<uint32_t>(&bad_huff, 1);
    AppendLE<uint64_t>(&bad_huff, ob.size());
    bad_huff.insert(bad_huff.end(), {1, 1, 1, 0});
    bad_huff.insert(bad_huff.end(), ob.begin(), ob.end());
    WriteBytes(dir / "w2.cnt", bad_huff.data(), bad_huff.size());
    {
      auto st = JasmineTables::Open(dir.string()).status();
      EXPECT_FALSE(st.ok());
      EXPECT_NE(st.message().find("Kraft"), absl::string_view::npos) << st;
    }

    // Craft w2.cnt with ob_len = UINT64_MAX (addition overflow).
    std::vector<uint8_t> ovf_huff;
    AppendLE<uint64_t>(&ovf_huff, 1);
    AppendLE<uint32_t>(&ovf_huff, 4);
    AppendLE<uint32_t>(&ovf_huff, 1);
    AppendLE<uint64_t>(&ovf_huff, std::numeric_limits<uint64_t>::max());
    ovf_huff.insert(ovf_huff.end(), {1, 1, 0, 0});
    WriteBytes(dir / "w2.cnt", ovf_huff.data(), ovf_huff.size());
    {
      auto st = JasmineTables::Open(dir.string()).status();
      EXPECT_FALSE(st.ok());
      EXPECT_NE(st.message().find("HuffCount"), absl::string_view::npos) << st;
    }
  }

  // 4. EF with l >= 64 (UB shift) must be rejected.
  {
    const fs::path dir = base / "ef_bad_l";
    make_valid_minimal_pack(dir);
    auto w1_off = EncodeEF({0, 1, 1, 1, 1});
    // Corrupt l field at byte offset 16 to 64.
    w1_off[16] = 64;
    auto w2_id = EncodePEF({1});
    auto w2_cnt = EncodeHuffFixed({1}, 256, 8);
    auto w2_child = EncodeEF({0, 0});
    auto w3_base = EncodeEF({0});
    auto w3_id = EncodePEF({});
    auto w3_cnt = EncodeHuffFixed({}, 256, 8);
    WriteBytes(dir / "w1.off.ef", w1_off.data(), w1_off.size());
    WriteBytes(dir / "w2.id.pef", w2_id.data(), w2_id.size());
    WriteBytes(dir / "w2.cnt", w2_cnt.data(), w2_cnt.size());
    WriteBytes(dir / "w2.child.ef", w2_child.data(), w2_child.size());
    WriteBytes(dir / "w3.base.ef", w3_base.data(), w3_base.size());
    WriteBytes(dir / "w3.id.pef", w3_id.data(), w3_id.size());
    WriteBytes(dir / "w3.cnt", w3_cnt.data(), w3_cnt.size());
    auto st = JasmineTables::Open(dir.string()).status();
    EXPECT_FALSE(st.ok());
    EXPECT_NE(st.message().find("EF low bit width"), absl::string_view::npos)
        << st;
  }

  // 5. PEF with empty block payload (off1 == off0), 1-byte tag=0xFE (bm_len=0),
  // and zeroed Local EF payload (previously infinite loop) must terminate
  // cleanly.
  {
    const fs::path dir = base / "pef_corrupt_payload";
    make_valid_minimal_pack(dir);
    auto w1_off = EncodeEF({0, 2, 2, 2, 2});
    auto fb = EncodeEF({1});
    auto w2_cnt = EncodeHuffFixed({5, 6}, 256, 8);
    auto w2_child = EncodeEF({0, 0, 0});
    auto w3_base = EncodeEF({0, 0});
    auto w3_id = EncodePEF({});
    auto w3_cnt = EncodeHuffFixed({}, 256, 8);
    WriteBytes(dir / "w1.off.ef", w1_off.data(), w1_off.size());
    WriteBytes(dir / "w2.cnt", w2_cnt.data(), w2_cnt.size());
    WriteBytes(dir / "w2.child.ef", w2_child.data(), w2_child.size());
    WriteBytes(dir / "w3.base.ef", w3_base.data(), w3_base.size());
    WriteBytes(dir / "w3.id.pef", w3_id.data(), w3_id.size());
    WriteBytes(dir / "w3.cnt", w3_cnt.data(), w3_cnt.size());

    // Case 5a: off1 == off0 (empty block payload rejected in PEF::Find).
    {
      auto ob0 = EncodeEF({0, 0});
      std::vector<uint8_t> pef_empty;
      AppendLE<uint64_t>(&pef_empty, 2);
      AppendLE<uint32_t>(&pef_empty, 1);
      AppendLE<uint32_t>(&pef_empty, 128);
      AppendLE<uint64_t>(&pef_empty, fb.size());
      AppendLE<uint64_t>(&pef_empty, ob0.size());
      pef_empty.insert(pef_empty.end(), fb.begin(), fb.end());
      pef_empty.insert(pef_empty.end(), ob0.begin(), ob0.end());
      WriteBytes(dir / "w2.id.pef", pef_empty.data(), pef_empty.size());

      auto t0_or = JasmineTables::Open(dir.string());
      ASSERT_TRUE(t0_or.ok()) << t0_or.status();
      EXPECT_EQ((*t0_or)->Bigram(0, 2), 0);
      t0_or->reset();
    }

    // Case 5b: 1-byte payload (tag=0xFE, bm_len=0).
    {
      auto ob = EncodeEF({0, 1});
      std::vector<uint8_t> pef_fe;
      AppendLE<uint64_t>(&pef_fe, 2);
      AppendLE<uint32_t>(&pef_fe, 1);
      AppendLE<uint32_t>(&pef_fe, 128);
      AppendLE<uint64_t>(&pef_fe, fb.size());
      AppendLE<uint64_t>(&pef_fe, ob.size());
      pef_fe.insert(pef_fe.end(), fb.begin(), fb.end());
      pef_fe.insert(pef_fe.end(), ob.begin(), ob.end());
      pef_fe.push_back(0xFE);
      WriteBytes(dir / "w2.id.pef", pef_fe.data(), pef_fe.size());

      auto t_or = JasmineTables::Open(dir.string());
      ASSERT_TRUE(t_or.ok()) << t_or.status();
      EXPECT_EQ((*t_or)->Bigram(0, 2), 0);
      t_or->reset();
    }

    // Case 5c: Local EF with l=64 and empty/zero high bits (no infinite loop).
    {
      auto ob2 = EncodeEF({0, 17});
      std::vector<uint8_t> pef_ef64;
      AppendLE<uint64_t>(&pef_ef64, 2);
      AppendLE<uint32_t>(&pef_ef64, 1);
      AppendLE<uint32_t>(&pef_ef64, 128);
      AppendLE<uint64_t>(&pef_ef64, fb.size());
      AppendLE<uint64_t>(&pef_ef64, ob2.size());
      pef_ef64.insert(pef_ef64.end(), fb.begin(), fb.end());
      pef_ef64.insert(pef_ef64.end(), ob2.begin(), ob2.end());
      pef_ef64.push_back(64);
      pef_ef64.resize(pef_ef64.size() + 16, 0);
      WriteBytes(dir / "w2.id.pef", pef_ef64.data(), pef_ef64.size());

      auto t2_or = JasmineTables::Open(dir.string());
      ASSERT_TRUE(t2_or.ok()) << t2_or.status();
      EXPECT_EQ((*t2_or)->Bigram(0, 2), 0);
      t2_or->reset();
    }
  }

  // 6. Truncated VecStore files (scale and data smaller than vecs * dim) must
  // fail with the expected validation reason.
  {
    const fs::path dir = base / "vec_truncated";
    make_valid_minimal_pack(dir);
    WriteText(dir / "meta.txt",
              "pack_version=2\nV=2\nN=100\nchar_total=0\nvecs=2\ndim=4\n"
              "id_bits=21\nchar_bits=16\ncount_mode=log8\n"
              "w2v_mode=int8\nw2v_which=sym\n");
    WriteFloats(dir / "vec_sym.sign", {1.0f, 1.0f, 1.0f, 1.0f});
    WriteFloats(dir / "vec_in.scale", {1.0f});  // only 1 float for vecs=2
    std::vector<uint8_t> tiny_i8(4, 1);         // only 4 bytes for 2*4
    WriteBytes(dir / "vec_in.i8", tiny_i8.data(), tiny_i8.size());
    {
      auto st = JasmineTables::Open(dir.string()).status();
      EXPECT_FALSE(st.ok());
      EXPECT_NE(st.message().find("vec_in.scale"), absl::string_view::npos)
          << st;
    }
    // Provide sufficient scale floats so the vecs * row_bytes data check fires.
    WriteFloats(dir / "vec_in.scale", {1.0f, 1.0f});
    {
      auto st = JasmineTables::Open(dir.string()).status();
      EXPECT_FALSE(st.ok());
      EXPECT_NE(st.message().find("w2v data file smaller"),
                absl::string_view::npos)
          << st;
    }
  }

  // 7. UniV2 with excessive run count or int64 sum overflow must be rejected.
  {
    const fs::path dir = base / "uni_overflow";
    make_valid_minimal_pack(dir);

    // Case 7a: seg1_runs > V + 2 (excessive allocation DoS guard).
    {
      auto e0s = EncodeEF({});
      auto e0v = EncodeEF({});
      auto e1s = EncodeEF({0, 1});
      auto e1v = EncodeEF({1});
      std::vector<uint8_t> bad_uni;
      AppendLE<uint32_t>(&bad_uni, 0x554E4932u);  // magic
      AppendLE<uint32_t>(&bad_uni, 0);            // vecs
      AppendLE<uint32_t>(&bad_uni, 0);
      AppendLE<uint32_t>(&bad_uni, 0);  // seg0_runs
      AppendLE<uint32_t>(&bad_uni, static_cast<uint32_t>(e0s.size()));
      AppendLE<uint32_t>(&bad_uni, static_cast<uint32_t>(e0v.size()));
      AppendLE<uint32_t>(&bad_uni, 0);
      AppendLE<uint32_t>(&bad_uni, 100);  // seg1_runs > V + 2 (= 4)
      AppendLE<uint32_t>(&bad_uni, static_cast<uint32_t>(e1s.size()));
      AppendLE<uint32_t>(&bad_uni, 0);
      bad_uni.insert(bad_uni.end(), e0s.begin(), e0s.end());
      bad_uni.insert(bad_uni.end(), e0v.begin(), e0v.end());
      bad_uni.insert(bad_uni.end(), e1s.begin(), e1s.end());
      bad_uni.insert(bad_uni.end(), e1v.begin(), e1v.end());
      WriteBytes(dir / "uni.v2", bad_uni.data(), bad_uni.size());

      auto st = JasmineTables::Open(dir.string()).status();
      EXPECT_FALSE(st.ok());
      EXPECT_NE(st.message().find("run count exceeds vocab size"),
                absl::string_view::npos)
          << st;
    }

    // Case 7b: len * val overflows int64_t (no signed overflow UB).
    {
      auto e0s = EncodeEF({});
      auto e0v = EncodeEF({});
      auto e1s = EncodeEF({0, 2});
      auto e1v = EncodeEF({static_cast<uint64_t>(1) << 62});
      std::vector<uint8_t> ovf_uni;
      AppendLE<uint32_t>(&ovf_uni, 0x554E4932u);
      AppendLE<uint32_t>(&ovf_uni, 0);
      AppendLE<uint32_t>(&ovf_uni, 0);
      AppendLE<uint32_t>(&ovf_uni, 0);
      AppendLE<uint32_t>(&ovf_uni, static_cast<uint32_t>(e0s.size()));
      AppendLE<uint32_t>(&ovf_uni, static_cast<uint32_t>(e0v.size()));
      AppendLE<uint32_t>(&ovf_uni, 0);
      AppendLE<uint32_t>(&ovf_uni, 1);  // seg1_runs = 1
      AppendLE<uint32_t>(&ovf_uni, static_cast<uint32_t>(e1s.size()));
      AppendLE<uint32_t>(&ovf_uni, 0);
      ovf_uni.insert(ovf_uni.end(), e0s.begin(), e0s.end());
      ovf_uni.insert(ovf_uni.end(), e0v.begin(), e0v.end());
      ovf_uni.insert(ovf_uni.end(), e1s.begin(), e1s.end());
      ovf_uni.insert(ovf_uni.end(), e1v.begin(), e1v.end());
      WriteBytes(dir / "uni.v2", ovf_uni.data(), ovf_uni.size());

      auto st = JasmineTables::Open(dir.string()).status();
      EXPECT_FALSE(st.ok());
      EXPECT_NE(st.message().find("uni.v2 sum overflow"),
                absl::string_view::npos)
          << st;
    }
  }

  fs::remove_all(base);
}

TEST(LightGbmModelTest, PartialPlanAndTreeResumeZeroUlpParity) {
  // 4 features: f0, f1 (Part A / invariant), f2, f3 (Part B / mutable).
  // Tree 0: splits only on Part A (f0 -> f1) -> invariant leaf recorded.
  // Tree 1: splits on Part A (f0) then Part B (f2) -> resumes at node 1.
  // Tree 2: single leaf -> invariant leaf recorded.
  // Tree 3: root splits on Part B (f3) with FLAG_NOT_GT (decision_type=10) ->
  //         resumes at root node 0.
  const std::string txt = R"(tree
version=v4
feature_names=f0 f1 f2 f3

Tree=0
num_leaves=3
split_feature=0 1
threshold=1.0 2.0
decision_type=8 10
left_child=1 -3
right_child=-1 -2
leaf_value=1.25 2.5 -0.75

Tree=1
num_leaves=3
split_feature=0 2
threshold=0.5 3.0
decision_type=8 10
left_child=1 -3
right_child=-1 -2
leaf_value=4.0 -1.0 0.5

Tree=2
num_leaves=1
leaf_value=0.125

Tree=3
num_leaves=2
split_feature=3
threshold=0.0
decision_type=10
left_child=-1
right_child=-2
leaf_value=-2.25 3.75
end of trees
)";
  auto m_or = LightGbmModel::Parse(txt);
  ASSERT_TRUE(m_or.ok()) << m_or.status();
  const LightGbmModel& model = *m_or;

  const std::vector<uint8_t> mut_mask = {0, 0, 1, 1};
  auto plan = model.CompilePartialPlan(mut_mask);
  ASSERT_TRUE(plan.has_value());

  const double kNaN = std::numeric_limits<double>::quiet_NaN();
  // Step 1: initial batch of 3 candidates.
  std::vector<double> xs1 = {
      0.2, 1.5, 1.0,  -1.0,  // cand 0
      2.0, kNaN, 5.0, kNaN,  // cand 1
      0.5, 3.0, kNaN, 0.5,   // cand 2
  };
  int idxs_all[3] = {0, 1, 2};
  std::vector<int8_t> res0(model.tree_count()), res1(model.tree_count()),
      res2(model.tree_count());
  int8_t* res_mut[3] = {res0.data(), res1.data(), res2.data()};
  double out1[3] = {};
  model.RawScoresAndRecordBatch(xs1.data(), 4, idxs_all, 3, *plan, res_mut,
                                out1);
  for (int c = 0; c < 3; ++c) {
    const double expected = model.RawScore(absl::MakeConstSpan(&xs1[c * 4], 4));
    EXPECT_EQ(std::bit_cast<uint64_t>(out1[c]),
              std::bit_cast<uint64_t>(expected));
  }

  // Step 2: mutate only Part B features (f2, f3) and resume.
  std::vector<double> xs2 = {
      0.2, 1.5, 10.0, 2.0,   // cand 0
      2.0, kNaN, -5.0, 1.0,  // cand 1
      0.5, 3.0, 2.0,  kNaN,  // cand 2
  };
  const int8_t* res_const[3] = {res0.data(), res1.data(), res2.data()};
  double out2[3] = {};
  model.RawScoresFromResumeBatch(xs2.data(), 4, idxs_all, 3, res_const, out2);
  for (int c = 0; c < 3; ++c) {
    const double expected = model.RawScore(absl::MakeConstSpan(&xs2[c * 4], 4));
    EXPECT_EQ(std::bit_cast<uint64_t>(out2[c]),
              std::bit_cast<uint64_t>(expected));
  }

  // Non-simple_only model (missing_type=1 => decision_type=6) must return
  // std::nullopt for CompilePartialPlan and still match RawScoresBatch 0-ULP.
  const std::string non_simple = R"(tree
version=v4
feature_names=f0 f1

Tree=0
num_leaves=2
split_feature=0
threshold=0.5
decision_type=6
left_child=-1
right_child=-2
leaf_value=-1.5 2.5
end of trees
)";
  auto ns_or = LightGbmModel::Parse(non_simple);
  ASSERT_TRUE(ns_or.ok()) << ns_or.status();
  const std::vector<uint8_t> ns_mask = {0, 1};
  EXPECT_FALSE(ns_or->CompilePartialPlan(ns_mask).has_value());
  double ns_xs[4] = {0.0, 1.0, 1.0, 0.0};
  int ns_idxs[2] = {0, 1};
  double ns_out[2] = {};
  ns_or->RawScoresBatch(ns_xs, 2, ns_idxs, 2, ns_out);
  for (int c = 0; c < 2; ++c) {
    EXPECT_EQ(std::bit_cast<uint64_t>(ns_out[c]),
              std::bit_cast<uint64_t>(
                  ns_or->RawScore(absl::MakeConstSpan(&ns_xs[c * 2], 2))));
  }
}

TEST(JasmineRerankerTest, FastBackwardViterbiTieBreakAndOverflowPos) {
  const fs::path tmp = fs::temp_directory_path() / "jasmine_mozc_dp_test";
  fs::remove_all(tmp);
  WriteMinimalPackV2(tmp, 0, 0, "none", "none");

  auto t_or = JasmineTables::Open(tmp.string());
  ASSERT_TRUE(t_or.ok()) << t_or.status();

  // Zero-effect model so reranker keeps exact backward-Viterbi top path.
  const std::string model_txt = R"(tree
version=v4
feature_names=mozc.la_gap

Tree=0
num_leaves=1
leaf_value=0.0
end of trees
)";
  auto m_or = LightGbmModel::Parse(model_txt);
  ASSERT_TRUE(m_or.ok()) << m_or.status();
  auto r_or = JasmineReranker::Create(t_or->get(), &*m_or);
  ASSERT_TRUE(r_or.ok()) << r_or.status();

  // Equal-cost words at pos 0 and pos 1, including POS IDs >= 8192 (overflow).
  std::vector<JasmineReranker::Word> words = {
      {0, 1, 1, "あ", 9000, 9001, 100},  // idx 0 (should win tie at pos 0)
      {0, 1, 1, "亜", 9000, 9001, 100},  // idx 1
      {1, 1, 1, "い", 9002, 9003, 50},   // idx 2 (should win tie at pos 1)
      {1, 1, 1, "胃", 9002, 9003, 50},   // idx 3
      {1, 1, 1, "位", 10, 11, 200},      // idx 4 (higher cost)
  };
  auto conn = [](int32_t r, int32_t l) -> int32_t {
    if (r == 9001 && l == 9002) return 10;
    return 100;
  };

  RerankerSessionCache cache;
  auto p_cached = r_or->ConvertPath("", 2, words, conn, &cache);
  auto p_uncached = r_or->ConvertPath("", 2, words, conn, nullptr);
  ASSERT_TRUE(p_cached.has_value());
  ASSERT_TRUE(p_uncached.has_value());
  EXPECT_EQ(*p_cached, (std::vector<int32_t>{0, 2}));
  EXPECT_EQ(*p_cached, *p_uncached);

  t_or->reset();
  fs::remove_all(tmp);
}

TEST(JasmineRerankerTest, DecisionCacheZeroUlpParityAndLruEviction) {
  const fs::path tmp = fs::temp_directory_path() / "jasmine_mozc_cache_parity";
  fs::remove_all(tmp);
  fs::create_directories(tmp);

  // Build rich Pack v2 with vocab + uni + df + wng + chr + cwn + sym int8 W2V.
  // V=6:
  //   0: "日本"  1: "語"  2: "変換"  3: "辺換"  4: "試験"  5: "です"
  //   BOS=6, EOS=7, bound=8.
  WriteVocabV2(tmp / "vocab.fc", {{u"です", 5},
                                  {u"日本", 0},
                                  {u"試験", 4},
                                  {u"語", 1},
                                  {u"辺換", 3},
                                  {u"変換", 2}});
  WriteUniV2(tmp / "uni.v2", {500, 400, 300, 50, 250, 600}, /*vecs=*/6);
  WriteBlockSparseU64(tmp / "df.v2", {100, 80, 60, 10, 50, 120});

  // wng:
  //   a=0: b=1 (cnt=12), b=2 (cnt=6)
  //   a=1: b=2 (cnt=14), b=3 (cnt=2), b=7(EOS, cnt=4)
  //   a=2: b=4 (cnt=10), b=5 (cnt=11), b=7(EOS, cnt=9)
  //   a=3: b=4 (cnt=1),  b=5 (cnt=1)
  //   a=4: b=5 (cnt=8),  b=7(EOS, cnt=5)
  //   a=5: b=7(EOS, cnt=13)
  //   a=6(BOS): b=0 (cnt=15)
  auto w1_off = EncodeEF({0, 2, 5, 8, 10, 12, 13, 14, 14});
  auto w2_id = EncodePEF({
      0 * 8 + 1, 0 * 8 + 2,             // a=0
      1 * 8 + 2, 1 * 8 + 3, 1 * 8 + 7,  // a=1
      2 * 8 + 4, 2 * 8 + 5, 2 * 8 + 7,  // a=2
      3 * 8 + 4, 3 * 8 + 5,             // a=3
      4 * 8 + 5, 4 * 8 + 7,             // a=4
      5 * 8 + 7,                        // a=5
      6 * 8 + 0,                        // a=6 (BOS)
  });
  auto w2_cnt =
      EncodeHuffFixed({12, 6, 14, 2, 4, 10, 11, 9, 1, 1, 8, 5, 13, 15}, 256, 8);
  auto w2_child = EncodeEF({0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
  auto w3_base = EncodeEF({0});
  auto w3_id = EncodePEF({});
  auto w3_cnt = EncodeHuffFixed({}, 256, 8);
  WriteBytes(tmp / "w1.off.ef", w1_off.data(), w1_off.size());
  WriteBytes(tmp / "w2.id.pef", w2_id.data(), w2_id.size());
  WriteBytes(tmp / "w2.cnt", w2_cnt.data(), w2_cnt.size());
  WriteBytes(tmp / "w2.child.ef", w2_child.data(), w2_child.size());
  WriteBytes(tmp / "w3.base.ef", w3_base.data(), w3_base.size());
  WriteBytes(tmp / "w3.id.pef", w3_id.data(), w3_id.size());
  WriteBytes(tmp / "w3.cnt", w3_cnt.data(), w3_cnt.size());

  // cwn: reuse same vocab IDs (content words 0,1,2,3,4).
  WriteUniV2(tmp / "cwn1.v2", {500, 400, 300, 50, 250, 0}, /*vecs=*/0);
  WriteBytes(tmp / "cwn1.off.ef", w1_off.data(), w1_off.size());
  WriteBytes(tmp / "cwn2.id.pef", w2_id.data(), w2_id.size());
  WriteBytes(tmp / "cwn2.cnt", w2_cnt.data(), w2_cnt.size());
  WriteBytes(tmp / "cwn2.child.ef", w2_child.data(), w2_child.size());
  WriteBytes(tmp / "cwn3.base.ef", w3_base.data(), w3_base.size());
  WriteBytes(tmp / "cwn3.id.pef", w3_id.data(), w3_id.size());
  WriteBytes(tmp / "cwn3.cnt", w3_cnt.data(), w3_cnt.size());

  // chr: ['日', '本', '語', '変', '換', '試', '験', EOS(0x03)] (sorted by cp).
  std::vector<uint32_t> chars = {0x0003u, 0x5909u, 0x63DBu, 0x65E5u,
                                 0x672Cu, 0x8A66u, 0x8A9Eu, 0x9A13u};
  std::vector<uint64_t> c1_cnt = {100, 200, 180, 400, 350, 150, 300, 140};
  WriteBytes(tmp / "chars.bin", chars.data(), chars.size() * 4);
  WriteBytes(tmp / "c1.cnt", c1_cnt.data(), c1_cnt.size() * 8);
  const uint64_t M = chars.size();
  // c2: (3,4)='日本', (4,6)='本語', (6,1)='語変', (1,2)='変換', (2,0)='換EOS'
  auto c1_child = EncodeEF({0, 0, 1, 2, 3, 4, 4, 5, 5});
  auto c2_id =
      EncodePEF({1 * M + 2, 2 * M + 0, 3 * M + 4, 4 * M + 6, 6 * M + 1});
  auto c2_cnt = EncodeHuffFixed({12, 7, 15, 11, 9}, 256, 8);
  auto c2_child = EncodeEF({0, 0, 0, 0, 0, 0});
  auto c3_base = EncodeEF({0});
  auto c3_id = EncodePEF({});
  auto c3_cnt = EncodeHuffFixed({}, 256, 8);
  auto c3_child = EncodeEF({0});
  auto c4_base = EncodeEF({0});
  auto c4_id = EncodePEF({});
  auto c4_cnt = EncodeHuffFixed({}, 256, 8);
  WriteBytes(tmp / "c1.child.ef", c1_child.data(), c1_child.size());
  WriteBytes(tmp / "c2.id.pef", c2_id.data(), c2_id.size());
  WriteBytes(tmp / "c2.cnt", c2_cnt.data(), c2_cnt.size());
  WriteBytes(tmp / "c2.child.ef", c2_child.data(), c2_child.size());
  WriteBytes(tmp / "c3.base.ef", c3_base.data(), c3_base.size());
  WriteBytes(tmp / "c3.id.pef", c3_id.data(), c3_id.size());
  WriteBytes(tmp / "c3.cnt", c3_cnt.data(), c3_cnt.size());
  WriteBytes(tmp / "c3.child.ef", c3_child.data(), c3_child.size());
  WriteBytes(tmp / "c4.base.ef", c4_base.data(), c4_base.size());
  WriteBytes(tmp / "c4.id.pef", c4_id.data(), c4_id.size());
  WriteBytes(tmp / "c4.cnt", c4_cnt.data(), c4_cnt.size());

  // sym int8 W2V (dim=8, vecs=6).
  constexpr int kDim = 8;
  std::vector<int8_t> vec_q(6 * kDim);
  for (int v = 0; v < 6; ++v) {
    for (int d = 0; d < kDim; ++d) {
      vec_q[v * kDim + d] = static_cast<int8_t>(((v * 31 + d * 17) % 100) - 50);
    }
  }
  std::vector<float> scales = {1.0f, 1.2f, 0.8f, 0.9f, 1.1f, 0.7f};
  std::vector<float> sign = {1.0f, -1.0f, 1.0f, 1.0f, -1.0f, 1.0f, -1.0f, 1.0f};
  WriteBytes(tmp / "vec_in.i8", vec_q.data(), vec_q.size());
  WriteFloats(tmp / "vec_in.scale", scales);
  WriteFloats(tmp / "vec_sym.sign", sign);

  WriteText(tmp / "meta.txt",
            "pack_version=2\nV=6\nN=2000\nchar_total=1820\nvecs=6\ndim=8\n"
            "id_bits=21\nchar_bits=16\ncount_mode=log8\n"
            "w2v_mode=int8\nw2v_which=sym\n"
            "cwn_total=1500\n"
            "log_max_w2=1000\nlog_max_w3=1000\nlog_max_char=1000\n"
            "log_max_cwn2=1000\nlog_max_cwn3=1000\n");

  // Model referencing Left, Near (Part A), and Far (Part B) features across
  // local, ngram, cngram, cbnd, ctype, ralt, cwn, vec_w2v, vec_w2vo, vec_w2vio,
  // vec_w2vid, lr, and rfar.
  const std::string model_txt = R"(tree
version=v4
feature_names=mozc.la_gap mozc.read_len local.bi_prev local.bi_next ngram.lp_c ngram.lp_n1_eos cngram.lp_window_mean cngram.lp_next_first_eos cbnd.both_lp_sum ctype.r_kanji_kanji ralt.lp_max_eos cwn.lp_c cwn.lp_r1_eos cwn.lr_dir_sppmi_decay vec_w2v.cos_mean vec_w2v.rcos_mean vec_w2v.rcos_max vec_w2vo.rcos_max vec_w2vio.cos_next vec_w2vid.dot_next lr.cos_max lr.cos_decay_mean lr.cos_near lr.coso_pos_sum lr.d_pmi_max_zero rfar.n_words

Tree=0
num_leaves=3
split_feature=0 3
threshold=100.0 1.5
decision_type=8 8
left_child=1 -3
right_child=-1 -2
leaf_value=0.8 -0.4 -0.9

Tree=1
num_leaves=3
split_feature=11 13
threshold=-5.0 0.1
decision_type=10 10
left_child=1 -3
right_child=-1 -2
leaf_value=-0.3 0.5 0.2

Tree=2
num_leaves=3
split_feature=15 20
threshold=0.0 0.2
decision_type=10 10
left_child=1 -3
right_child=-1 -2
leaf_value=0.15 -0.25 0.4

Tree=3
num_leaves=2
split_feature=25
threshold=0.5
decision_type=8
left_child=-1
right_child=-2
leaf_value=-0.1 0.35
end of trees
)";

  auto t_or = JasmineTables::Open(tmp.string());
  ASSERT_TRUE(t_or.ok()) << t_or.status();
  auto m_or = LightGbmModel::Parse(model_txt);
  ASSERT_TRUE(m_or.ok()) << m_or.status();
  auto r_or = JasmineReranker::Create(t_or->get(), &*m_or);
  ASSERT_TRUE(r_or.ok()) << r_or.status();
  ASSERT_TRUE(r_or->has_partial_plan());

  auto conn = [](int32_t r, int32_t l) -> int32_t { return (r + l) % 7 * 10; };

  struct StepTrace {
    size_t step = 0;
    std::vector<double> x_flat;
    std::vector<double> scores;
  };

  RerankerSessionCache cache;
  auto verify_step = [&](absl::string_view left, int32_t span_len,
                         const std::vector<JasmineReranker::Word>& words) {
    std::vector<StepTrace> tr_cached, tr_uncached;
    auto p_cached = r_or->ConvertPath(
        left, span_len, words, conn, &cache,
        [&](size_t s, absl::Span<const double> x, size_t nc,
            absl::Span<const double> sc) {
          tr_cached.push_back(
              {s, std::vector<double>(x.begin(), x.end()),
               std::vector<double>(sc.begin(), sc.begin() + nc)});
        });
    auto p_uncached = r_or->ConvertPath(
        left, span_len, words, conn, nullptr,
        [&](size_t s, absl::Span<const double> x, size_t nc,
            absl::Span<const double> sc) {
          tr_uncached.push_back(
              {s, std::vector<double>(x.begin(), x.end()),
               std::vector<double>(sc.begin(), sc.begin() + nc)});
        });
    ASSERT_EQ(p_cached.has_value(), p_uncached.has_value());
    if (p_cached.has_value()) EXPECT_EQ(*p_cached, *p_uncached);
    ASSERT_EQ(tr_cached.size(), tr_uncached.size());
    for (size_t i = 0; i < tr_cached.size(); ++i) {
      EXPECT_EQ(tr_cached[i].step, tr_uncached[i].step);
      ASSERT_EQ(tr_cached[i].x_flat.size(), tr_uncached[i].x_flat.size());
      for (size_t c = 0; c < tr_cached[i].x_flat.size(); ++c) {
        const double a = tr_cached[i].x_flat[c];
        const double b = tr_uncached[i].x_flat[c];
        if (std::isnan(a) && std::isnan(b)) continue;
        EXPECT_EQ(std::bit_cast<uint64_t>(a), std::bit_cast<uint64_t>(b))
            << "step=" << i << " feat=" << c;
      }
      ASSERT_EQ(tr_cached[i].scores.size(), tr_uncached[i].scores.size());
      for (size_t c = 0; c < tr_cached[i].scores.size(); ++c) {
        EXPECT_EQ(std::bit_cast<uint64_t>(tr_cached[i].scores[c]),
                  std::bit_cast<uint64_t>(tr_uncached[i].scores[c]))
            << "step=" << i << " cand=" << c;
      }
    }
  };

  // Incremental typing sequence:
  // 1) "にほんごへんかん" (len 4)
  std::vector<JasmineReranker::Word> w1 = {
      {0, 1, 1, "日本", 1, 1, 100},
      {0, 1, 1, "二本", 1, 1, 150},
      {1, 1, 1, "語", 2, 2, 80},
      {1, 1, 1, "後", 2, 2, 120},
      {2, 2, 2, "変換", 3, 3, 90},
      {2, 2, 2, "辺換", 3, 3, 95},
  };
  verify_step("日本", 4, w1);

  // 2) Same input again -> L1 hits.
  verify_step("日本", 4, w1);
  EXPECT_GT(cache.stats().l1_hits, 0u);
  EXPECT_GT(cache.stats().left_hits, 0u);
  EXPECT_GT(cache.stats().part_a_hits, 0u);

  // 3) Extend tail: "にほんごへんかんしけん" (len 6) -> Part A stays same at pos
  // 0 while Part B (far right context) changes -> L2 tree-resume hits.
  std::vector<JasmineReranker::Word> w2 = w1;
  w2.push_back({4, 2, 2, "試験", 4, 4, 85});
  w2.push_back({4, 2, 2, "私見", 4, 4, 130});
  verify_step("日本", 6, w2);
  EXPECT_GT(cache.stats().l2_hits, 0u);

  // 4) Extend further with "です" (len 7) + empty surface edge word.
  std::vector<JasmineReranker::Word> w3 = w2;
  w3.push_back({6, 1, 1, "です", 5, 5, 50});
  verify_step("日本", 7, w3);

  // 5) Change left context -> invalidates PosCache cleanly, still 0-ULP exact.
  verify_step("試験", 7, w3);

  // 6) ClearDecisionCache empties entries and subsequent calls remain 0-ULP.
  cache.ClearDecisionCache();
  EXPECT_EQ(cache.total_cand_entries(), 0u);
  verify_step("日本", 4, w1);

  // 7) LRU eviction cap: push > kMaxTotalCandEntries distinct entries across
  // many positions and ensure cap is enforced with 0-ULP parity.
  cache.ClearDecisionCache();
  std::vector<JasmineReranker::Word> many_words;
  for (int pos = 0; pos < 80; ++pos) {
    for (int k = 0; k < 18; ++k) {
      many_words.push_back(
          {pos, 1, 1, (k % 2 == 0 ? "日本" : "語") + std::to_string(k), 1, 1,
           100 + k});
    }
  }
  verify_step("日本", 80, many_words);
  EXPECT_LE(cache.total_cand_entries(),
            static_cast<size_t>(JasmineReranker::kMaxTotalCandEntries));

  t_or->reset();
  fs::remove_all(tmp);
}

TEST(JasmineRerankerTest, ConvertNBestZeroExtraInferenceAndRanking) {
  const fs::path tmp = fs::temp_directory_path() / "jasmine_mozc_nbest_test";
  fs::remove_all(tmp);
  fs::create_directories(tmp);

  // V=6: 0="日本", 1="二本", 2="語", 3="後", 4="変換", 5="辺換"
  WriteVocabV2(tmp / "vocab.fc", {{u"二本", 1},
                                  {u"後", 3},
                                  {u"日本", 0},
                                  {u"語", 2},
                                  {u"辺換", 5},
                                  {u"変換", 4}});
  WriteUniV2(tmp / "uni.v2", {1000, 100, 900, 300, 800, 50}, /*vecs=*/0);
  WriteBlockSparseU64(tmp / "df.v2", {200, 20, 180, 60, 160, 10});
  WriteText(tmp / "meta.txt",
            "pack_version=2\nV=6\nN=5000\nchar_total=0\nvecs=0\ndim=0\n"
            "id_bits=21\nchar_bits=16\ncount_mode=log8\n"
            "w2v_mode=none\nw2v_which=none\n");

  // Simple model rewarding higher ngram.lp_c (unigram log-prob) so:
  //   pos 0: "日本" (uni 1000) > "二本" (uni 100)
  //   pos 1: "語"   (uni 900)  > "後"   (uni 300)
  //   pos 2: "変換" (uni 800)  > "辺換" (uni 50)
  // With thresholds separating high / mid / low unigram log-probs.
  const std::string model_txt = R"(tree
version=v4
feature_names=ngram.lp_c mozc.la_gap

Tree=0
num_leaves=3
split_feature=0 0
threshold=-2.5 -1.8
decision_type=10 10
left_child=-1 -2
right_child=1 -3
leaf_value=-1.0 0.2 1.0
end of trees
)";

  auto t_or = JasmineTables::Open(tmp.string());
  ASSERT_TRUE(t_or.ok()) << t_or.status();
  auto m_or = LightGbmModel::Parse(model_txt);
  ASSERT_TRUE(m_or.ok()) << m_or.status();
  auto r_or = JasmineReranker::Create(t_or->get(), &*m_or);
  ASSERT_TRUE(r_or.ok()) << r_or.status();

  // Include duplicate surface "日本" at pos 0 with higher cost to verify
  // surface deduplication in ConvertNBest.
  std::vector<JasmineReranker::Word> words = {
      {0, 1, 1, "日本", 1, 1, 100},  // idx 0
      {0, 1, 1, "日本", 2, 1, 220},  // idx 1 (duplicate surface)
      {0, 1, 1, "二本", 1, 1, 140},  // idx 2
      {1, 1, 1, "語", 2, 2, 80},     // idx 3
      {1, 1, 1, "後", 2, 2, 95},     // idx 4
      {2, 2, 2, "変換", 3, 3, 90},   // idx 5
      {2, 2, 2, "辺換", 3, 3, 180},  // idx 6
  };
  auto conn = [](int32_t, int32_t) -> int32_t { return 10; };

  // 1) n_best == 0 and unreachable lattice return empty.
  EXPECT_TRUE(r_or->ConvertNBest("", 4, words, conn, 0).empty());
  EXPECT_TRUE(r_or->ConvertNBest("", 5, words, conn, 4).empty());

  // 2) Zero-extra-inference check: n_best=1 vs n_best=4 execute identical
  // LightGBM evaluations (same trace steps, same cand_total, same full_evals).
  RerankerSessionCache cache_1, cache_4;
  size_t trace_steps_1 = 0, trace_steps_4 = 0;
  auto paths_1 = r_or->ConvertNBest(
      "", 4, words, conn, 1, &cache_1,
      [&](size_t, absl::Span<const double>, size_t, absl::Span<const double>) {
        ++trace_steps_1;
      });
  auto paths_4 = r_or->ConvertNBest(
      "", 4, words, conn, 4, &cache_4,
      [&](size_t, absl::Span<const double>, size_t, absl::Span<const double>) {
        ++trace_steps_4;
      });
  EXPECT_EQ(trace_steps_1, trace_steps_4);
  EXPECT_EQ(cache_1.stats().cand_total, cache_4.stats().cand_total);
  EXPECT_EQ(cache_1.stats().full_evals, cache_4.stats().full_evals);

  // 3) Rank 1 matches ConvertPath identically.
  auto top_path = r_or->ConvertPath("", 4, words, conn);
  ASSERT_TRUE(top_path.has_value());
  ASSERT_EQ(paths_1.size(), 1u);
  EXPECT_EQ(paths_1[0].word_indices, *top_path);
  ASSERT_EQ(paths_4.size(), 4u);
  EXPECT_EQ(paths_4[0].word_indices, *top_path);

  // 4) All returned paths have unique joined surfaces and valid 1-edit order.
  auto join_surface = [&](const std::vector<int32_t>& idxs) {
    std::string s;
    for (int32_t idx : idxs) s += words[idx].surface;
    return s;
  };
  EXPECT_EQ(join_surface(paths_4[0].word_indices), "日本語変換");
  absl::flat_hash_set<std::string> seen_surfaces;
  for (size_t i = 0; i < paths_4.size(); ++i) {
    const std::string surf = join_surface(paths_4[i].word_indices);
    EXPECT_TRUE(seen_surfaces.insert(surf).second) << "Duplicate: " << surf;
    if (i >= 2) {
      // 2nd+ alternatives are sorted by ascending margin (= chosen - alt >= 0),
      // then ascending la_gap.
      const auto& prev = paths_4[i - 1];
      const auto& cur = paths_4[i];
      EXPECT_TRUE(prev.margin < cur.margin ||
                  (prev.margin == cur.margin && prev.la_gap <= cur.la_gap));
    }
  }
  // "日本後変換" (margin = 1.0 - 0.2 = 0.8) must beat "二本語変換"
  // (margin = 1.0 - (-1.0) = 2.0) and "日本語辺換" (margin = 2.0).
  EXPECT_EQ(join_surface(paths_4[1].word_indices), "日本後変換");

  // 5) ConvertDetailed with collect_decisions=true returns sorted decision
  // candidates whose top entry matches the chosen word index.
  auto detailed = r_or->ConvertDetailed("", 4, words, conn, 4,
                                        /*collect_decisions=*/true);
  ASSERT_EQ(detailed.paths.size(), 4u);
  EXPECT_EQ(detailed.paths[0].word_indices, *top_path);
  ASSERT_EQ(detailed.decisions.size(), 3u);
  for (const auto& dp : detailed.decisions) {
    ASSERT_FALSE(dp.candidates.empty());
    EXPECT_EQ(dp.candidates[0].word_index, dp.chosen_word_index);
    for (size_t k = 1; k < dp.candidates.size(); ++k) {
      EXPECT_GE(dp.candidates[k - 1].score, dp.candidates[k].score);
    }
  }

  t_or->reset();
  fs::remove_all(tmp);
}

TEST(JasmineRerankerTest, SessionCacheInvalidatesOnSameAddressNewReranker) {
  const fs::path tmp = fs::temp_directory_path() / "jasmine_mozc_aba_test";
  fs::remove_all(tmp);
  WriteMinimalPackV2(tmp, 0, 0, "none", "none");
  auto t_or = JasmineTables::Open(tmp.string());
  ASSERT_TRUE(t_or.ok()) << t_or.status();

  const std::string model_small = R"(tree
version=v4
feature_names=mozc.la_gap

Tree=0
num_leaves=2
split_feature=0
threshold=50.0
decision_type=8
left_child=-1
right_child=-2
leaf_value=1.0 -1.0
end of trees
)";
  const std::string model_large = R"(tree
version=v4
feature_names=mozc.la_gap mozc.read_len local.log_uni local.bi_prev local.bi_next ngram.lp_c

Tree=0
num_leaves=2
split_feature=5
threshold=-1.0
decision_type=10
left_child=-1
right_child=-2
leaf_value=-0.5 0.5
end of trees
)";
  auto m1 = LightGbmModel::Parse(model_small);
  auto m2 = LightGbmModel::Parse(model_large);
  ASSERT_TRUE(m1.ok()) << m1.status();
  ASSERT_TRUE(m2.ok()) << m2.status();

  std::vector<JasmineReranker::Word> words = {
      {0, 1, 1, "あ", 1, 1, 100},
      {0, 1, 1, "亜", 1, 1, 120},
      {1, 1, 1, "い", 2, 2, 80},
  };
  auto conn = [](int32_t, int32_t) -> int32_t { return 10; };

  RerankerSessionCache cache;
  std::optional<JasmineReranker> slot;
  {
    auto r1 = JasmineReranker::Create(t_or->get(), &*m1);
    ASSERT_TRUE(r1.ok()) << r1.status();
    slot.emplace(std::move(*r1));
    auto p1 = slot->ConvertPath("日本", 2, words, conn, &cache);
    ASSERT_TRUE(p1.has_value());
    EXPECT_GT(cache.total_cand_entries(), 0u);
  }
  const void* addr1 = &*slot;
  {
    // Destroy and reconstruct a reranker with more features at the exact same
    // address (`slot`). Generation ID must invalidate the shared session cache.
    auto r2 = JasmineReranker::Create(t_or->get(), &*m2);
    ASSERT_TRUE(r2.ok()) << r2.status();
    slot.emplace(std::move(*r2));
    EXPECT_EQ(addr1, static_cast<const void*>(&*slot));
    auto p_cached = slot->ConvertPath("日本", 2, words, conn, &cache);
    auto p_uncached = slot->ConvertPath("日本", 2, words, conn, nullptr);
    ASSERT_TRUE(p_cached.has_value());
    ASSERT_TRUE(p_uncached.has_value());
    EXPECT_EQ(*p_cached, *p_uncached);
  }

  t_or->reset();
  fs::remove_all(tmp);
}

}  // namespace
}  // namespace mozc::jasmine
