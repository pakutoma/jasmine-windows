// CLI tool to run C++ JasmineReranker on the exact same lattice JSONL files
// used by KkcBImeParityTest (natrand / fwajimee_homophones / ajimee / bench1000)
// and verify 1:1 parity and latency against Go / Kotlin.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "absl/flags/flag.h"
#include "absl/flags/parse.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "converter/jasmine/jasmine_reranker.h"
#include "converter/jasmine/jasmine_tables.h"
#include "converter/jasmine/lightgbm_model.h"
#include "converter/jasmine/mapped_file.h"

ABSL_FLAG(std::string, packed_dir, "",
          "Packed feature tables directory (Pack v2; required)");
ABSL_FLAG(std::string, model, "",
          "LightGBM model.txt path (defaults to <packed_dir>/model.txt)");
ABSL_FLAG(std::string, draft_dir, "",
          "Directory containing *_lattices.jsonl and connection.{json,bin} "
          "(required)");
ABSL_FLAG(std::string, sets, "natrand,fwajimee_homophones,ajimee,bench1000",
          "Comma-separated dataset names");
ABSL_FLAG(std::string, out_tsv, "", "Optional output TSV (set, id, output, us)");
ABSL_FLAG(bool, cache, true, "Enable JasmineTables thread-local TableCache");
ABSL_FLAG(int32_t, warmup, 0,
          "Optional warmup item count from first set before timing");

namespace {

using ::mozc::jasmine::AppendCodePointUtf8;
using ::mozc::jasmine::CodePointCount;
using ::mozc::jasmine::JasmineReranker;
using ::mozc::jasmine::JasmineTables;
using ::mozc::jasmine::LeftContextCache;
using ::mozc::jasmine::LightGbmModel;
using ::mozc::jasmine::MappedFile;

struct JsonCursor {
  absl::string_view s;
  size_t pos = 0;

  void SkipWs() {
    while (pos < s.size() &&
           (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r' || s[pos] == '\n')) {
      ++pos;
    }
  }

  bool Expect(char ch) {
    SkipWs();
    if (pos < s.size() && s[pos] == ch) {
      ++pos;
      return true;
    }
    return false;
  }

  bool ParseHex4(uint32_t* out) {
    if (pos + 4 > s.size()) return false;
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
      char c = s[pos++];
      v <<= 4;
      if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
      else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(10 + c - 'a');
      else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(10 + c - 'A');
      else return false;
    }
    *out = v;
    return true;
  }

  bool ParseString(std::string* out) {
    SkipWs();
    if (pos >= s.size() || s[pos] != '"') return false;
    ++pos;
    out->clear();
    while (pos < s.size()) {
      char c = s[pos++];
      if (c == '"') return true;
      if (c == '\\') {
        if (pos >= s.size()) return false;
        char e = s[pos++];
        switch (e) {
          case '"': out->push_back('"'); break;
          case '\\': out->push_back('\\'); break;
          case '/': out->push_back('/'); break;
          case 'b': out->push_back('\b'); break;
          case 'f': out->push_back('\f'); break;
          case 'n': out->push_back('\n'); break;
          case 'r': out->push_back('\r'); break;
          case 't': out->push_back('\t'); break;
          case 'u': {
            uint32_t u1 = 0;
            if (!ParseHex4(&u1)) return false;
            if (u1 >= 0xD800 && u1 <= 0xDBFF && pos + 6 <= s.size() &&
                s[pos] == '\\' && s[pos + 1] == 'u') {
              pos += 2;
              uint32_t u2 = 0;
              if (!ParseHex4(&u2)) return false;
              uint32_t cp = 0x10000u + (((u1 - 0xD800u) << 10) | (u2 - 0xDC00u));
              AppendCodePointUtf8(cp, out);
            } else {
              AppendCodePointUtf8(u1, out);
            }
            break;
          }
          default: return false;
        }
      } else {
        out->push_back(c);
      }
    }
    return false;
  }

  bool ParseInt(int32_t* out) {
    SkipWs();
    bool neg = false;
    if (pos < s.size() && s[pos] == '-') {
      neg = true;
      ++pos;
    }
    if (pos >= s.size() || s[pos] < '0' || s[pos] > '9') return false;
    int64_t v = 0;
    while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
      v = v * 10 + (s[pos++] - '0');
    }
    *out = static_cast<int32_t>(neg ? -v : v);
    return true;
  }

  bool SkipValue() {
    SkipWs();
    if (pos >= s.size()) return false;
    char c = s[pos];
    if (c == '"') {
      std::string dummy;
      return ParseString(&dummy);
    }
    if (c == '[') {
      ++pos;
      SkipWs();
      if (pos < s.size() && s[pos] == ']') {
        ++pos;
        return true;
      }
      while (true) {
        if (!SkipValue()) return false;
        SkipWs();
        if (pos >= s.size()) return false;
        if (s[pos] == ']') {
          ++pos;
          return true;
        }
        if (s[pos] != ',') return false;
        ++pos;
      }
    }
    if (c == '{') {
      ++pos;
      SkipWs();
      if (pos < s.size() && s[pos] == '}') {
        ++pos;
        return true;
      }
      while (true) {
        std::string k;
        if (!ParseString(&k) || !Expect(':') || !SkipValue()) return false;
        SkipWs();
        if (pos >= s.size()) return false;
        if (s[pos] == '}') {
          ++pos;
          return true;
        }
        if (s[pos] != ',') return false;
        ++pos;
      }
    }
    while (pos < s.size() && s[pos] != ',' && s[pos] != ']' && s[pos] != '}' &&
           s[pos] != ' ' && s[pos] != '\t' && s[pos] != '\r' && s[pos] != '\n') {
      ++pos;
    }
    return true;
  }
};

struct LatticeItem {
  std::string id;
  std::string left;
  std::string reading;
  std::vector<JasmineReranker::Word> words;
};

// Computes UTF-16 code unit length (matching Kotlin String.length used in
// draft *_lattices.jsonl).
int32_t Utf16Len(absl::string_view s) {
  int32_t n = 0;
  for (uint32_t cp : mozc::jasmine::DecodeUtf8CodePoints(s)) {
    n += (cp <= 0xFFFFu) ? 1 : 2;
  }
  return n;
}

bool ParseLatticeLine(absl::string_view line, LatticeItem* out) {
  JsonCursor cur{line, 0};
  if (!cur.Expect('{')) return false;
  while (true) {
    cur.SkipWs();
    if (cur.pos < cur.s.size() && cur.s[cur.pos] == '}') {
      ++cur.pos;
      return true;
    }
    std::string key;
    if (!cur.ParseString(&key) || !cur.Expect(':')) return false;
    if (key == "id") {
      if (!cur.ParseString(&out->id)) return false;
    } else if (key == "left") {
      if (!cur.ParseString(&out->left)) return false;
    } else if (key == "reading") {
      if (!cur.ParseString(&out->reading)) return false;
    } else if (key == "words") {
      if (!cur.Expect('[')) return false;
      cur.SkipWs();
      if (cur.pos < cur.s.size() && cur.s[cur.pos] == ']') {
        ++cur.pos;
      } else {
        while (true) {
          if (!cur.Expect('[')) return false;
          JasmineReranker::Word w;
          if (!cur.ParseString(&w.surface) || !cur.Expect(',') ||
              !cur.ParseInt(&w.start) || !cur.Expect(',') ||
              !cur.ParseInt(&w.len) || !cur.Expect(',') ||
              !cur.ParseInt(&w.lid) || !cur.Expect(',') ||
              !cur.ParseInt(&w.rid) || !cur.Expect(',') ||
              !cur.ParseInt(&w.cost)) {
            return false;
          }
          // Skip any extra fields in word array.
          while (true) {
            cur.SkipWs();
            if (cur.pos < cur.s.size() && cur.s[cur.pos] == ']') {
              ++cur.pos;
              break;
            }
            if (!cur.Expect(',') || !cur.SkipValue()) return false;
          }
          out->words.push_back(std::move(w));
          cur.SkipWs();
          if (cur.pos < cur.s.size() && cur.s[cur.pos] == ']') {
            ++cur.pos;
            break;
          }
          if (!cur.Expect(',')) return false;
        }
      }
    } else {
      if (!cur.SkipValue()) return false;
    }
    cur.SkipWs();
    if (cur.pos < cur.s.size() && cur.s[cur.pos] == ',') {
      ++cur.pos;
      continue;
    }
    if (cur.pos < cur.s.size() && cur.s[cur.pos] == '}') {
      ++cur.pos;
      return true;
    }
    return false;
  }
}

}  // namespace

int main(int argc, char** argv) {
  absl::ParseCommandLine(argc, argv);

  const std::string packed_dir = absl::GetFlag(FLAGS_packed_dir);
  std::string model_path = absl::GetFlag(FLAGS_model);
  const std::string draft_dir = absl::GetFlag(FLAGS_draft_dir);
  const std::string out_tsv = absl::GetFlag(FLAGS_out_tsv);

  if (packed_dir.empty() || draft_dir.empty()) {
    std::cerr << "Usage: jasmine_parity_main --packed_dir=<pack_dir> "
                 "--draft_dir=<draft_dir> [--model=<model.txt>] "
                 "[--sets=...] [--out_tsv=<out.tsv>]\n";
    return 1;
  }
  if (model_path.empty()) {
    model_path = absl::StrCat(packed_dir, "/model.txt");
  }

  auto t_load0 = std::chrono::steady_clock::now();
  auto tables_or = JasmineTables::Open(packed_dir);
  if (!tables_or.ok()) {
    std::cerr << "Failed to open tables: " << tables_or.status() << "\n";
    return 1;
  }
  (*tables_or)->set_cache_enabled(absl::GetFlag(FLAGS_cache));
  auto model_or = LightGbmModel::LoadFromFile(model_path);
  if (!model_or.ok()) {
    std::cerr << "Failed to load model: " << model_or.status() << "\n";
    return 1;
  }
  auto reranker_or = JasmineReranker::Create(tables_or->get(), &(*model_or));
  if (!reranker_or.ok()) {
    std::cerr << "Failed to create reranker: " << reranker_or.status() << "\n";
    return 1;
  }
  auto t_load1 = std::chrono::steady_clock::now();
  const double load_ms =
      std::chrono::duration<double, std::milli>(t_load1 - t_load0).count();
  std::cerr << "Loaded tables + model (trees=" << model_or->tree_count()
            << ", cols=" << model_or->feature_names().size() << ") in "
            << load_ms << " ms\n";

  // Load connection matrix.
  int conn_size = 0;
  {
    std::ifstream ifs(absl::StrCat(draft_dir, "/connection.json"));
    if (!ifs.good()) {
      std::cerr << "Failed to open connection.json in " << draft_dir << "\n";
      return 1;
    }
    std::string content((std::istreambuf_iterator<char>(ifs)),
                        std::istreambuf_iterator<char>());
    for (char c : content) {
      if (c >= '0' && c <= '9') conn_size = conn_size * 10 + (c - '0');
    }
  }
  auto conn_file_or = MappedFile::Open(absl::StrCat(draft_dir, "/connection.bin"));
  if (!conn_file_or.ok()) {
    std::cerr << "Failed to open connection.bin: " << conn_file_or.status()
              << "\n";
    return 1;
  }
  const int32_t* conn_data =
      reinterpret_cast<const int32_t*>(conn_file_or->data());
  auto conn_fn = [conn_data, conn_size](int32_t r, int32_t l) -> int32_t {
    return conn_data[static_cast<size_t>(r) * conn_size + l];
  };

  std::ofstream tsv;
  if (!out_tsv.empty()) {
    tsv.open(out_tsv, std::ios::binary);
    if (!tsv.good()) {
      std::cerr << "Failed to open out_tsv: " << out_tsv << "\n";
      return 1;
    }
  }

  LeftContextCache cache;
  const int32_t warmup_n = absl::GetFlag(FLAGS_warmup);
  bool warmed = (warmup_n <= 0);
  for (absl::string_view set_sv :
       absl::StrSplit(absl::GetFlag(FLAGS_sets), ',', absl::SkipEmpty())) {
    const std::string set_name(set_sv);
    const std::string path =
        absl::StrCat(draft_dir, "/", set_name, "_lattices.jsonl");
    if (!warmed) {
      warmed = true;
      std::ifstream wifs(path);
      std::string wline;
      int32_t wi = 0;
      while (wi < warmup_n && std::getline(wifs, wline)) {
        if (!wline.empty() && wline.back() == '\r') wline.pop_back();
        if (wline.empty()) continue;
        LatticeItem witem;
        if (ParseLatticeLine(wline, &witem)) {
          reranker_or->ConvertToString(witem.left, Utf16Len(witem.reading),
                                       witem.words, conn_fn, &cache);
        }
        ++wi;
      }
      cache = LeftContextCache{};
    }
    std::ifstream ifs(path);
    if (!ifs.good()) {
      std::cerr << "Failed to open " << path << "\n";
      return 1;
    }
    std::string line;
    size_t count = 0;
    double total_ms = 0.0;
    std::vector<double> lat_ms;
    while (std::getline(ifs, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.empty()) continue;
      LatticeItem item;
      if (!ParseLatticeLine(line, &item)) {
        std::cerr << "JSON parse error in " << path << " line " << (count + 1)
                  << "\n";
        return 1;
      }
      auto t0 = std::chrono::steady_clock::now();
      auto res = reranker_or->ConvertToString(
          item.left, Utf16Len(item.reading), item.words, conn_fn, &cache);
      auto t1 = std::chrono::steady_clock::now();
      const double ms =
          std::chrono::duration<double, std::milli>(t1 - t0).count();
      total_ms += ms;
      lat_ms.push_back(ms);
      const std::string& out = res.has_value() ? *res : item.reading;
      if (tsv.is_open()) {
        tsv << set_name << "\t" << item.id << "\t" << out << "\t"
            << static_cast<int64_t>(ms * 1000.0) << "\n";
      }
      ++count;
    }
    std::sort(lat_ms.begin(), lat_ms.end());
    double p50 = lat_ms.empty() ? 0.0 : lat_ms[lat_ms.size() / 2];
    double p95 = lat_ms.empty() ? 0.0 : lat_ms[(lat_ms.size() * 95) / 100];
    std::fprintf(stderr,
                 "[%s] n=%zu mean=%.2fms p50=%.2fms p95=%.2fms total=%.2fs\n",
                 set_name.c_str(), count,
                 count > 0 ? total_ms / static_cast<double>(count) : 0.0, p50,
                 p95, total_ms / 1000.0);
  }
  return 0;
}
