// End-to-end evaluation CLI running the real Mozc Engine (Converter /
// ImmutableConverter + full dictionary + rewriters) against the 4 Jasmine
// benchmark datasets (natrand, fwajimee_homophones, ajimee, bench1000).
//
// Controls Jasmine via flags (or env vars in this testonly eval CLI):
//   --jasmine_data_dir=off            -> pure Mozc (baseline; verify jasmine=OFF)
//   --jasmine_data_dir=<packed_dir>   -> Jasmine reranking enabled
//   --jasmine_model_path=<model.txt>  -> override model file

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/flags/flag.h"
#include "absl/log/check.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "base/init_mozc.h"
#include "base/system_util.h"
#include "config/config_handler.h"
#include "converter/converter_interface.h"
#include "converter/immutable_converter.h"
#include "converter/jasmine/jasmine_engine.h"
#include "converter/jasmine/jasmine_tables.h"
#include "converter/segments.h"
#include "data_manager/data_manager.h"
#include "engine/engine.h"
#include "protocol/commands.pb.h"
#include "protocol/config.pb.h"
#include "request/conversion_request.h"

ABSL_FLAG(std::string, engine_data_path, "bazel-bin/data_manager/oss/mozc.data",
          "Path to mozc.data");
ABSL_FLAG(std::string, draft_dir, "",
          "Directory containing *_lattices.jsonl (required)");
ABSL_FLAG(std::string, sets, "natrand,fwajimee_homophones,ajimee,bench1000",
          "Comma-separated dataset names");
ABSL_FLAG(std::string, out_tsv, "", "Optional output TSV (set, id, output, us)");
ABSL_FLAG(std::string, user_profile_dir, "",
          "Isolated user profile directory (avoids user history pollution)");
ABSL_FLAG(bool, immutable_only, false,
          "If true, invoke ImmutableConverter::Convert directly without rewriters");
ABSL_FLAG(int32_t, max_conversion_candidates_size, 200,
          "Max conversion candidates per segment");
ABSL_FLAG(std::string, jasmine_data_dir, "",
          "Pack directory for Jasmine evaluation, or 'off' to disable "
          "(falls back to JASMINE_DATA_DIR env var if unset)");
ABSL_FLAG(std::string, jasmine_model_path, "",
          "Optional LightGBM model file override for Jasmine evaluation "
          "(falls back to JASMINE_MODEL_PATH env var if unset)");

namespace {

using ::mozc::jasmine::AppendCodePointUtf8;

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

struct EvalItem {
  std::string id;
  std::string left;
  std::string reading;
};

bool ParseEvalLine(absl::string_view line, EvalItem* out) {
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

std::string SegmentsToTopString(const mozc::Segments& segments) {
  std::string out;
  for (const mozc::Segment& seg : segments.conversion_segments()) {
    if (seg.candidates_size() > 0) {
      out.append(seg.candidate(0).value);
    } else {
      out.append(seg.key());
    }
  }
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  mozc::InitMozc(argv[0], &argc, &argv);

  const std::string draft_dir = absl::GetFlag(FLAGS_draft_dir);
  if (draft_dir.empty()) {
    std::cerr << "Usage: jasmine_mozc_eval_main --draft_dir=<draft_dir> "
                 "[--engine_data_path=<mozc.data>] [--sets=...] "
                 "[--out_tsv=<out.tsv>]\n";
    return 1;
  }

  if (!absl::GetFlag(FLAGS_user_profile_dir).empty()) {
    mozc::SystemUtil::SetUserProfileDirectory(
        absl::GetFlag(FLAGS_user_profile_dir));
  }

  std::string jasmine_dir = absl::GetFlag(FLAGS_jasmine_data_dir);
  if (jasmine_dir.empty()) {
    if (const char* env_dir = std::getenv("JASMINE_DATA_DIR")) {
      jasmine_dir = env_dir;
    }
  }
  std::string jasmine_model = absl::GetFlag(FLAGS_jasmine_model_path);
  if (jasmine_model.empty()) {
    if (const char* env_model = std::getenv("JASMINE_MODEL_PATH")) {
      jasmine_model = env_model;
    }
  }
  if (!jasmine_dir.empty()) {
    const std::string lower = absl::AsciiStrToLower(jasmine_dir);
    if (lower == "0" || lower == "off" || lower == "false" || lower == "none") {
      mozc::jasmine::JasmineEngine::Default()->DisableForTesting();
    } else {
      mozc::jasmine::JasmineEngine::Default()->ConfigureForTesting(
          jasmine_dir, jasmine_model);
    }
  }

  const std::string data_path = absl::GetFlag(FLAGS_engine_data_path);
  auto dm_or = mozc::DataManager::CreateFromFile(data_path);
  CHECK_OK(dm_or) << "Failed to load mozc.data: " << data_path;

  auto engine_or = mozc::Engine::CreateEngine(*std::move(dm_or));
  CHECK_OK(engine_or);
  std::unique_ptr<mozc::Engine> engine = *std::move(engine_or);
  auto converter = engine->GetConverter();

  const bool immutable_only = absl::GetFlag(FLAGS_immutable_only);
  std::unique_ptr<mozc::ImmutableConverter> immutable_converter;
  if (immutable_only) {
    immutable_converter =
        std::make_unique<mozc::ImmutableConverter>(engine->GetModulesForTesting());
  }

  // Trigger JasmineEngine load upfront so startup time isn't billed to item #0.
  auto t_j0 = std::chrono::steady_clock::now();
  const bool jasmine_on = mozc::jasmine::JasmineEngine::Default()->IsAvailable();
  auto t_j1 = std::chrono::steady_clock::now();
  std::fprintf(stderr, "Engine ready: data=%s mode=%s jasmine=%s (%.1f ms)\n",
               data_path.c_str(), immutable_only ? "immutable" : "full",
               jasmine_on ? "ON" : "OFF",
               std::chrono::duration<double, std::milli>(t_j1 - t_j0).count());

  mozc::config::Config config = mozc::config::ConfigHandler::DefaultConfig();
  config.set_incognito_mode(true);  // Prevent cross-item user history learning.
  mozc::commands::Request request;

  const std::string out_tsv = absl::GetFlag(FLAGS_out_tsv);
  std::ofstream tsv;
  if (!out_tsv.empty()) {
    tsv.open(out_tsv, std::ios::binary);
    CHECK(tsv.good()) << "Failed to open out_tsv: " << out_tsv;
  }

  const int32_t max_cands = absl::GetFlag(FLAGS_max_conversion_candidates_size);

  for (absl::string_view set_sv :
       absl::StrSplit(absl::GetFlag(FLAGS_sets), ',', absl::SkipEmpty())) {
    const std::string set_name(set_sv);
    const std::string path =
        absl::StrCat(draft_dir, "/", set_name, "_lattices.jsonl");
    std::ifstream ifs(path);
    CHECK(ifs.good()) << "Failed to open " << path;

    std::string line;
    size_t count = 0;
    double total_ms = 0.0;
    std::vector<double> lat_ms;
    while (std::getline(ifs, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.empty()) continue;
      EvalItem item;
      CHECK(ParseEvalLine(line, &item))
          << "JSON parse error in " << path << " line " << (count + 1);

      mozc::Segments segments;
      mozc::commands::Context context;
      if (!item.left.empty()) {
        context.set_preceding_text(item.left);
      }

      mozc::ConversionRequest::Options options = {
          .request_type = mozc::ConversionRequest::CONVERSION,
          .max_conversion_candidates_size = max_cands,
          .create_partial_candidates = false,
      };
      const mozc::ConversionRequest conv_req =
          mozc::ConversionRequestBuilder()
              .SetRequestView(request)
              .SetConfigView(config)
              .SetContextView(context)
              .SetKey(item.reading)
              .SetOptions(options)
              .Build();

      auto t0 = std::chrono::steady_clock::now();
      bool ok = false;
      if (immutable_only) {
        segments.InitForConvert(item.reading);
        segments.set_preceding_text(item.left);
        ok = immutable_converter->Convert(conv_req.options(), &segments);
      } else {
        ok = converter->StartConversion(conv_req, &segments);
      }
      auto t1 = std::chrono::steady_clock::now();

      const double ms =
          std::chrono::duration<double, std::milli>(t1 - t0).count();
      total_ms += ms;
      lat_ms.push_back(ms);
      const std::string out =
          ok ? SegmentsToTopString(segments) : item.reading;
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
