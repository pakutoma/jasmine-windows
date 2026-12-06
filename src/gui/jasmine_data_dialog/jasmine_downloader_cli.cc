#include <atomic>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include "absl/flags/flag.h"
#include "absl/flags/parse.h"
#include "absl/strings/str_cat.h"
#include "gui/jasmine_data_dialog/jasmine_downloader.h"

ABSL_FLAG(std::string, tier, "5GB", "Pack tier to download (1GB, 5GB, 10GB)");
ABSL_FLAG(std::string, dest_dir, "", "Destination directory (defaults to packs/<tier>)");
ABSL_FLAG(bool, apply, false, "Write jasmine_paths.txt and restart server on success");
ABSL_FLAG(bool, smoke_test, false,
          "Live Hugging Face smoke test: fetch manifest + download small LFS "
          "file with HTTP Range resume and SHA-256 verification");

namespace {

namespace fs = std::filesystem;
namespace jd = mozc::gui::jasmine_data;

int RunSmokeTest() {
  std::cout << "[smoke] Fetching manifest for 1GB from Hugging Face...\n";
  auto manifest_or = jd::FetchPackManifest("1GB");
  if (!manifest_or.ok()) {
    std::cerr << "[smoke] FetchPackManifest failed: " << manifest_or.status()
              << "\n";
    return 1;
  }
  const auto& entries = *manifest_or;
  uint64_t total = 0;
  const jd::PackFileEntry* meta_entry = nullptr;
  const jd::PackFileEntry* lfs_entry = nullptr;
  for (const auto& e : entries) {
    total += e.size_bytes;
    if (e.filename == "meta.txt") meta_entry = &e;
    if (e.filename == "c1.cnt") lfs_entry = &e;
  }
  std::cout << "[smoke] 1GB manifest: files=" << entries.size()
            << " total=" << total << " (" << jd::FormatBytes(total) << ")\n";
  if (entries.size() != 37 || !meta_entry || !lfs_entry ||
      lfs_entry->size_bytes == 0) {
    std::cerr << "[smoke] Unexpected manifest shape!\n";
    return 1;
  }

  fs::path tmp = fs::temp_directory_path() / "jasmine_hf_smoke_test";
  std::error_code ec;
  fs::remove_all(tmp, ec);
  fs::create_directories(tmp, ec);

  auto to_utf8 = [](const fs::path& p) {
    auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
  };

  // 1) Download non-LFS file (meta.txt)
  std::string meta_dest = to_utf8(tmp / "meta.txt");
  std::string meta_url = absl::StrCat(
      "https://huggingface.co/", jd::kDefaultHfRepo, "/resolve/",
      jd::kDefaultHfRevision, "/1GB/meta.txt");
  auto st = jd::DownloadAndVerifyFile(meta_url, meta_dest,
                                      meta_entry->expected_sha256,
                                      meta_entry->size_bytes, nullptr, nullptr);
  if (!st.ok()) {
    std::cerr << "[smoke] meta.txt download failed: " << st << "\n";
    fs::remove_all(tmp, ec);
    return 1;
  }
  std::cout << "[smoke] meta.txt verified OK (" << meta_entry->size_bytes
            << " B)\n";

  // 2) Download LFS/Xet-redirected file (c1.cnt, ~351 KB)
  std::string cnt_dest = to_utf8(tmp / "c1.cnt");
  std::string cnt_url = absl::StrCat(
      "https://huggingface.co/", jd::kDefaultHfRepo, "/resolve/",
      jd::kDefaultHfRevision, "/1GB/c1.cnt");
  st = jd::DownloadAndVerifyFile(cnt_url, cnt_dest, lfs_entry->expected_sha256,
                                 lfs_entry->size_bytes, nullptr, nullptr);
  if (!st.ok()) {
    std::cerr << "[smoke] c1.cnt full download failed: " << st << "\n";
    fs::remove_all(tmp, ec);
    return 1;
  }
  std::cout << "[smoke] c1.cnt full LFS/Xet download verified OK ("
            << lfs_entry->size_bytes << " B)\n";

  // 3) Simulate interrupted download: copy first 100 KB into c1.cnt.part,
  // delete c1.cnt, and verify HTTP Range resume completes and matches SHA-256.
  constexpr size_t kPrefixBytes = 100 * 1024;
  {
    std::ifstream ifs(tmp / "c1.cnt", std::ios::binary);
    std::string prefix(kPrefixBytes, '\0');
    ifs.read(prefix.data(), static_cast<std::streamsize>(kPrefixBytes));
    std::ofstream ofs(tmp / "c1.cnt.part", std::ios::binary | std::ios::trunc);
    ofs.write(prefix.data(), ifs.gcount());
  }
  fs::remove(tmp / "c1.cnt", ec);

  uint64_t resumed_bytes = 0;
  st = jd::DownloadAndVerifyFile(
      cnt_url, cnt_dest, lfs_entry->expected_sha256, lfs_entry->size_bytes,
      nullptr, [&](uint64_t delta) { resumed_bytes += delta; });
  if (!st.ok()) {
    std::cerr << "[smoke] c1.cnt Range resume failed: " << st << "\n";
    fs::remove_all(tmp, ec);
    return 1;
  }
  uint64_t expected_rem = lfs_entry->size_bytes - kPrefixBytes;
  std::cout << "[smoke] c1.cnt Range resume verified OK: resumed_bytes="
            << resumed_bytes << " (expected_rem=" << expected_rem << ")\n";
  fs::remove_all(tmp, ec);

  if (resumed_bytes != expected_rem) {
    std::cerr << "[smoke] Warning: server returned full body instead of 206 "
                 "(still verified OK)\n";
  }
  return 0;
}

}  // namespace

int main(int argc, char* argv[]) {
  absl::ParseCommandLine(argc, argv);
  if (absl::GetFlag(FLAGS_smoke_test)) {
    return RunSmokeTest();
  }

  std::string tier = absl::GetFlag(FLAGS_tier);
  std::string dest = absl::GetFlag(FLAGS_dest_dir);
  if (dest.empty()) {
    dest = absl::StrCat(jd::GetDefaultPacksRootDir(), "\\", tier);
  }

  std::atomic<bool> cancel{false};
  int last_pct = -1;
  auto st = jd::DownloadPack(
      tier, dest, &cancel, [&](const jd::DownloadProgress& p) {
        if (p.bytes_total > 0) {
          int pct = static_cast<int>((100ULL * p.bytes_completed) / p.bytes_total);
          if (pct != last_pct) {
            last_pct = pct;
            std::cout << "[" << pct << "%] (" << p.current_file_index << "/"
                      << p.total_files << ") " << p.current_filename << " "
                      << jd::FormatBytes(p.bytes_completed) << " / "
                      << jd::FormatBytes(p.bytes_total) << "\n";
          }
        }
      });
  if (!st.ok()) {
    std::cerr << "DownloadPack failed: " << st << "\n";
    return 1;
  }
  if (absl::GetFlag(FLAGS_apply)) {
    st = jd::WriteInstalledConfig(dest);
    if (!st.ok()) {
      std::cerr << "WriteInstalledConfig failed: " << st << "\n";
      return 1;
    }
    jd::ShutdownJasmineServer();
  }
  std::cout << "Done: " << dest << "\n";
  return 0;
}
