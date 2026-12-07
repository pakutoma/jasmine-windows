#ifndef MOZC_CONVERTER_JASMINE_JASMINE_ENGINE_H_
#define MOZC_CONVERTER_JASMINE_JASMINE_ENGINE_H_

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/functional/any_invocable.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "base/thread.h"
#include "converter/jasmine/jasmine_reranker.h"
#include "converter/jasmine/jasmine_tables.h"
#include "converter/jasmine/lightgbm_model.h"

namespace mozc::jasmine {

// Thread-safe runtime wrapper managing lazy loading and shared mmap tables for
// Jasmine conversion inside mozc_server / CLI tools.
class JasmineEngine {
 public:
  static constexpr size_t kMaxReadingCodePoints = 100;
  static constexpr size_t kMaxLeftContextCodePoints = 100;

  JasmineEngine() = default;

  // Process-wide singleton using environment/default data directory discovery.
  static JasmineEngine* Default();

  // Overrides Default() for unit tests (pass nullptr to restore).
  static void SetDefaultForTesting(JasmineEngine* override_engine);

  // Configures an explicit data_dir/model_path or disables loading for unit
  // tests and offline evaluation CLIs. Must be called before loading starts.
  // Production server binaries never call these.
  void ConfigureForTesting(std::string data_dir, std::string model_path = "");
  void DisableForTesting();

  // Explicit factory for evaluation tools and tests.
  static absl::StatusOr<std::unique_ptr<JasmineEngine>> Create(
      absl::string_view data_dir, absl::string_view model_path = "");

  // RAII handle for a background load worker that cancels and joins on exit.
  class BackgroundLoad {
   public:
    BackgroundLoad() noexcept = default;
    ~BackgroundLoad() { CancelAndJoin(); }

    BackgroundLoad(const BackgroundLoad&) = delete;
    BackgroundLoad& operator=(const BackgroundLoad&) = delete;

    BackgroundLoad(BackgroundLoad&& other) noexcept
        : engine_(std::exchange(other.engine_, nullptr)),
          worker_(std::move(other.worker_)) {}

    BackgroundLoad& operator=(BackgroundLoad&& other) noexcept {
      if (this != &other) {
        CancelAndJoin();
        engine_ = std::exchange(other.engine_, nullptr);
        worker_ = std::move(other.worker_);
      }
      return *this;
    }

    bool Joinable() const noexcept { return worker_.Joinable(); }

    void Cancel() noexcept {
      if (engine_ != nullptr) {
        engine_->CancelBackgroundLoad();
      }
    }

    void Join() {
      if (worker_.Joinable()) {
        worker_.Join();
      }
      engine_ = nullptr;
    }

    void CancelAndJoin() {
      Cancel();
      Join();
    }

   private:
    friend class JasmineEngine;
    BackgroundLoad(JasmineEngine* engine, Thread worker) noexcept
        : engine_(engine), worker_(std::move(worker)) {}

    JasmineEngine* engine_ = nullptr;
    Thread worker_;
  };

  // Reserve the one load before serving requests. Run the returned task on a
  // worker that is joined before destroying this engine. An empty task means
  // initialization already started. Until activation, IsAvailable() is false.
  [[nodiscard]] absl::AnyInvocable<void() &&> PrepareBackgroundLoad();

  // Requests cancellation of a reserved or in-progress background load.
  void CancelBackgroundLoad();

  // Reserves and runs the task on an auto-canceling, auto-joining worker owned
  // by the caller.
  [[nodiscard]] BackgroundLoad StartBackgroundLoad();

  // Call at the start of each command on the session dispatcher.
  void ActivateIfPrepared();

  // Synchronous on first use for standalone converters and evaluation tools.
  // After PrepareBackgroundLoad(), this is a nonblocking availability check.
  bool IsAvailable();

  // Runs Jasmine reranking on a lattice slice. Returns std::nullopt if
  // unavailable, reading too long, or no path reaches the end.
  std::optional<std::vector<int32_t>> ConvertPath(
      absl::string_view left_context, int32_t reading_span_len,
      absl::Span<const JasmineReranker::Word> words,
      const JasmineReranker::ConnectionCostFn& connection);

  // Returns up to `n_best` unique-surface paths using zero-extra-inference
  // 1-edit expansion. Returns empty vector if unavailable or no path exists.
  std::vector<JasmineReranker::NBestPath> ConvertNBest(
      absl::string_view left_context, int32_t reading_span_len,
      absl::Span<const JasmineReranker::Word> words,
      const JasmineReranker::ConnectionCostFn& connection, size_t n_best);

  // Runs Jasmine reranking and returns up to `n_best` paths plus optional
  // per-decision scored candidate rankings.
  JasmineReranker::ConversionResult ConvertDetailed(
      absl::string_view left_context, int32_t reading_span_len,
      absl::Span<const JasmineReranker::Word> words,
      const JasmineReranker::ConnectionCostFn& connection, size_t n_best,
      bool collect_decisions);

  // Invalidates reranker session caches across all threads (and clears the
  // calling thread's cache immediately), e.g., on commit/reset.
  void ClearCache();

  // Read loaded paths only after IsAvailable() returns true.
  const std::string& loaded_data_dir() const { return loaded_data_dir_; }
  const std::string& loaded_model_path() const { return loaded_model_path_; }

 private:
  enum class LoadState { kLazy, kLoading, kPrepared, kReady, kUnavailable };
  enum class OverrideMode { kDefault, kDisabled, kExplicitPath };
  struct OverrideConfig {
    OverrideMode mode = OverrideMode::kDefault;
    std::string data_dir;
    std::string model_path;
  };
  bool LoadConfiguredData(const OverrideConfig& override_cfg,
                          const std::atomic<bool>* cancel);
  absl::Status LoadFrom(absl::string_view data_dir,
                        absl::string_view model_path,
                        const std::atomic<bool>* cancel = nullptr);

  absl::Mutex mu_;
  std::atomic<LoadState> state_{LoadState::kLazy};
  std::atomic<bool> load_canceled_{false};
  std::atomic<uint64_t> cache_epoch_{0};
  OverrideMode override_mode_ = OverrideMode::kDefault;
  std::string override_data_dir_;
  std::string override_model_path_;

  std::unique_ptr<JasmineTables> tables_;
  std::unique_ptr<LightGbmModel> model_;
  std::unique_ptr<JasmineReranker> reranker_;
  std::string loaded_data_dir_;
  std::string loaded_model_path_;
};

}  // namespace mozc::jasmine

#endif  // MOZC_CONVERTER_JASMINE_JASMINE_ENGINE_H_
