#ifndef MOZC_GUI_JASMINE_DATA_DIALOG_JASMINE_DOWNLOADER_H_
#define MOZC_GUI_JASMINE_DATA_DIALOG_JASMINE_DOWNLOADER_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"

namespace mozc::gui::jasmine_data {

// Metadata for a selectable Jasmine conversion data tier on Hugging Face.
struct PackTierInfo {
  std::string id;                // "1GB", "5GB", "10GB"
  std::string label_ja;          // Japanese display name
  std::string label_en;          // English display name
  std::string description_ja;    // Japanese summary
  std::string description_en;    // English summary
  uint64_t approx_bytes = 0;     // Approximate total size in bytes
  int approx_file_count = 0;     // Approximate number of files
  bool recommended = false;      // Highlighted as recommended default
};

// Single file entry in a Hugging Face pack directory.
struct PackFileEntry {
  std::string filename;        // Relative single-segment file name (e.g. "w3.id.pef")
  std::string expected_sha256; // Lowercase 64-hex SHA-256 digest
  uint64_t size_bytes = 0;     // Size in bytes (0 if unknown before GET)
};

// Currently configured Jasmine pack from active_tier.txt.
struct InstalledConfig {
  std::string config_file_path;
  std::string data_dir;
  std::string model_path;
  std::string detected_tier;   // "1GB", "5GB", "10GB", or "" if unset
  bool is_valid = false;       // Both meta.txt (v2) and model.txt exist
};

// Progress snapshot delivered to the UI callback during download/verification.
struct DownloadProgress {
  enum class Phase {
    kFetchingManifest,
    kCheckingExisting,
    kDownloading,
    kVerifying,
    kApplying,
    kCompleted,
  };

  Phase phase = Phase::kFetchingManifest;
  int current_file_index = 0;  // 1-based while processing files
  int total_files = 0;
  std::string current_filename;
  uint64_t bytes_completed = 0;
  uint64_t bytes_total = 0;
  double speed_bytes_per_sec = 0.0;
};

using ProgressCallback = std::function<void(const DownloadProgress&)>;

// Default Hugging Face repository constants (pinned commit revision).
inline constexpr absl::string_view kDefaultHfRepo = "pakutoma/jasmine-conversion";
inline constexpr absl::string_view kDefaultHfRevision =
    "f787e509caa3ac86d6127b59af8f3afcf61eb4ce";
inline constexpr absl::string_view kDefaultHfBranch = kDefaultHfRevision;

// Returns the pinned expected SHA-256 (lowercase 64-hex) of `SHA256SUMS.txt`
// for a supported tier ("1GB", "5GB", "10GB") at `kDefaultHfRevision`, or
// std::nullopt for unsupported tiers.
std::optional<absl::string_view> GetPinnedManifestSha256(
    absl::string_view tier);

// Returns true if `tier` is one of the supported tier IDs ("1GB", "5GB", "10GB").
bool IsSupportedTierId(absl::string_view tier);

// Returns the three supported pack tiers (1GB, 5GB, 10GB).
std::vector<PackTierInfo> GetSupportedTiers();

// Returns the fixed root directory for downloaded packs:
//   %LOCALAPPDATA%\Jasmine\packs (resolved via SHGetKnownFolderPath on Windows)
std::string GetDefaultPacksRootDir();

// Returns the fixed pack directory for a supported tier ("1GB", "5GB", "10GB"),
// or an empty string if `tier` is unsupported or LocalAppData cannot be resolved.
std::string GetPackDirForTier(absl::string_view tier);

// Returns true if `pack_dir` resolves to one of the fixed pack directories
// (`<LocalAppData>\Jasmine\packs\{1GB,5GB,10GB}`) without reparse points.
bool IsAllowedPackDirectory(absl::string_view pack_dir);

// Returns the active_tier.txt path read by JasmineEngine:
//   %LOCALAPPDATA%\Jasmine\kkc_b\active_tier.txt
std::string GetActiveTierConfigPath();

// Reads the currently configured Jasmine pack tier (`1GB`, `5GB`, `10GB`) and
// validates that the pack exists under the fixed packs root.
InstalledConfig ReadInstalledConfig(
    absl::string_view config_path_override = "",
    absl::string_view packs_root_override = "");

// Writes `tier=<tier>` to active_tier.txt atomically. Rejects unsupported tier
// IDs (paths are never stored in configuration).
absl::Status WriteActiveTierConfig(
    absl::string_view tier, absl::string_view config_path_override = "");

// Removes active_tier.txt (disabling Jasmine conversion until configured).
absl::Status ClearInstalledConfig(absl::string_view config_path_override = "");

// Checks whether a complete pack is present in `pack_dir`:
// requires `meta.txt` (Pack v2), `model.txt`, a valid `SHA256SUMS.txt` whose
// own SHA-256 matches the pinned manifest digest for `expected_tier` (or the
// tier detected from `pack_dir` when `expected_tier` is empty and
// `require_pinned_manifest` is true), and all files listed in `SHA256SUMS.txt`.
bool IsPackDirectoryComplete(absl::string_view pack_dir,
                             absl::string_view expected_tier = "",
                             bool require_pinned_manifest = true);

// Computes lowercase hex SHA-256 of an in-memory buffer.
absl::StatusOr<std::string> ComputeBufferSha256(absl::string_view data);

// Computes the total size (in bytes) of files directly inside `pack_dir`.
uint64_t GetDirectoryFilesTotalBytes(absl::string_view pack_dir);

// Returns free disk bytes available for `dir_path` (walks up to an existing
// parent directory if `dir_path` does not exist yet).
absl::StatusOr<uint64_t> GetAvailableDiskSpace(absl::string_view dir_path);

// Parses a GNU sha256sum-style file ("<64-hex>  <filename>").
// Rejects path traversal entries (containing '/', '\\', or "..").
absl::StatusOr<std::vector<PackFileEntry>> ParseSha256Sums(
    absl::string_view content);

// Parses Hugging Face tree API JSON and maps basename -> byte size for files
// under `<tier>/`.
std::vector<std::pair<std::string, uint64_t>> ParseHfTreeSizes(
    absl::string_view json_content, absl::string_view tier);

// Computes lowercase hex SHA-256 of a local file. Checks `cancel_flag` between
// chunks and returns absl::CancelledError if cancelled.
absl::StatusOr<std::string> ComputeFileSha256(
    absl::string_view file_path, const std::atomic<bool>* cancel_flag = nullptr);

// Fetches SHA256SUMS.txt and Hugging Face API tree sizes for `tier`.
absl::StatusOr<std::vector<PackFileEntry>> FetchPackManifest(
    absl::string_view tier,
    absl::string_view repo = kDefaultHfRepo,
    absl::string_view branch = kDefaultHfBranch,
    const std::atomic<bool>* cancel_flag = nullptr);

// Downloads (with HTTP Range resume, retries, and SHA-256 verification) a
// single file from `url` to `dest_file_path` (using `dest_file_path + ".part"`).
absl::Status DownloadAndVerifyFile(
    absl::string_view url, absl::string_view dest_file_path,
    absl::string_view expected_sha256, uint64_t expected_size,
    const std::atomic<bool>* cancel_flag,
    const std::function<void(uint64_t delta_bytes)>& on_bytes_received);

// Downloads all files for `tier` into `dest_dir`, verifies every SHA-256,
// saves SHA256SUMS.txt, and reports progress via `on_progress`.
// Partial files (`.part`) are preserved on cancellation so later runs resume.
absl::Status DownloadPack(
    absl::string_view tier, absl::string_view dest_dir,
    const std::atomic<bool>* cancel_flag, ProgressCallback on_progress,
    absl::string_view repo = kDefaultHfRepo,
    absl::string_view branch = kDefaultHfBranch);

// Signals jasmine_server.exe to shut down cleanly so the next conversion
// starts fresh and loads the updated active_tier.txt (also releases mmap
// handles before deleting an active pack).
bool ShutdownJasmineServer();

// Removes a downloaded pack directory for a supported tier (`1GB`, `5GB`,
// `10GB`). If that tier is currently active in active_tier.txt, clears the
// config and shuts down the server first.
absl::Status DeletePackForTier(absl::string_view tier,
                               absl::string_view config_path_override = "",
                               absl::string_view packs_root_override = "");

// Formats byte counts into human-readable strings (e.g. "4.66 GB", "128.4 MB").
std::string FormatBytes(uint64_t bytes);

}  // namespace mozc::gui::jasmine_data

#endif  // MOZC_GUI_JASMINE_DATA_DIALOG_JASMINE_DOWNLOADER_H_
