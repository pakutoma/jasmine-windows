#include "gui/jasmine_data_dialog/jasmine_downloader.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>

#include "absl/status/status.h"
#include "gtest/gtest.h"

namespace mozc::gui::jasmine_data {
namespace {

namespace fs = std::filesystem;

class ScopedTempDir {
 public:
  explicit ScopedTempDir(const std::string& name) {
    dir_ = fs::temp_directory_path() / ("jasmine_dl_test_" + name);
    std::error_code ec;
    fs::remove_all(dir_, ec);
    fs::create_directories(dir_, ec);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    fs::remove_all(dir_, ec);
  }
  std::string path() const {
    auto u8 = dir_.u8string();
    return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
  }
  fs::path fs_path() const { return dir_; }

 private:
  fs::path dir_;
};

TEST(JasmineDownloaderTest, ParseSha256SumsValidAndBinaryMarker) {
  const std::string text =
      "# comment\n"
      "7095f5b04d51245b52f87823a0bd69b7440890ba0610b90d9458759f11a44332  meta.txt\n"
      "204141E273221B48FF85419313CFEDC424DD4865C0EF5977551A542BEAFC59D1 *model.txt\n";
  auto parsed = ParseSha256Sums(text);
  ASSERT_TRUE(parsed.ok()) << parsed.status();
  ASSERT_EQ(parsed->size(), 2);
  EXPECT_EQ((*parsed)[0].filename, "meta.txt");
  EXPECT_EQ((*parsed)[0].expected_sha256,
            "7095f5b04d51245b52f87823a0bd69b7440890ba0610b90d9458759f11a44332");
  EXPECT_EQ((*parsed)[1].filename, "model.txt");
  EXPECT_EQ((*parsed)[1].expected_sha256,
            "204141e273221b48ff85419313cfedc424dd4865c0ef5977551a542beafc59d1");
}

TEST(JasmineDownloaderTest, ParseSha256SumsRejectsTraversal) {
  const std::string bad1 =
      "7095f5b04d51245b52f87823a0bd69b7440890ba0610b90d9458759f11a44332  ../evil.txt\n";
  EXPECT_FALSE(ParseSha256Sums(bad1).ok());

  const std::string bad2 =
      "7095f5b04d51245b52f87823a0bd69b7440890ba0610b90d9458759f11a44332  sub/file.txt\n";
  EXPECT_FALSE(ParseSha256Sums(bad2).ok());

  const std::string bad3 = "not_a_hash  meta.txt\n";
  EXPECT_FALSE(ParseSha256Sums(bad3).ok());
}

TEST(JasmineDownloaderTest, ParseHfTreeSizesExtractsTargetTier) {
  const std::string json = R"([
    {"type": "directory", "path": "1GB", "size": 0},
    {"type": "file", "oid": "abc", "size": 1234, "path": "1GB/meta.txt"},
    {"type": "file", "size": 351544, "lfs": {"oid": "cc37", "size": 351544}, "path": "1GB/c1.cnt"},
    {"type": "file", "size": 99999, "path": "5GB/c1.cnt"}
  ])";
  auto sizes = ParseHfTreeSizes(json, "1GB");
  std::unordered_map<std::string, uint64_t> map(sizes.begin(), sizes.end());
  ASSERT_EQ(map.size(), 2);
  EXPECT_EQ(map["meta.txt"], 1234);
  EXPECT_EQ(map["c1.cnt"], 351544);
}

TEST(JasmineDownloaderTest, ComputeFileSha256KnownVector) {
  ScopedTempDir tmp("sha256");
  fs::path f = tmp.fs_path() / "hello.txt";
  {
    std::ofstream ofs(f, std::ios::binary);
    ofs << "abc";
  }
  auto u8 = f.u8string();
  std::string fpath(reinterpret_cast<const char*>(u8.data()), u8.size());
  auto hash = ComputeFileSha256(fpath);
  ASSERT_TRUE(hash.ok()) << hash.status();
  // SHA-256("abc")
  EXPECT_EQ(*hash,
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

  auto buf_hash = ComputeBufferSha256("abc");
  ASSERT_TRUE(buf_hash.ok()) << buf_hash.status();
  EXPECT_EQ(*buf_hash,
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST(JasmineDownloaderTest, PinnedManifestDigestsPresentForAllTiers) {
  for (absl::string_view tier : {"1GB", "5GB", "10GB"}) {
    EXPECT_TRUE(IsSupportedTierId(tier));
    auto digest = GetPinnedManifestSha256(tier);
    ASSERT_TRUE(digest.has_value()) << tier;
    EXPECT_EQ(digest->size(), 64) << tier;
  }
  EXPECT_FALSE(IsSupportedTierId("2GB"));
  EXPECT_FALSE(GetPinnedManifestSha256("2GB").has_value());
  EXPECT_FALSE(GetPinnedManifestSha256("../5GB").has_value());
  EXPECT_EQ(kDefaultHfBranch, kDefaultHfRevision);
  EXPECT_EQ(kDefaultHfRevision.size(), 40);
}

TEST(JasmineDownloaderTest, AllowedPackDirectoryRestrictsLocations) {
  EXPECT_FALSE(IsAllowedPackDirectory(""));
  EXPECT_FALSE(IsAllowedPackDirectory("C:\\Temp\\5GB"));
  EXPECT_FALSE(IsAllowedPackDirectory("C:\\Users\\Public\\5GB"));
  EXPECT_FALSE(IsAllowedPackDirectory("\\\\server\\share\\5GB"));

#ifdef _WIN32
  std::string root = GetDefaultPacksRootDir();
  ASSERT_FALSE(root.empty());
  EXPECT_TRUE(IsAllowedPackDirectory(GetPackDirForTier("1GB")));
  EXPECT_TRUE(IsAllowedPackDirectory(GetPackDirForTier("5GB")));
  EXPECT_TRUE(IsAllowedPackDirectory(GetPackDirForTier("10GB")));
  EXPECT_FALSE(IsAllowedPackDirectory(root));
  EXPECT_FALSE(IsAllowedPackDirectory(root + "\\2GB"));
  EXPECT_FALSE(IsAllowedPackDirectory(root + "\\5GB\\..\\1GB"));

  // Production WriteActiveTierConfig and DeletePackForTier must reject
  // arbitrary paths or unsupported tier names before touching disk.
  ScopedTempDir arbitrary("outside");
  auto w_st = WriteActiveTierConfig(arbitrary.path());
  EXPECT_TRUE(absl::IsInvalidArgument(w_st)) << w_st;
  EXPECT_TRUE(absl::IsInvalidArgument(WriteActiveTierConfig("2GB")));
  EXPECT_TRUE(absl::IsInvalidArgument(WriteActiveTierConfig("../5GB")));
  auto d_st = DeletePackForTier(arbitrary.path());
  EXPECT_TRUE(absl::IsInvalidArgument(d_st)) << d_st;
  EXPECT_TRUE(fs::exists(arbitrary.fs_path()));
#endif
}

TEST(JasmineDownloaderTest, ConfigReadWriteAndPackCompleteness) {
  ScopedTempDir tmp("cfg");
  fs::path packs_root = tmp.fs_path() / "packs";
  fs::path pack_dir = packs_root / "5GB";
  fs::create_directories(pack_dir);
  {
    std::ofstream(pack_dir / "meta.txt") << "pack_version=2\n";
    std::ofstream(pack_dir / "model.txt") << "tree\n";
  }

  auto root_u8 = packs_root.u8string();
  std::string root_str(reinterpret_cast<const char*>(root_u8.data()),
                       root_u8.size());
  auto pack_u8 = pack_dir.u8string();
  std::string pack_str(reinterpret_cast<const char*>(pack_u8.data()),
                       pack_u8.size());
  auto cfg_u8 = (tmp.fs_path() / "active_tier.txt").u8string();
  std::string cfg_str(reinterpret_cast<const char*>(cfg_u8.data()),
                      cfg_u8.size());

  ASSERT_TRUE(WriteActiveTierConfig("5GB", cfg_str).ok());
  InstalledConfig cfg = ReadInstalledConfig(cfg_str, root_str);
  EXPECT_TRUE(cfg.is_valid);
  EXPECT_EQ(cfg.detected_tier, "5GB");
  // Without SHA256SUMS.txt, pack is not considered complete.
  EXPECT_FALSE(IsPackDirectoryComplete(pack_str, "5GB", false));

  // Legacy path-based config entries must not be accepted.
  {
    std::ofstream(tmp.fs_path() / "active_tier.txt", std::ios::trunc)
        << "data_dir=" << pack_str << "\n"
        << "model_path=" << pack_str << "\\model.txt\n";
  }
  EXPECT_FALSE(ReadInstalledConfig(cfg_str, root_str).is_valid);
  EXPECT_TRUE(ReadInstalledConfig(cfg_str, root_str).detected_tier.empty());

  // Restore tier-only config and add synthetic SHA256SUMS.txt.
  ASSERT_TRUE(WriteActiveTierConfig("5GB", cfg_str).ok());
  {
    std::ofstream(pack_dir / "SHA256SUMS.txt", std::ios::binary)
        << "7095f5b04d51245b52f87823a0bd69b7440890ba0610b90d9458759f11a44332  "
           "meta.txt\n"
        << "204141e273221b48ff85419313cfedc424dd4865c0ef5977551a542beafc59d1  "
           "model.txt\n";
  }
  EXPECT_TRUE(IsPackDirectoryComplete(pack_str, "5GB", false));
  // With pinned manifest verification enabled, synthetic SHA256SUMS.txt must
  // be rejected.
  EXPECT_FALSE(IsPackDirectoryComplete(pack_str, "5GB", true));

  ASSERT_TRUE(ClearInstalledConfig(cfg_str).ok());
  InstalledConfig cleared = ReadInstalledConfig(cfg_str, root_str);
  EXPECT_FALSE(cleared.is_valid);

  // Pack v1 meta.txt (without pack_version=2) must be treated as invalid.
  {
    std::ofstream(pack_dir / "meta.txt", std::ios::trunc) << "V=1000\n";
  }
  ASSERT_TRUE(WriteActiveTierConfig("5GB", cfg_str).ok());
  EXPECT_FALSE(ReadInstalledConfig(cfg_str, root_str).is_valid);
  EXPECT_FALSE(IsPackDirectoryComplete(pack_str, "5GB", false));

  // DeletePackForTier clears active config and deletes the pack directory.
  ASSERT_TRUE(DeletePackForTier("5GB", cfg_str, root_str).ok());
  EXPECT_FALSE(fs::exists(pack_dir));
  EXPECT_FALSE(fs::exists(tmp.fs_path() / "active_tier.txt"));
}

TEST(JasmineDownloaderTest, FormatBytesReadable) {
  EXPECT_EQ(FormatBytes(512), "512 B");
  EXPECT_EQ(FormatBytes(1500), "1.5 KB");
  EXPECT_EQ(FormatBytes(12500000), "12.5 MB");
  EXPECT_EQ(FormatBytes(4998523935ULL), "5.00 GB");
}

}  // namespace
}  // namespace mozc::gui::jasmine_data
