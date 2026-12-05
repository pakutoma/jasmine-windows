#include "converter/jasmine/jasmine_engine.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/ascii.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace mozc::jasmine {
namespace {

namespace fs = std::filesystem;

std::string GetEnvUtf8(const char* name) {
#ifdef _WIN32
  std::wstring wname;
  for (const char* p = name; *p; ++p) wname.push_back(static_cast<wchar_t>(*p));
  DWORD n = GetEnvironmentVariableW(wname.c_str(), nullptr, 0);
  if (n == 0) return {};
  std::wstring wval(n, L'\0');
  DWORD got = GetEnvironmentVariableW(wname.c_str(), wval.data(), n);
  if (got == 0) return {};
  wval.resize(got);
  int needed = WideCharToMultiByte(CP_UTF8, 0, wval.data(),
                                   static_cast<int>(wval.size()), nullptr, 0,
                                   nullptr, nullptr);
  if (needed <= 0) return {};
  std::string out(static_cast<size_t>(needed), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wval.data(), static_cast<int>(wval.size()),
                      out.data(), needed, nullptr, nullptr);
  return out;
#else
  const char* v = std::getenv(name);
  return v ? std::string(v) : std::string();
#endif
}

std::string ExecutableDirUtf8() {
#ifdef _WIN32
  wchar_t buf[MAX_PATH * 4];
  DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
  if (len == 0 || len >= std::size(buf)) return {};
  fs::path p(std::wstring(buf, len));
  auto u8 = p.parent_path().u8string();
  return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
#else
  return {};
#endif
}

bool FileExistsUtf8(const std::string& path) {
  std::error_code ec;
  return fs::is_regular_file(fs::u8path(path), ec);
}

std::string JoinPath(absl::string_view dir, absl::string_view name) {
  if (dir.empty()) return std::string(name);
  char back = dir.back();
  if (back == '/' || back == '\\') return absl::StrCat(dir, name);
  return absl::StrCat(dir, "/", name);
}

bool IsExplicitDisable(absl::string_view val) {
  std::string low = absl::AsciiStrToLower(val);
  return low == "0" || low == "off" || low == "false" || low == "none";
}

std::string TailCodePoints(absl::string_view s, size_t max_cps) {
  auto cps = DecodeUtf8CodePoints(s);
  if (cps.size() <= max_cps) return std::string(s);
  return SliceCodePointsUtf8(cps, cps.size() - max_cps, max_cps);
}

bool ReadPathsConfig(const std::string& config_path, std::string* data_dir,
                     std::string* model_path) {
  std::ifstream ifs(fs::u8path(config_path));
  if (!ifs.good()) return false;
  std::string line;
  while (std::getline(ifs, line)) {
    absl::string_view sv = absl::StripAsciiWhitespace(line);
    if (sv.empty() || sv[0] == '#') continue;
    if (absl::ConsumePrefix(&sv, "data_dir=")) {
      *data_dir = std::string(absl::StripAsciiWhitespace(sv));
    } else if (absl::ConsumePrefix(&sv, "model_path=")) {
      *model_path = std::string(absl::StripAsciiWhitespace(sv));
    }
  }
  return !data_dir->empty();
}

bool IsCanceled(const std::atomic<bool>* cancel) {
  return cancel != nullptr && cancel->load(std::memory_order_acquire);
}

std::atomic<JasmineEngine*>& DefaultOverrideSlot() {
  static auto* slot = new std::atomic<JasmineEngine*>(nullptr);
  return *slot;
}

}  // namespace

JasmineEngine* JasmineEngine::Default() {
  if (JasmineEngine* ov =
          DefaultOverrideSlot().load(std::memory_order_acquire);
      ov != nullptr) {
    return ov;
  }
  static auto* instance = new JasmineEngine();
  return instance;
}

void JasmineEngine::SetDefaultForTesting(JasmineEngine* override_engine) {
  DefaultOverrideSlot().store(override_engine, std::memory_order_release);
}

absl::StatusOr<std::unique_ptr<JasmineEngine>> JasmineEngine::Create(
    absl::string_view data_dir, absl::string_view model_path) {
  auto eng = std::make_unique<JasmineEngine>();
  if (auto st = eng->LoadFrom(data_dir, model_path); !st.ok()) {
    return st;
  }
  eng->state_.store(LoadState::kReady, std::memory_order_release);
  return eng;
}

absl::Status JasmineEngine::LoadFrom(absl::string_view data_dir,
                                     absl::string_view model_path,
                                     const std::atomic<bool>* cancel) {
  if (IsCanceled(cancel)) {
    return absl::CancelledError("JasmineEngine load canceled");
  }
  std::string mpath = model_path.empty() ? JoinPath(data_dir, "model.txt")
                                         : std::string(model_path);
  auto t_or = JasmineTables::Open(data_dir, cancel);
  if (!t_or.ok()) return t_or.status();
  if (IsCanceled(cancel)) {
    return absl::CancelledError("JasmineEngine load canceled");
  }
  auto m_or = LightGbmModel::LoadFromFile(mpath, cancel);
  if (!m_or.ok()) return m_or.status();
  if (IsCanceled(cancel)) {
    return absl::CancelledError("JasmineEngine load canceled");
  }
  auto model_ptr = std::make_unique<LightGbmModel>(std::move(*m_or));
  auto r_or = JasmineReranker::Create(t_or->get(), model_ptr.get());
  if (!r_or.ok()) return r_or.status();
  if (IsCanceled(cancel)) {
    return absl::CancelledError("JasmineEngine load canceled");
  }

  tables_ = std::move(*t_or);
  model_ = std::move(model_ptr);
  reranker_ = std::make_unique<JasmineReranker>(std::move(*r_or));
  loaded_data_dir_.assign(data_dir.data(), data_dir.size());
  loaded_model_path_ = std::move(mpath);
  LOG(INFO) << "JasmineEngine loaded: dir=" << loaded_data_dir_
            << " model=" << loaded_model_path_
            << " trees=" << model_->tree_count()
            << " cols=" << model_->feature_names().size();
  return absl::OkStatus();
}

bool JasmineEngine::LoadConfiguredData(const std::atomic<bool>* cancel) {
  if (IsCanceled(cancel)) {
    LOG(INFO) << "JasmineEngine load canceled before starting";
    return false;
  }
  const std::string env_dir = GetEnvUtf8("JASMINE_DATA_DIR");
  if (!env_dir.empty() && IsExplicitDisable(env_dir)) {
    LOG(INFO) << "JasmineEngine disabled via JASMINE_DATA_DIR=" << env_dir;
    return false;
  }
  const std::string env_model = GetEnvUtf8("JASMINE_MODEL_PATH");

  std::vector<std::string> candidates;
  if (!env_dir.empty()) {
    candidates.push_back(env_dir);
  }
#ifdef _WIN32
  const std::string local_app_data = GetEnvUtf8("LOCALAPPDATA");
  if (!local_app_data.empty()) {
    candidates.push_back(JoinPath(local_app_data, "Jasmine/kkc_b"));
  }
  const std::string exe_dir = ExecutableDirUtf8();
  if (!exe_dir.empty()) {
    candidates.push_back(JoinPath(exe_dir, "kkc_b"));
  }
#else
  const std::string home = GetEnvUtf8("HOME");
  if (!home.empty()) {
    candidates.push_back(JoinPath(home, ".local/share/jasmine/kkc_b"));
  }
#endif

  for (const auto& dir : candidates) {
    if (IsCanceled(cancel)) {
      LOG(INFO) << "JasmineEngine load canceled";
      return false;
    }
    std::string resolved_dir = dir;
    std::string resolved_model;
    const std::string cfg_path = JoinPath(dir, "jasmine_paths.txt");
    if (FileExistsUtf8(cfg_path)) {
      ReadPathsConfig(cfg_path, &resolved_dir, &resolved_model);
    }
    if (IsCanceled(cancel)) {
      LOG(INFO) << "JasmineEngine load canceled";
      return false;
    }
    if (!env_model.empty()) {
      resolved_model = env_model;
    } else if (resolved_model.empty()) {
      resolved_model = JoinPath(resolved_dir, "model.txt");
    }
    const std::string meta_path = JoinPath(resolved_dir, "meta.txt");
    if (!FileExistsUtf8(meta_path) || !FileExistsUtf8(resolved_model)) {
      continue;
    }
    if (auto st = LoadFrom(resolved_dir, resolved_model, cancel); st.ok()) {
      return true;
    } else if (absl::IsCancelled(st)) {
      LOG(INFO) << "JasmineEngine load canceled while loading from "
                << resolved_dir;
      return false;
    } else {
      LOG(ERROR) << "JasmineEngine failed to load from " << resolved_dir << ": "
                 << st;
    }
  }
  return false;
}

absl::AnyInvocable<void() &&> JasmineEngine::PrepareBackgroundLoad() {
  absl::MutexLock lock(mu_);
  if (state_.load(std::memory_order_relaxed) != LoadState::kLazy) return {};
  state_.store(LoadState::kLoading, std::memory_order_release);
  return [this] {
    const bool loaded = !load_canceled_.load(std::memory_order_acquire) &&
                        LoadConfiguredData(&load_canceled_);
    if (loaded && !load_canceled_.load(std::memory_order_acquire)) {
      state_.store(LoadState::kPrepared, std::memory_order_release);
      return;
    }
    reranker_.reset();
    model_.reset();
    tables_.reset();
    loaded_data_dir_.clear();
    loaded_model_path_.clear();
    state_.store(LoadState::kUnavailable, std::memory_order_release);
  };
}

void JasmineEngine::CancelBackgroundLoad() {
  load_canceled_.store(true, std::memory_order_release);
}

JasmineEngine::BackgroundLoad JasmineEngine::StartBackgroundLoad() {
  auto load = PrepareBackgroundLoad();
  return load ? BackgroundLoad(this, Thread(std::move(load)))
              : BackgroundLoad();
}

void JasmineEngine::ActivateIfPrepared() {
  // Only the request dispatcher publishes the completed engine. All nested
  // predictions/conversions within one command then see the same state.
  if (load_canceled_.load(std::memory_order_acquire)) return;
  if (state_.load(std::memory_order_acquire) == LoadState::kPrepared) {
    state_.store(LoadState::kReady, std::memory_order_release);
  }
}

bool JasmineEngine::IsAvailable() {
  LoadState state = state_.load(std::memory_order_acquire);
  if (state == LoadState::kLazy) {
    absl::MutexLock lock(mu_);
    state = state_.load(std::memory_order_acquire);
    if (state == LoadState::kLazy) {
      state = LoadConfiguredData(/*cancel=*/nullptr) ? LoadState::kReady
                                                     : LoadState::kUnavailable;
      state_.store(state, std::memory_order_release);
    }
  }
  return state == LoadState::kReady;
}

namespace {
struct ThreadLocalCacheState {
  RerankerSessionCache cache;
  uint64_t seen_epoch = 0;
};

ThreadLocalCacheState& ThreadLocalSessionState() {
  thread_local ThreadLocalCacheState state;
  return state;
}

RerankerSessionCache& SyncThreadLocalCache(uint64_t current_epoch) {
  auto& state = ThreadLocalSessionState();
  if (state.seen_epoch != current_epoch) {
    state.cache.ClearDecisionCache();
    state.seen_epoch = current_epoch;
  }
  return state.cache;
}
}  // namespace

std::optional<std::vector<int32_t>> JasmineEngine::ConvertPath(
    absl::string_view left_context, int32_t reading_span_len,
    absl::Span<const JasmineReranker::Word> words,
    const JasmineReranker::ConnectionCostFn& connection) {
  if (!IsAvailable()) return std::nullopt;
  const std::string left_trimmed =
      TailCodePoints(left_context, kMaxLeftContextCodePoints);
  auto& cache =
      SyncThreadLocalCache(cache_epoch_.load(std::memory_order_acquire));
  return reranker_->ConvertPath(left_trimmed, reading_span_len, words,
                                connection, &cache);
}

std::vector<JasmineReranker::NBestPath> JasmineEngine::ConvertNBest(
    absl::string_view left_context, int32_t reading_span_len,
    absl::Span<const JasmineReranker::Word> words,
    const JasmineReranker::ConnectionCostFn& connection, size_t n_best) {
  if (!IsAvailable() || n_best == 0) return {};
  const std::string left_trimmed =
      TailCodePoints(left_context, kMaxLeftContextCodePoints);
  auto& cache =
      SyncThreadLocalCache(cache_epoch_.load(std::memory_order_acquire));
  return reranker_->ConvertNBest(left_trimmed, reading_span_len, words,
                                 connection, n_best, &cache);
}

JasmineReranker::ConversionResult JasmineEngine::ConvertDetailed(
    absl::string_view left_context, int32_t reading_span_len,
    absl::Span<const JasmineReranker::Word> words,
    const JasmineReranker::ConnectionCostFn& connection, size_t n_best,
    bool collect_decisions) {
  if (!IsAvailable() || n_best == 0) return {};
  const std::string left_trimmed =
      TailCodePoints(left_context, kMaxLeftContextCodePoints);
  auto& cache =
      SyncThreadLocalCache(cache_epoch_.load(std::memory_order_acquire));
  return reranker_->ConvertDetailed(left_trimmed, reading_span_len, words,
                                    connection, n_best, collect_decisions,
                                    &cache);
}

void JasmineEngine::ClearCache() {
  const uint64_t next_epoch =
      cache_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
  auto& state = ThreadLocalSessionState();
  state.cache.ClearDecisionCache();
  state.seen_epoch = next_epoch;
}

}  // namespace mozc::jasmine
