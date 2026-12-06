#include "converter/jasmine/jasmine_engine.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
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
#include <knownfolders.h>
#include <objbase.h>
#include <shlobj.h>
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#endif

namespace mozc::jasmine {
namespace {

namespace fs = std::filesystem;

#ifdef _WIN32
std::wstring Utf8ToWide(absl::string_view utf8) {
  if (utf8.empty()) return {};
  int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(),
                                   static_cast<int>(utf8.size()), nullptr, 0);
  if (needed <= 0) return {};
  std::wstring out(static_cast<size_t>(needed), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                      out.data(), needed);
  return out;
}

std::string WideToUtf8(std::wstring_view wide) {
  if (wide.empty()) return {};
  int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(),
                                   static_cast<int>(wide.size()), nullptr, 0,
                                   nullptr, nullptr);
  if (needed <= 0) return {};
  std::string out(static_cast<size_t>(needed), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                      out.data(), needed, nullptr, nullptr);
  return out;
}

std::wstring GetKnownLocalAppDataWide() {
  wchar_t* raw_path = nullptr;
  HRESULT hr =
      SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw_path);
  if (FAILED(hr) || raw_path == nullptr) {
    if (raw_path != nullptr) CoTaskMemFree(raw_path);
    return {};
  }
  std::wstring out(raw_path);
  CoTaskMemFree(raw_path);
  while (!out.empty() && (out.back() == L'\\' || out.back() == L'/')) {
    out.pop_back();
  }
  return out;
}

bool IsFixedLocalDrive(const std::wstring& wpath) {
  if (wpath.size() < 3 || wpath[1] != L':' ||
      (wpath[2] != L'\\' && wpath[2] != L'/')) {
    return false;
  }
  std::wstring root;
  root.push_back(wpath[0]);
  root.append(L":\\");
  return GetDriveTypeW(root.c_str()) == DRIVE_FIXED;
}

bool HasReparsePointAttribute(const std::wstring& wpath) {
  DWORD attrs = GetFileAttributesW(wpath.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES) {
    return false;
  }
  return (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

bool ContainsNoReparsePointChain(const std::wstring& base_dir,
                                 const std::vector<std::wstring>& rel_parts) {
  if (HasReparsePointAttribute(base_dir)) return false;
  std::wstring cur = base_dir;
  for (const auto& part : rel_parts) {
    cur += L"\\" + part;
    if (HasReparsePointAttribute(cur)) return false;
  }
  return true;
}

std::wstring StripExtendedPrefix(std::wstring s) {
  if (s.rfind(L"\\\\?\\", 0) == 0) {
    return s.substr(4);
  }
  return s;
}

std::wstring GetFinalPathNormalized(const std::wstring& path) {
  HANDLE h = CreateFileW(
      path.c_str(), 0,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (h == INVALID_HANDLE_VALUE) return {};
  wchar_t buf[4096];
  DWORD len = GetFinalPathNameByHandleW(
      h, buf, static_cast<DWORD>(std::size(buf)),
      FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  CloseHandle(h);
  if (len == 0 || len >= std::size(buf)) return {};
  std::wstring actual = StripExtendedPrefix(std::wstring(buf, len));
  while (!actual.empty() && (actual.back() == L'\\' || actual.back() == L'/')) {
    actual.pop_back();
  }
  return actual;
}

bool VerifyPackFinalPathUnderLocalAppData(const std::wstring& wlocal,
                                          const std::wstring& matched_tier,
                                          const std::wstring& dir_path) {
  std::wstring final_local = GetFinalPathNormalized(wlocal);
  std::wstring final_dir = GetFinalPathNormalized(dir_path);
  if (final_local.empty() || final_dir.empty()) return false;
  if (!IsFixedLocalDrive(final_dir)) return false;
  std::wstring expected = final_local + L"\\Jasmine\\packs\\" + matched_tier;
  return CompareStringOrdinal(final_dir.c_str(),
                              static_cast<int>(final_dir.size()),
                              expected.c_str(),
                              static_cast<int>(expected.size()),
                              TRUE) == CSTR_EQUAL;
}

std::string NormalizePathSlashesLower(absl::string_view p) {
  std::string out(p);
  std::replace(out.begin(), out.end(), '\\', '/');
  while (out.size() > 1 && out.back() == '/') {
    if (out.size() == 3 && out[1] == ':') break;
    out.pop_back();
  }
  return absl::AsciiStrToLower(out);
}
#endif  // _WIN32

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

void JasmineEngine::ConfigureForTesting(std::string data_dir,
                                        std::string model_path) {
  absl::MutexLock lock(mu_);
  if (data_dir.empty()) {
    override_mode_ = OverrideMode::kDisabled;
    override_data_dir_.clear();
    override_model_path_.clear();
  } else {
    override_mode_ = OverrideMode::kExplicitPath;
    override_data_dir_ = std::move(data_dir);
    override_model_path_ = std::move(model_path);
  }
}

void JasmineEngine::DisableForTesting() {
  absl::MutexLock lock(mu_);
  override_mode_ = OverrideMode::kDisabled;
  override_data_dir_.clear();
  override_model_path_.clear();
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

bool JasmineEngine::LoadConfiguredData(const OverrideConfig& override_cfg,
                                       const std::atomic<bool>* cancel) {
  if (IsCanceled(cancel)) {
    LOG(INFO) << "JasmineEngine load canceled before starting";
    return false;
  }

  if (override_cfg.mode == OverrideMode::kDisabled) {
    LOG(INFO) << "JasmineEngine disabled for testing";
    return false;
  }

  if (override_cfg.mode == OverrideMode::kExplicitPath) {
    const std::string& explicit_dir = override_cfg.data_dir;
    std::string resolved_model =
        override_cfg.model_path.empty() ? JoinPath(explicit_dir, "model.txt")
                                        : override_cfg.model_path;
    const std::string meta_path = JoinPath(explicit_dir, "meta.txt");
    if (!FileExistsUtf8(meta_path) || !FileExistsUtf8(resolved_model)) {
      return false;
    }
    if (auto st = LoadFrom(explicit_dir, resolved_model, cancel); st.ok()) {
      return true;
    } else if (absl::IsCancelled(st)) {
      LOG(INFO) << "JasmineEngine load canceled while loading from "
                << explicit_dir;
      return false;
    } else {
      LOG(ERROR) << "JasmineEngine failed to load from " << explicit_dir << ": "
                 << st;
      return false;
    }
  }

#ifdef _WIN32
  // Production Windows discovery: resolve LocalAppData via Win32 Known Folder
  // API (never via environment variables) and restrict data loading strictly
  // to `<LocalAppData>\Jasmine\packs\{1GB,5GB,10GB}` on a fixed local drive
  // without reparse points.
  const std::wstring wlocal = GetKnownLocalAppDataWide();
  if (wlocal.empty() || !IsFixedLocalDrive(wlocal)) {
    LOG(WARNING) << "JasmineEngine: unable to resolve fixed LocalAppData path";
    return false;
  }
  if (!ContainsNoReparsePointChain(
          wlocal, {L"Jasmine", L"kkc_b", L"jasmine_paths.txt"})) {
    LOG(WARNING) << "JasmineEngine: refusing config path with reparse point";
    return false;
  }
  const std::string local_utf8 = WideToUtf8(wlocal);
  const std::string cfg_path =
      JoinPath(local_utf8, "Jasmine\\kkc_b\\jasmine_paths.txt");
  if (!FileExistsUtf8(cfg_path)) {
    return false;
  }

  std::string configured_dir;
  std::string ignored_model_path;
  if (!ReadPathsConfig(cfg_path, &configured_dir, &ignored_model_path)) {
    return false;
  }
  if (IsCanceled(cancel)) {
    LOG(INFO) << "JasmineEngine load canceled";
    return false;
  }

  const std::string configured_norm = NormalizePathSlashesLower(configured_dir);
  std::wstring matched_tier;
  std::wstring expected_dir_w;
  for (const wchar_t* tier : {L"1GB", L"5GB", L"10GB"}) {
    std::wstring candidate_w = wlocal + L"\\Jasmine\\packs\\" + tier;
    if (configured_norm == NormalizePathSlashesLower(WideToUtf8(candidate_w))) {
      matched_tier = tier;
      expected_dir_w = std::move(candidate_w);
      break;
    }
  }
  if (matched_tier.empty()) {
    LOG(WARNING) << "JasmineEngine: refusing data_dir outside allowed packs "
                    "root: "
                 << configured_dir;
    return false;
  }
  if (!ContainsNoReparsePointChain(wlocal,
                                   {L"Jasmine", L"packs", matched_tier}) ||
      !VerifyPackFinalPathUnderLocalAppData(wlocal, matched_tier,
                                            expected_dir_w)) {
    LOG(WARNING) << "JasmineEngine: refusing pack dir with reparse point or "
                    "mismatched final path";
    return false;
  }

  const std::string resolved_dir = WideToUtf8(expected_dir_w);
  const std::string resolved_model = JoinPath(resolved_dir, "model.txt");
  const std::string meta_path = JoinPath(resolved_dir, "meta.txt");
  if (HasReparsePointAttribute(Utf8ToWide(meta_path)) ||
      HasReparsePointAttribute(Utf8ToWide(resolved_model))) {
    LOG(WARNING) << "JasmineEngine: refusing reparse point for pack files";
    return false;
  }
  if (!FileExistsUtf8(meta_path) || !FileExistsUtf8(resolved_model)) {
    return false;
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
    return false;
  }
#else
  const char* home_env = std::getenv("HOME");
  if (home_env == nullptr || *home_env == '\0') {
    return false;
  }
  const std::string dir = JoinPath(home_env, ".local/share/jasmine/kkc_b");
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
  if (resolved_model.empty()) {
    resolved_model = JoinPath(resolved_dir, "model.txt");
  }
  const std::string meta_path = JoinPath(resolved_dir, "meta.txt");
  if (!FileExistsUtf8(meta_path) || !FileExistsUtf8(resolved_model)) {
    return false;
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
    return false;
  }
#endif
}

absl::AnyInvocable<void() &&> JasmineEngine::PrepareBackgroundLoad() {
  absl::MutexLock lock(mu_);
  if (state_.load(std::memory_order_relaxed) != LoadState::kLazy) return {};
  OverrideConfig override_cfg{override_mode_, override_data_dir_,
                              override_model_path_};
  state_.store(LoadState::kLoading, std::memory_order_release);
  return [this, cfg = std::move(override_cfg)] {
    const bool loaded = !load_canceled_.load(std::memory_order_acquire) &&
                        LoadConfiguredData(cfg, &load_canceled_);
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
      OverrideConfig override_cfg{override_mode_, override_data_dir_,
                                  override_model_path_};
      state = LoadConfiguredData(override_cfg, /*cancel=*/nullptr)
                  ? LoadState::kReady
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
