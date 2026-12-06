#include "gui/jasmine_data_dialog/jasmine_downloader.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"
#include "client/client.h"
#include "client/client_interface.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#include <knownfolders.h>
#include <objbase.h>
#include <shlobj.h>
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#endif

namespace mozc::gui::jasmine_data {
namespace {

namespace fs = std::filesystem;

constexpr size_t kDownloadChunkBytes = 256 * 1024;  // 256 KiB
constexpr size_t kHashChunkBytes = 1024 * 1024;     // 1 MiB
constexpr uint64_t kMaxHttpTextResponseBytes = 16ULL * 1024 * 1024;  // 16 MiB
constexpr uint64_t kDiskMarginBytes = 100ULL * 1024 * 1024;  // 100 MiB safety
constexpr int kMaxRedirects = 10;
constexpr int kMaxFileRetries = 3;

// Pinned SHA-256 digests of `<tier>/SHA256SUMS.txt` at `kDefaultHfRevision`.
constexpr absl::string_view kPinnedManifestSha256_1GB =
    "2411c5fea8925f728b2a95476aaa8c64c02eb4f6ab219baa6ca4be710d3cedbd";
constexpr absl::string_view kPinnedManifestSha256_5GB =
    "1a356279a04b6ca982a0134baa607fe2f3e3327c72fbae842d5b8361a1ad3db5";
constexpr absl::string_view kPinnedManifestSha256_10GB =
    "f14cd2aa929d94cf0c45e4e0832f5c7a040b660710bbda36b5bb6373b261b559";

bool IsCancelled(const std::atomic<bool>* cancel_flag) {
  return cancel_flag != nullptr &&
         cancel_flag->load(std::memory_order_relaxed);
}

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

std::string GetKnownLocalAppDataUtf8() {
  wchar_t* raw_path = nullptr;
  HRESULT hr =
      SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &raw_path);
  if (FAILED(hr) || raw_path == nullptr) {
    if (raw_path != nullptr) CoTaskMemFree(raw_path);
    return {};
  }
  std::wstring wpath(raw_path);
  CoTaskMemFree(raw_path);
  return WideToUtf8(wpath);
}

bool HasReparsePointAttribute(const std::wstring& wpath) {
  DWORD attrs = GetFileAttributesW(wpath.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES) {
    // Missing path is not a reparse point; callers check existence separately.
    return false;
  }
  return (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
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

bool ContainsNoReparsePointUnder(const std::wstring& base_dir,
                                 const std::vector<std::wstring>& rel_parts) {
  std::wstring cur = base_dir;
  while (!cur.empty() && (cur.back() == L'\\' || cur.back() == L'/')) {
    cur.pop_back();
  }
  if (HasReparsePointAttribute(cur)) return false;
  for (const auto& part : rel_parts) {
    cur += L"\\" + part;
    if (HasReparsePointAttribute(cur)) return false;
  }
  return true;
}

std::string FormatWinError(DWORD err) {
  return absl::StrCat("Win32/WinHTTP error ", err);
}

struct ScopedWinHttp {
  HINTERNET h = nullptr;
  ScopedWinHttp() = default;
  explicit ScopedWinHttp(HINTERNET handle) : h(handle) {}
  ~ScopedWinHttp() {
    if (h) WinHttpCloseHandle(h);
  }
  ScopedWinHttp(const ScopedWinHttp&) = delete;
  ScopedWinHttp& operator=(const ScopedWinHttp&) = delete;
  ScopedWinHttp(ScopedWinHttp&& other) noexcept : h(other.h) {
    other.h = nullptr;
  }
  ScopedWinHttp& operator=(ScopedWinHttp&& other) noexcept {
    if (this != &other) {
      if (h) WinHttpCloseHandle(h);
      h = other.h;
      other.h = nullptr;
    }
    return *this;
  }
};

struct ScopedHandle {
  HANDLE h = INVALID_HANDLE_VALUE;
  ScopedHandle() = default;
  explicit ScopedHandle(HANDLE handle) : h(handle) {}
  ~ScopedHandle() {
    if (h != INVALID_HANDLE_VALUE && h != nullptr) CloseHandle(h);
  }
  ScopedHandle(const ScopedHandle&) = delete;
  ScopedHandle& operator=(const ScopedHandle&) = delete;
};

struct ParsedUrl {
  bool is_https = true;
  std::wstring host;
  INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
  std::wstring path_and_query;
};

absl::StatusOr<ParsedUrl> CrackHttpUrl(const std::wstring& url) {
  URL_COMPONENTS uc = {};
  uc.dwStructSize = sizeof(uc);
  uc.dwSchemeLength = static_cast<DWORD>(-1);
  uc.dwHostNameLength = static_cast<DWORD>(-1);
  uc.dwUrlPathLength = static_cast<DWORD>(-1);
  uc.dwExtraInfoLength = static_cast<DWORD>(-1);
  if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc)) {
    return absl::InvalidArgumentError(
        absl::StrCat("WinHttpCrackUrl failed: ", FormatWinError(GetLastError())));
  }
  if (uc.nScheme != INTERNET_SCHEME_HTTPS &&
      uc.nScheme != INTERNET_SCHEME_HTTP) {
    return absl::InvalidArgumentError("Unsupported URL scheme");
  }
  ParsedUrl out;
  out.is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
  out.host.assign(uc.lpszHostName, uc.dwHostNameLength);
  out.port = uc.nPort;
  if (uc.dwUrlPathLength > 0) {
    out.path_and_query.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
  } else {
    out.path_and_query = L"/";
  }
  if (uc.dwExtraInfoLength > 0) {
    out.path_and_query.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
  }
  return out;
}

std::wstring ResolveRedirectUrl(const ParsedUrl& base,
                                const std::wstring& location) {
  if (location.rfind(L"https://", 0) == 0 ||
      location.rfind(L"http://", 0) == 0) {
    return location;
  }
  std::wstring scheme = base.is_https ? L"https://" : L"http://";
  std::wstring host_port = base.host;
  bool default_port =
      (base.is_https && base.port == INTERNET_DEFAULT_HTTPS_PORT) ||
      (!base.is_https && base.port == INTERNET_DEFAULT_HTTP_PORT);
  if (!default_port) {
    host_port += L":" + std::to_wstring(base.port);
  }
  if (!location.empty() && location[0] == L'/') {
    return scheme + host_port + location;
  }
  // Relative path against current directory.
  size_t slash = base.path_and_query.rfind(L'/');
  std::wstring prefix =
      (slash == std::wstring::npos) ? L"/" : base.path_and_query.substr(0, slash + 1);
  return scheme + host_port + prefix + location;
}

std::wstring QueryHeaderString(HINTERNET req, DWORD info_level) {
  DWORD len = 0;
  WinHttpQueryHeaders(req, info_level, WINHTTP_HEADER_NAME_BY_INDEX, nullptr,
                      &len, WINHTTP_NO_HEADER_INDEX);
  if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || len == 0) return {};
  std::wstring buf(len / sizeof(wchar_t), L'\0');
  if (!WinHttpQueryHeaders(req, info_level, WINHTTP_HEADER_NAME_BY_INDEX,
                           buf.data(), &len, WINHTTP_NO_HEADER_INDEX)) {
    return {};
  }
  while (!buf.empty() && buf.back() == L'\0') buf.pop_back();
  return buf;
}

struct OpenedHttpResponse {
  ScopedWinHttp session;
  ScopedWinHttp connect;
  ScopedWinHttp request;
  DWORD status_code = 0;
  uint64_t content_length = 0;
  bool has_content_length = false;
};

// Opens an HTTP GET request following up to kMaxRedirects redirects manually so
// that Range headers are preserved across cross-host redirects (such as
// huggingface.co -> cas-bridge.xethub.hf.co).
absl::StatusOr<OpenedHttpResponse> OpenHttpGet(
    absl::string_view initial_url_utf8,
    std::optional<uint64_t> range_start,
    const std::atomic<bool>* cancel_flag) {
  if (IsCancelled(cancel_flag)) {
    return absl::CancelledError("Cancelled");
  }

  ScopedWinHttp session(WinHttpOpen(
      L"JasmineDownloader/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
  if (!session.h) {
    // Fallback for environments where AUTOMATIC_PROXY is unavailable.
    session.h = WinHttpOpen(L"JasmineDownloader/1.0",
                            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  }
  if (!session.h) {
    return absl::UnavailableError(
        absl::StrCat("WinHttpOpen failed: ", FormatWinError(GetLastError())));
  }

  // Timeouts: resolve 30s, connect 30s, send 30s, receive 60s.
  WinHttpSetTimeouts(session.h, 30000, 30000, 30000, 60000);

  std::wstring current_url = Utf8ToWide(initial_url_utf8);
  bool initial_is_https = (current_url.rfind(L"https://", 0) == 0);

  for (int hop = 0; hop <= kMaxRedirects; ++hop) {
    if (IsCancelled(cancel_flag)) {
      return absl::CancelledError("Cancelled");
    }
    auto parsed_or = CrackHttpUrl(current_url);
    if (!parsed_or.ok()) return parsed_or.status();
    const ParsedUrl& parsed = *parsed_or;
    if (initial_is_https && !parsed.is_https) {
      return absl::PermissionDeniedError(
          "Refused insecure redirect from HTTPS to HTTP");
    }

    ScopedWinHttp connect(
        WinHttpConnect(session.h, parsed.host.c_str(), parsed.port, 0));
    if (!connect.h) {
      return absl::UnavailableError(absl::StrCat(
          "WinHttpConnect failed: ", FormatWinError(GetLastError())));
    }

    DWORD flags = parsed.is_https ? WINHTTP_FLAG_SECURE : 0;
    ScopedWinHttp request(WinHttpOpenRequest(
        connect.h, L"GET", parsed.path_and_query.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags));
    if (!request.h) {
      return absl::UnavailableError(absl::StrCat(
          "WinHttpOpenRequest failed: ", FormatWinError(GetLastError())));
    }

    // Handle redirects manually so Range headers survive cross-host hops.
    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(request.h, WINHTTP_OPTION_REDIRECT_POLICY,
                     &redirect_policy, sizeof(redirect_policy));

    // Disable transparent gzip decompression when using byte Range requests so
    // Content-Length and byte offsets match raw file bytes.
    std::wstring extra_headers = L"Accept-Encoding: identity\r\n";
    if (range_start.has_value() && *range_start > 0) {
      extra_headers +=
          L"Range: bytes=" + std::to_wstring(*range_start) + L"-\r\n";
    }

    if (!WinHttpSendRequest(request.h, extra_headers.c_str(),
                            static_cast<DWORD>(extra_headers.size()),
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
      return absl::UnavailableError(absl::StrCat(
          "WinHttpSendRequest failed: ", FormatWinError(GetLastError())));
    }
    if (!WinHttpReceiveResponse(request.h, nullptr)) {
      return absl::UnavailableError(absl::StrCat(
          "WinHttpReceiveResponse failed: ", FormatWinError(GetLastError())));
    }

    DWORD status = 0;
    DWORD status_size = sizeof(status);
    if (!WinHttpQueryHeaders(request.h,
                             WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status,
                             &status_size, WINHTTP_NO_HEADER_INDEX)) {
      return absl::UnavailableError("Failed to read HTTP status code");
    }

    if (status == 301 || status == 302 || status == 303 || status == 307 ||
        status == 308) {
      std::wstring location = QueryHeaderString(request.h, WINHTTP_QUERY_LOCATION);
      if (location.empty()) {
        return absl::UnavailableError(
            absl::StrCat("HTTP ", status, " redirect missing Location header"));
      }
      current_url = ResolveRedirectUrl(parsed, location);
      continue;
    }

    OpenedHttpResponse resp;
    resp.session = std::move(session);
    resp.connect = std::move(connect);
    resp.request = std::move(request);
    resp.status_code = status;

    std::wstring cl_str =
        QueryHeaderString(resp.request.h, WINHTTP_QUERY_CONTENT_LENGTH);
    if (!cl_str.empty()) {
      uint64_t cl = 0;
      if (absl::SimpleAtoi(WideToUtf8(cl_str), &cl)) {
        resp.content_length = cl;
        resp.has_content_length = true;
      }
    }
    return resp;
  }

  return absl::UnavailableError("Too many HTTP redirects");
}

absl::StatusOr<std::string> HttpGetToString(
    absl::string_view url, const std::atomic<bool>* cancel_flag) {
  auto resp_or = OpenHttpGet(url, std::nullopt, cancel_flag);
  if (!resp_or.ok()) return resp_or.status();
  OpenedHttpResponse& resp = *resp_or;
  if (resp.status_code != 200) {
    return absl::UnavailableError(
        absl::StrCat("HTTP ", resp.status_code, " for ", url));
  }

  if (resp.has_content_length &&
      resp.content_length > kMaxHttpTextResponseBytes) {
    return absl::ResourceExhaustedError(
        absl::StrCat("HTTP response exceeds maximum allowed size for ", url));
  }

  std::string body;
  if (resp.has_content_length) {
    body.reserve(static_cast<size_t>(resp.content_length));
  }
  std::vector<char> buf(64 * 1024);
  for (;;) {
    if (IsCancelled(cancel_flag)) {
      return absl::CancelledError("Cancelled");
    }
    DWORD bytes_read = 0;
    if (!WinHttpReadData(resp.request.h, buf.data(),
                         static_cast<DWORD>(buf.size()), &bytes_read)) {
      return absl::UnavailableError(absl::StrCat(
          "WinHttpReadData failed: ", FormatWinError(GetLastError())));
    }
    if (bytes_read == 0) break;
    if (bytes_read > kMaxHttpTextResponseBytes - body.size()) {
      return absl::ResourceExhaustedError(
          absl::StrCat("HTTP response exceeds maximum allowed size for ", url));
    }
    body.append(buf.data(), bytes_read);
  }
  return body;
}

#endif  // _WIN32

bool IsSafeFilename(absl::string_view name) {
  if (name.empty() || name == "." || name == "..") return false;
  for (char c : name) {
    if (c == '/' || c == '\\' || c == ':' || c == '\0') return false;
  }
  if (absl::StrContains(name, "..")) return false;
  return true;
}

bool IsHex64(absl::string_view s) {
  if (s.size() != 64) return false;
  for (char c : s) {
    if (!absl::ascii_isxdigit(static_cast<unsigned char>(c))) return false;
  }
  return true;
}

std::string NormalizePathSlashes(absl::string_view p) {
  std::string out(p);
  std::replace(out.begin(), out.end(), '\\', '/');
  while (out.size() > 1 && out.back() == '/') {
    if (out.size() == 3 && out[1] == ':') break;  // e.g. "C:/"
    out.pop_back();
  }
  return out;
}

std::string DetectTierFromPath(absl::string_view data_dir) {
  std::string norm = NormalizePathSlashes(data_dir);
  size_t pos = norm.rfind('/');
  std::string base = (pos == std::string::npos) ? norm : norm.substr(pos + 1);
  if (base == "1GB" || base == "5GB" || base == "10GB") {
    return base;
  }
  return {};
}

// Skips JSON whitespace starting at `i`.
void SkipWs(absl::string_view s, size_t* i) {
  while (*i < s.size() &&
         (s[*i] == ' ' || s[*i] == '\t' || s[*i] == '\r' || s[*i] == '\n')) {
    ++(*i);
  }
}

// Parses a JSON string literal starting at s[*i] == '"'.
bool ParseJsonString(absl::string_view s, size_t* i, std::string* out) {
  if (*i >= s.size() || s[*i] != '"') return false;
  ++(*i);
  out->clear();
  while (*i < s.size()) {
    char c = s[(*i)++];
    if (c == '"') return true;
    if (c == '\\') {
      if (*i >= s.size()) return false;
      char esc = s[(*i)++];
      switch (esc) {
        case '"': out->push_back('"'); break;
        case '\\': out->push_back('\\'); break;
        case '/': out->push_back('/'); break;
        case 'b': out->push_back('\b'); break;
        case 'f': out->push_back('\f'); break;
        case 'n': out->push_back('\n'); break;
        case 'r': out->push_back('\r'); break;
        case 't': out->push_back('\t'); break;
        case 'u':
          if (*i + 4 > s.size()) return false;
          *i += 4;  // Filenames in pack are ASCII; skip unicode escapes safely.
          break;
        default:
          out->push_back(esc);
          break;
      }
    } else {
      out->push_back(c);
    }
  }
  return false;
}

// Skips any JSON value starting at s[*i].
bool SkipJsonValue(absl::string_view s, size_t* i) {
  SkipWs(s, i);
  if (*i >= s.size()) return false;
  char c = s[*i];
  if (c == '"') {
    std::string dummy;
    return ParseJsonString(s, i, &dummy);
  }
  if (c == '{' || c == '[') {
    char open = c;
    char close = (c == '{') ? '}' : ']';
    int depth = 1;
    ++(*i);
    while (*i < s.size() && depth > 0) {
      if (s[*i] == '"') {
        std::string dummy;
        if (!ParseJsonString(s, i, &dummy)) return false;
        continue;
      }
      if (s[*i] == open) ++depth;
      else if (s[*i] == close) --depth;
      ++(*i);
    }
    return depth == 0;
  }
  while (*i < s.size() && s[*i] != ',' && s[*i] != '}' && s[*i] != ']' &&
         s[*i] != ' ' && s[*i] != '\t' && s[*i] != '\r' && s[*i] != '\n') {
    ++(*i);
  }
  return true;
}

std::string JoinPath(absl::string_view dir, absl::string_view leaf) {
  if (dir.empty()) return std::string(leaf);
  char back = dir.back();
  if (back == '/' || back == '\\') return absl::StrCat(dir, leaf);
  return absl::StrCat(dir, "\\", leaf);
}

bool PathsEqualCaseInsensitive(absl::string_view a, absl::string_view b) {
  std::string na = absl::AsciiStrToLower(NormalizePathSlashes(a));
  std::string nb = absl::AsciiStrToLower(NormalizePathSlashes(b));
  return na == nb;
}

bool IsPackV2MetaFile(const fs::path& meta_path) {
  std::ifstream ifs(meta_path);
  if (!ifs.good()) return false;
  std::string line;
  while (std::getline(ifs, line)) {
    absl::string_view sv = absl::StripAsciiWhitespace(line);
    if (absl::ConsumePrefix(&sv, "pack_version=")) {
      return absl::StripAsciiWhitespace(sv) == "2";
    }
  }
  return false;
}

}  // namespace

std::vector<PackTierInfo> GetSupportedTiers() {
  return {
      PackTierInfo{
          .id = "1GB",
          .label_ja = "軽量版 (1GB)",
          .label_en = "Lite (1 GB)",
          .description_ja = "容量を減らしたい方向け。",
          .description_en = "For users who want to save disk space.",
          .approx_bytes = 991729208ULL,
          .approx_file_count = 37,
          .recommended = false,
      },
      PackTierInfo{
          .id = "5GB",
          .label_ja = "標準版 (5GB)",
          .label_en = "Standard (5 GB)",
          .description_ja = "容量と変換精度のバランスを重視する方向け。",
          .description_en =
              "For users who want a balance between disk space and conversion "
              "accuracy.",
          .approx_bytes = 4998523935ULL,
          .approx_file_count = 36,
          .recommended = true,
      },
      PackTierInfo{
          .id = "10GB",
          .label_ja = "大容量版 (10GB)",
          .label_en = "Large (10 GB)",
          .description_ja = "最高の精度を求める方向け。",
          .description_en =
              "For users who want the highest conversion accuracy.",
          .approx_bytes = 9968010294ULL,
          .approx_file_count = 36,
          .recommended = false,
      },
  };
}

bool IsSupportedTierId(absl::string_view tier) {
  return tier == "1GB" || tier == "5GB" || tier == "10GB";
}

std::optional<absl::string_view> GetPinnedManifestSha256(
    absl::string_view tier) {
  if (tier == "1GB") return kPinnedManifestSha256_1GB;
  if (tier == "5GB") return kPinnedManifestSha256_5GB;
  if (tier == "10GB") return kPinnedManifestSha256_10GB;
  return std::nullopt;
}

std::string GetDefaultPacksRootDir() {
#ifdef _WIN32
  std::string local = GetKnownLocalAppDataUtf8();
  if (!local.empty()) {
    return JoinPath(local, "Jasmine\\packs");
  }
#endif
  return {};
}

std::string GetPackDirForTier(absl::string_view tier) {
  if (!IsSupportedTierId(tier)) return {};
  std::string root = GetDefaultPacksRootDir();
  if (root.empty()) return {};
  return JoinPath(root, tier);
}

bool IsAllowedPackDirectory(absl::string_view pack_dir) {
  if (pack_dir.empty()) return false;
#ifdef _WIN32
  std::string local = GetKnownLocalAppDataUtf8();
  if (local.empty()) return false;
  std::wstring wlocal = Utf8ToWide(local);
  if (!IsFixedLocalDrive(wlocal)) return false;

  for (absl::string_view tier : {"1GB", "5GB", "10GB"}) {
    std::string expected = JoinPath(JoinPath(local, "Jasmine\\packs"), tier);
    if (PathsEqualCaseInsensitive(pack_dir, expected)) {
      return ContainsNoReparsePointUnder(
          wlocal, {L"Jasmine", L"packs", Utf8ToWide(tier)});
    }
  }
  return false;
#else
  return false;
#endif
}

std::string GetActiveTierConfigPath() {
#ifdef _WIN32
  std::string local = GetKnownLocalAppDataUtf8();
  if (!local.empty()) {
    return JoinPath(local, "Jasmine\\kkc_b\\active_tier.txt");
  }
#endif
  return {};
}

InstalledConfig ReadInstalledConfig(absl::string_view config_path_override,
                                    absl::string_view packs_root_override) {
  InstalledConfig cfg;
  const bool is_production_path = config_path_override.empty();
  cfg.config_file_path = is_production_path
                             ? GetActiveTierConfigPath()
                             : std::string(config_path_override);
  if (cfg.config_file_path.empty()) {
    return cfg;
  }

#ifdef _WIN32
  if (is_production_path) {
    std::string local = GetKnownLocalAppDataUtf8();
    if (local.empty() ||
        !ContainsNoReparsePointUnder(
            Utf8ToWide(local), {L"Jasmine", L"kkc_b", L"active_tier.txt"})) {
      return cfg;
    }
  }
#endif

  constexpr uint64_t kMaxConfigBytes = 4096;
  std::error_code ec;
  fs::path cfg_fs_path = fs::u8path(cfg.config_file_path);
  if (!fs::is_regular_file(cfg_fs_path, ec)) {
    return cfg;
  }
  const auto cfg_size = fs::file_size(cfg_fs_path, ec);
  if (ec || cfg_size > kMaxConfigBytes) {
    return cfg;
  }

  std::ifstream ifs(cfg_fs_path);
  if (!ifs.good()) {
    return cfg;
  }

  std::string tier;
  std::string line;
  while (std::getline(ifs, line)) {
    absl::string_view sv = absl::StripAsciiWhitespace(line);
    if (sv.empty() || sv[0] == '#') continue;
    if (absl::ConsumePrefix(&sv, "tier=")) {
      absl::string_view val = absl::StripAsciiWhitespace(sv);
      if (IsSupportedTierId(val)) {
        tier = std::string(val);
      } else {
        tier.clear();
      }
    }
  }

  if (tier.empty()) {
    return cfg;
  }

  std::string pack_dir = packs_root_override.empty()
                             ? GetPackDirForTier(tier)
                             : JoinPath(packs_root_override, tier);
  if (pack_dir.empty()) {
    return cfg;
  }
  if (packs_root_override.empty() && !IsAllowedPackDirectory(pack_dir)) {
    return cfg;
  }

  cfg.detected_tier = tier;
  cfg.data_dir = std::move(pack_dir);
  cfg.model_path = JoinPath(cfg.data_dir, "model.txt");

  fs::path meta_path = fs::u8path(JoinPath(cfg.data_dir, "meta.txt"));
  bool has_meta = fs::is_regular_file(meta_path, ec) && IsPackV2MetaFile(meta_path);
  bool has_model = fs::is_regular_file(fs::u8path(cfg.model_path), ec);
  cfg.is_valid = has_meta && has_model;
  return cfg;
}

absl::Status WriteActiveTierConfig(absl::string_view tier,
                                   absl::string_view config_path_override) {
  if (!IsSupportedTierId(tier)) {
    return absl::InvalidArgumentError(
        absl::StrCat("Unsupported pack tier: ", tier));
  }
  const bool is_production_path = config_path_override.empty();
  std::string cfg_path = is_production_path
                             ? GetActiveTierConfigPath()
                             : std::string(config_path_override);
  if (cfg_path.empty()) {
    return absl::InternalError("Unable to resolve LocalAppData path");
  }

#ifdef _WIN32
  if (is_production_path) {
    std::string local = GetKnownLocalAppDataUtf8();
    if (local.empty() ||
        !IsFixedLocalDrive(Utf8ToWide(local)) ||
        !ContainsNoReparsePointUnder(
            Utf8ToWide(local), {L"Jasmine", L"kkc_b", L"active_tier.txt"}) ||
        !ContainsNoReparsePointUnder(
            Utf8ToWide(local),
            {L"Jasmine", L"kkc_b", L"active_tier.txt.tmp"})) {
      return absl::PermissionDeniedError(
          "Refusing to write config through a reparse point or non-fixed drive");
    }
  }
#endif

  std::error_code ec;
  fs::path p = fs::u8path(cfg_path);
  if (p.has_parent_path()) {
    fs::create_directories(p.parent_path(), ec);
    if (ec) {
      return absl::InternalError(
          absl::StrCat("Failed to create config directory: ", ec.message()));
    }
  }

  std::string tmp_path = cfg_path + ".tmp";
  {
    std::ofstream ofs(fs::u8path(tmp_path), std::ios::binary | std::ios::trunc);
    if (!ofs.good()) {
      return absl::PermissionDeniedError(
          absl::StrCat("Failed to open temp config file: ", tmp_path));
    }
    ofs << "tier=" << tier << "\n";
    ofs.flush();
    if (!ofs.good()) {
      return absl::InternalError("Failed to write active_tier.txt");
    }
  }

#ifdef _WIN32
  if (!MoveFileExW(Utf8ToWide(tmp_path).c_str(), Utf8ToWide(cfg_path).c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    return absl::InternalError(absl::StrCat(
        "Failed to replace active_tier.txt: ", FormatWinError(GetLastError())));
  }
#else
  fs::rename(fs::u8path(tmp_path), p, ec);
  if (ec) {
    return absl::InternalError(ec.message());
  }
#endif
  return absl::OkStatus();
}

absl::Status ClearInstalledConfig(absl::string_view config_path_override) {
  const bool is_production_path = config_path_override.empty();
  std::string cfg_path = is_production_path
                             ? GetActiveTierConfigPath()
                             : std::string(config_path_override);
  if (cfg_path.empty()) {
    return absl::InternalError("Unable to resolve LocalAppData path");
  }
#ifdef _WIN32
  if (is_production_path) {
    std::string local = GetKnownLocalAppDataUtf8();
    if (local.empty() ||
        !ContainsNoReparsePointUnder(
            Utf8ToWide(local), {L"Jasmine", L"kkc_b", L"active_tier.txt"})) {
      return absl::PermissionDeniedError(
          "Refusing to remove config through a reparse point");
    }
  }
#endif
  std::error_code ec;
  fs::remove(fs::u8path(cfg_path), ec);
  if (ec) {
    return absl::InternalError(
        absl::StrCat("Failed to remove config file: ", ec.message()));
  }
  return absl::OkStatus();
}

bool IsPackDirectoryComplete(absl::string_view pack_dir,
                             absl::string_view expected_tier,
                             bool require_pinned_manifest) {
  std::error_code ec;
  fs::path dir = fs::u8path(std::string(pack_dir));
  if (!fs::is_directory(dir, ec)) return false;
  fs::path meta_path = dir / "meta.txt";
  if (!fs::is_regular_file(meta_path, ec) || !IsPackV2MetaFile(meta_path)) {
    return false;
  }
  if (!fs::is_regular_file(dir / "model.txt", ec)) return false;

  fs::path sums_path = dir / "SHA256SUMS.txt";
  if (!fs::is_regular_file(sums_path, ec)) {
    return false;
  }
  const auto sums_size = fs::file_size(sums_path, ec);
  if (ec || sums_size > kMaxHttpTextResponseBytes) {
    return false;
  }
  std::ifstream ifs(sums_path, std::ios::binary);
  if (!ifs.good()) return false;
  std::string content((std::istreambuf_iterator<char>(ifs)),
                      std::istreambuf_iterator<char>());
  if (require_pinned_manifest) {
    std::string tier = expected_tier.empty() ? DetectTierFromPath(pack_dir)
                                             : std::string(expected_tier);
    auto pinned = GetPinnedManifestSha256(tier);
    if (!pinned.has_value()) return false;
    auto actual_hash = ComputeBufferSha256(content);
    if (!actual_hash.ok() || *actual_hash != *pinned) {
      return false;
    }
  }
  auto entries_or = ParseSha256Sums(content);
  if (!entries_or.ok() || entries_or->empty()) return false;
  for (const auto& entry : *entries_or) {
    if (!fs::is_regular_file(dir / fs::u8path(entry.filename), ec)) {
      return false;
    }
  }
  return true;
}

uint64_t GetDirectoryFilesTotalBytes(absl::string_view pack_dir) {
  std::error_code ec;
  fs::path dir = fs::u8path(std::string(pack_dir));
  if (!fs::is_directory(dir, ec)) return 0;
  uint64_t total = 0;
  for (const auto& entry : fs::directory_iterator(dir, ec)) {
    if (entry.is_regular_file(ec)) {
      auto sz = entry.file_size(ec);
      if (!ec) total += static_cast<uint64_t>(sz);
    }
  }
  return total;
}

absl::StatusOr<uint64_t> GetAvailableDiskSpace(absl::string_view dir_path) {
  std::error_code ec;
  fs::path p = fs::u8path(std::string(dir_path));
  while (!p.empty() && !fs::exists(p, ec)) {
    fs::path parent = p.parent_path();
    if (parent == p) break;
    p = parent;
  }
#ifdef _WIN32
  ULARGE_INTEGER free_bytes_available = {};
  std::wstring wp = p.wstring();
  if (wp.empty()) wp = L".";
  if (!GetDiskFreeSpaceExW(wp.c_str(), &free_bytes_available, nullptr,
                           nullptr)) {
    return absl::InternalError(absl::StrCat(
        "GetDiskFreeSpaceExW failed: ", FormatWinError(GetLastError())));
  }
  return static_cast<uint64_t>(free_bytes_available.QuadPart);
#else
  auto sp = fs::space(p, ec);
  if (ec) return absl::InternalError(ec.message());
  return static_cast<uint64_t>(sp.available);
#endif
}

absl::StatusOr<std::vector<PackFileEntry>> ParseSha256Sums(
    absl::string_view content) {
  std::vector<PackFileEntry> entries;
  size_t pos = 0;
  while (pos < content.size()) {
    size_t eol = content.find('\n', pos);
    absl::string_view line = (eol == absl::string_view::npos)
                                 ? content.substr(pos)
                                 : content.substr(pos, eol - pos);
    pos = (eol == absl::string_view::npos) ? content.size() : eol + 1;

    line = absl::StripAsciiWhitespace(line);
    if (line.empty() || line[0] == '#') continue;

    // Format: "<64-hex>  <filename>" or "<64-hex> *<filename>"
    size_t sep = 0;
    while (sep < line.size() &&
           !absl::ascii_isspace(static_cast<unsigned char>(line[sep]))) {
      ++sep;
    }
    absl::string_view hash_sv = line.substr(0, sep);
    absl::string_view rest = absl::StripLeadingAsciiWhitespace(line.substr(sep));
    if (!rest.empty() && rest[0] == '*') {
      rest.remove_prefix(1);
    }
    if (!IsHex64(hash_sv)) {
      return absl::InvalidArgumentError(
          absl::StrCat("Invalid SHA-256 hash in SHA256SUMS.txt: ", hash_sv));
    }
    if (!IsSafeFilename(rest)) {
      return absl::InvalidArgumentError(
          absl::StrCat("Unsafe filename in SHA256SUMS.txt: ", rest));
    }

    PackFileEntry entry;
    entry.filename = std::string(rest);
    entry.expected_sha256 = absl::AsciiStrToLower(hash_sv);
    entries.push_back(std::move(entry));
  }
  if (entries.empty()) {
    return absl::InvalidArgumentError("SHA256SUMS.txt contained no entries");
  }
  return entries;
}

std::vector<std::pair<std::string, uint64_t>> ParseHfTreeSizes(
    absl::string_view json_content, absl::string_view tier) {
  std::vector<std::pair<std::string, uint64_t>> result;
  std::string prefix = absl::StrCat(tier, "/");

  size_t i = 0;
  SkipWs(json_content, &i);
  if (i >= json_content.size() || json_content[i] != '[') return result;
  ++i;

  while (i < json_content.size()) {
    SkipWs(json_content, &i);
    if (i >= json_content.size() || json_content[i] == ']') break;
    if (json_content[i] == ',') {
      ++i;
      continue;
    }
    if (json_content[i] != '{') break;
    ++i;

    std::string type;
    std::string path;
    uint64_t size = 0;
    bool has_size = false;

    while (i < json_content.size()) {
      SkipWs(json_content, &i);
      if (i >= json_content.size() || json_content[i] == '}') {
        if (i < json_content.size()) ++i;
        break;
      }
      if (json_content[i] == ',') {
        ++i;
        continue;
      }
      std::string key;
      if (!ParseJsonString(json_content, &i, &key)) return result;
      SkipWs(json_content, &i);
      if (i >= json_content.size() || json_content[i] != ':') return result;
      ++i;
      SkipWs(json_content, &i);

      if (key == "type" && i < json_content.size() && json_content[i] == '"') {
        if (!ParseJsonString(json_content, &i, &type)) return result;
      } else if (key == "path" && i < json_content.size() &&
                 json_content[i] == '"') {
        if (!ParseJsonString(json_content, &i, &path)) return result;
      } else if (key == "size") {
        size_t start = i;
        while (i < json_content.size() &&
               absl::ascii_isdigit(static_cast<unsigned char>(json_content[i]))) {
          ++i;
        }
        if (i > start &&
            absl::SimpleAtoi(json_content.substr(start, i - start), &size)) {
          has_size = true;
        }
      } else {
        if (!SkipJsonValue(json_content, &i)) return result;
      }
    }

    if (type == "file" && has_size && absl::StartsWith(path, prefix)) {
      absl::string_view fname = absl::StripPrefix(path, prefix);
      if (IsSafeFilename(fname)) {
        result.emplace_back(std::string(fname), size);
      }
    }
  }
  return result;
}

absl::StatusOr<std::string> ComputeBufferSha256(absl::string_view data) {
#ifdef _WIN32
  BCRYPT_ALG_HANDLE alg = nullptr;
  BCRYPT_HASH_HANDLE hash = nullptr;
  auto cleanup = [&]() {
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
  };

  if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) <
      0) {
    cleanup();
    return absl::InternalError("BCryptOpenAlgorithmProvider(SHA256) failed");
  }
  if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) < 0) {
    cleanup();
    return absl::InternalError("BCryptCreateHash failed");
  }

  size_t offset = 0;
  while (offset < data.size()) {
    const ULONG chunk = static_cast<ULONG>(
        std::min<size_t>(data.size() - offset, 1ULL << 30));
    if (BCryptHashData(
            hash,
            reinterpret_cast<PUCHAR>(const_cast<char*>(data.data() + offset)),
            chunk, 0) < 0) {
      cleanup();
      return absl::InternalError("BCryptHashData failed");
    }
    offset += chunk;
  }

  BYTE digest[32] = {};
  if (BCryptFinishHash(hash, digest, sizeof(digest), 0) < 0) {
    cleanup();
    return absl::InternalError("BCryptFinishHash failed");
  }
  cleanup();

  static constexpr char kHex[] = "0123456789abcdef";
  std::string hex;
  hex.reserve(64);
  for (BYTE b : digest) {
    hex.push_back(kHex[(b >> 4) & 0x0f]);
    hex.push_back(kHex[b & 0x0f]);
  }
  return hex;
#else
  return absl::UnimplementedError("ComputeBufferSha256 is Windows-only");
#endif
}

absl::StatusOr<std::string> ComputeFileSha256(
    absl::string_view file_path, const std::atomic<bool>* cancel_flag) {
#ifdef _WIN32
  ScopedHandle fh(CreateFileW(Utf8ToWide(file_path).c_str(), GENERIC_READ,
                              FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
  if (fh.h == INVALID_HANDLE_VALUE) {
    return absl::NotFoundError(absl::StrCat("Cannot open file for SHA-256: ",
                                            file_path));
  }

  BCRYPT_ALG_HANDLE alg = nullptr;
  BCRYPT_HASH_HANDLE hash = nullptr;
  auto cleanup = [&]() {
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
  };

  if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) <
      0) {
    cleanup();
    return absl::InternalError("BCryptOpenAlgorithmProvider(SHA256) failed");
  }
  if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) < 0) {
    cleanup();
    return absl::InternalError("BCryptCreateHash failed");
  }

  std::vector<BYTE> buf(kHashChunkBytes);
  for (;;) {
    if (IsCancelled(cancel_flag)) {
      cleanup();
      return absl::CancelledError("Cancelled during SHA-256 verification");
    }
    DWORD bytes_read = 0;
    if (!ReadFile(fh.h, buf.data(), static_cast<DWORD>(buf.size()), &bytes_read,
                  nullptr)) {
      DWORD err = GetLastError();
      cleanup();
      return absl::InternalError(
          absl::StrCat("ReadFile failed during SHA-256: ", FormatWinError(err)));
    }
    if (bytes_read == 0) break;
    if (BCryptHashData(hash, buf.data(), bytes_read, 0) < 0) {
      cleanup();
      return absl::InternalError("BCryptHashData failed");
    }
  }

  BYTE digest[32] = {};
  if (BCryptFinishHash(hash, digest, sizeof(digest), 0) < 0) {
    cleanup();
    return absl::InternalError("BCryptFinishHash failed");
  }
  cleanup();

  static constexpr char kHex[] = "0123456789abcdef";
  std::string hex;
  hex.reserve(64);
  for (BYTE b : digest) {
    hex.push_back(kHex[(b >> 4) & 0x0f]);
    hex.push_back(kHex[b & 0x0f]);
  }
  return hex;
#else
  return absl::UnimplementedError("ComputeFileSha256 is Windows-only");
#endif
}

namespace {

struct FetchedManifest {
  std::vector<PackFileEntry> entries;
  std::string raw_sums_text;
};

absl::StatusOr<FetchedManifest> FetchPackManifestInternal(
    absl::string_view tier, absl::string_view repo, absl::string_view branch,
    const std::atomic<bool>* cancel_flag) {
#ifdef _WIN32
  const bool enforce_pin =
      (repo == kDefaultHfRepo && branch == kDefaultHfRevision);
  std::optional<absl::string_view> expected_manifest_sha;
  if (enforce_pin) {
    expected_manifest_sha = GetPinnedManifestSha256(tier);
    if (!expected_manifest_sha.has_value()) {
      return absl::InvalidArgumentError(
          absl::StrCat("Unsupported pack tier: ", tier));
    }
  }

  std::string sums_url = absl::StrCat("https://huggingface.co/", repo, "/raw/",
                                      branch, "/", tier, "/SHA256SUMS.txt");
  auto sums_text_or = HttpGetToString(sums_url, cancel_flag);
  if (!sums_text_or.ok()) return sums_text_or.status();

  if (expected_manifest_sha.has_value()) {
    auto actual_sha = ComputeBufferSha256(*sums_text_or);
    if (!actual_sha.ok()) return actual_sha.status();
    if (*actual_sha != *expected_manifest_sha) {
      LOG(ERROR) << "SHA256SUMS.txt digest mismatch for tier=" << tier
                 << ": expected=" << *expected_manifest_sha
                 << " got=" << *actual_sha;
      return absl::DataLossError(
          absl::StrCat("SHA256SUMS.txt integrity check failed for ", tier));
    }
  }

  auto entries_or = ParseSha256Sums(*sums_text_or);
  if (!entries_or.ok()) return entries_or.status();

  // Fetch file sizes via Hugging Face tree API (best effort; non-fatal if
  // omitted since download still validates Content-Length and SHA-256).
  std::string api_url = absl::StrCat("https://huggingface.co/api/models/", repo,
                                     "/tree/", branch, "/", tier);
  auto tree_json_or = HttpGetToString(api_url, cancel_flag);
  if (tree_json_or.ok()) {
    std::unordered_map<std::string, uint64_t> size_map;
    for (auto& [fname, sz] : ParseHfTreeSizes(*tree_json_or, tier)) {
      size_map.emplace(std::move(fname), sz);
    }
    for (auto& entry : *entries_or) {
      auto it = size_map.find(entry.filename);
      if (it != size_map.end()) {
        entry.size_bytes = it->second;
      }
    }
  } else {
    LOG(WARNING) << "Hugging Face tree API unavailable, proceeding without "
                    "pre-fetched sizes: "
                 << tree_json_or.status();
  }
  return FetchedManifest{std::move(*entries_or), std::move(*sums_text_or)};
#else
  return absl::UnimplementedError("FetchPackManifest is Windows-only");
#endif
}

}  // namespace

absl::StatusOr<std::vector<PackFileEntry>> FetchPackManifest(
    absl::string_view tier, absl::string_view repo, absl::string_view branch,
    const std::atomic<bool>* cancel_flag) {
  auto manifest_or = FetchPackManifestInternal(tier, repo, branch, cancel_flag);
  if (!manifest_or.ok()) return manifest_or.status();
  return std::move(manifest_or->entries);
}

absl::Status DownloadAndVerifyFile(
    absl::string_view url, absl::string_view dest_file_path,
    absl::string_view expected_sha256, uint64_t expected_size,
    const std::atomic<bool>* cancel_flag,
    const std::function<void(uint64_t delta_bytes)>& on_bytes_received) {
#ifdef _WIN32
  std::string part_path = absl::StrCat(dest_file_path, ".part");
  std::wstring wpart = Utf8ToWide(part_path);
  std::wstring wdest = Utf8ToWide(dest_file_path);

  absl::Status last_err;
  for (int attempt = 0; attempt < kMaxFileRetries; ++attempt) {
    if (IsCancelled(cancel_flag)) {
      return absl::CancelledError("Cancelled");
    }
    if (attempt > 0) {
      // Exponential backoff (1s, 2s) with cancellation checks.
      int sleep_ms = 1000 * (1 << (attempt - 1));
      for (int elapsed = 0; elapsed < sleep_ms; elapsed += 100) {
        if (IsCancelled(cancel_flag)) {
          return absl::CancelledError("Cancelled");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
    }

    uint64_t existing_part = 0;
    {
      std::error_code ec;
      fs::path pp = fs::u8path(part_path);
      if (fs::is_regular_file(pp, ec)) {
        existing_part = static_cast<uint64_t>(fs::file_size(pp, ec));
        if (ec) existing_part = 0;
      }
    }

    // If the .part file already reached expected_size, try verifying it directly.
    if (expected_size > 0 && existing_part == expected_size) {
      auto hash_or = ComputeFileSha256(part_path, cancel_flag);
      if (hash_or.ok() && *hash_or == expected_sha256) {
        if (!MoveFileExW(wpart.c_str(), wdest.c_str(),
                         MOVEFILE_REPLACE_EXISTING)) {
          return absl::InternalError(absl::StrCat(
              "Failed to finalize file: ", FormatWinError(GetLastError())));
        }
        return absl::OkStatus();
      }
      // Corrupted .part; wipe and start fresh.
      DeleteFileW(wpart.c_str());
      existing_part = 0;
    } else if (expected_size > 0 && existing_part > expected_size) {
      DeleteFileW(wpart.c_str());
      existing_part = 0;
    }

    std::optional<uint64_t> range_req;
    if (existing_part > 0) {
      range_req = existing_part;
    }

    auto resp_or = OpenHttpGet(url, range_req, cancel_flag);
    if (!resp_or.ok()) {
      if (absl::IsCancelled(resp_or.status())) return resp_or.status();
      last_err = resp_or.status();
      continue;
    }
    OpenedHttpResponse& resp = *resp_or;

    if (resp.status_code == 416) {
      // Requested range not satisfiable -> remove .part and retry from 0.
      DeleteFileW(wpart.c_str());
      last_err = absl::OutOfRangeError("HTTP 416 Range Not Satisfiable");
      continue;
    }
    if (resp.status_code != 200 && resp.status_code != 206) {
      last_err = absl::UnavailableError(
          absl::StrCat("HTTP ", resp.status_code, " downloading ", url));
      continue;
    }

    bool appending = (resp.status_code == 206 && existing_part > 0);
    DWORD disposition = appending ? OPEN_ALWAYS : CREATE_ALWAYS;
    ScopedHandle fh(CreateFileW(wpart.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                                nullptr, disposition, FILE_ATTRIBUTE_NORMAL,
                                nullptr));
    if (fh.h == INVALID_HANDLE_VALUE) {
      return absl::PermissionDeniedError(absl::StrCat(
          "Cannot open output file ", part_path, ": ",
          FormatWinError(GetLastError())));
    }

    if (appending) {
      LARGE_INTEGER li;
      li.QuadPart = static_cast<LONGLONG>(existing_part);
      if (!SetFilePointerEx(fh.h, li, nullptr, FILE_BEGIN) ||
          !SetEndOfFile(fh.h)) {
        return absl::InternalError(absl::StrCat(
            "Failed to seek .part file: ", FormatWinError(GetLastError())));
      }
    }

    std::vector<char> buf(kDownloadChunkBytes);
    bool io_ok = true;
    uint64_t received_this_attempt = 0;
    for (;;) {
      if (IsCancelled(cancel_flag)) {
        return absl::CancelledError("Cancelled");
      }
      DWORD bytes_read = 0;
      if (!WinHttpReadData(resp.request.h, buf.data(),
                           static_cast<DWORD>(buf.size()), &bytes_read)) {
        last_err = absl::UnavailableError(absl::StrCat(
            "WinHttpReadData failed: ", FormatWinError(GetLastError())));
        io_ok = false;
        break;
      }
      if (bytes_read == 0) break;

      DWORD total_written = 0;
      while (total_written < bytes_read) {
        DWORD written = 0;
        if (!WriteFile(fh.h, buf.data() + total_written,
                       bytes_read - total_written, &written, nullptr)) {
          return absl::InternalError(absl::StrCat(
              "WriteFile failed (disk full?): ", FormatWinError(GetLastError())));
        }
        total_written += written;
      }
      received_this_attempt += bytes_read;
      if (on_bytes_received) {
        on_bytes_received(bytes_read);
      }
    }

    // Close handle before hashing or renaming.
    CloseHandle(fh.h);
    fh.h = INVALID_HANDLE_VALUE;

    if (!io_ok) {
      continue;  // Resume from newly written .part bytes on next attempt.
    }

    // Check Content-Length match if server supplied one.
    if (resp.has_content_length && received_this_attempt < resp.content_length) {
      last_err = absl::UnavailableError("Truncated HTTP stream");
      continue;
    }

    // Verify SHA-256 of the downloaded .part file.
    auto hash_or = ComputeFileSha256(part_path, cancel_flag);
    if (!hash_or.ok()) {
      return hash_or.status();
    }
    if (*hash_or != expected_sha256) {
      LOG(ERROR) << "SHA-256 mismatch for " << dest_file_path
                 << ": expected=" << expected_sha256 << " got=" << *hash_or;
      DeleteFileW(wpart.c_str());
      last_err = absl::DataLossError(
          absl::StrCat("SHA-256 mismatch for ", dest_file_path));
      continue;
    }

    if (!MoveFileExW(wpart.c_str(), wdest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
      return absl::InternalError(absl::StrCat(
          "Failed to move verified file into place: ",
          FormatWinError(GetLastError())));
    }
    return absl::OkStatus();
  }

  return last_err.ok() ? absl::UnavailableError("Download failed") : last_err;
#else
  return absl::UnimplementedError("DownloadAndVerifyFile is Windows-only");
#endif
}

absl::Status DownloadPack(absl::string_view tier, absl::string_view dest_dir,
                          const std::atomic<bool>* cancel_flag,
                          ProgressCallback on_progress,
                          absl::string_view repo, absl::string_view branch) {
  auto report = [&](const DownloadProgress& p) {
    if (on_progress) on_progress(p);
  };

  DownloadProgress prog;
  prog.phase = DownloadProgress::Phase::kFetchingManifest;
  report(prog);

  auto manifest_or = FetchPackManifestInternal(tier, repo, branch, cancel_flag);
  if (!manifest_or.ok()) return manifest_or.status();
  std::vector<PackFileEntry> entries = std::move(manifest_or->entries);
  std::string raw_sums_text = std::move(manifest_or->raw_sums_text);

  // Ensure destination directory exists.
  {
    std::error_code ec;
    fs::create_directories(fs::u8path(std::string(dest_dir)), ec);
    if (ec) {
      return absl::PermissionDeniedError(absl::StrCat(
          "Failed to create destination directory ", dest_dir, ": ",
          ec.message()));
    }
  }

  // Compute total size and check which files are already verified or partially
  // downloaded.
  uint64_t total_bytes = 0;
  for (const auto& e : entries) {
    total_bytes += e.size_bytes;
  }

  prog.phase = DownloadProgress::Phase::kCheckingExisting;
  prog.total_files = static_cast<int>(entries.size());
  prog.bytes_total = total_bytes;
  report(prog);

  std::vector<bool> already_done(entries.size(), false);
  uint64_t completed_bytes = 0;
  uint64_t remaining_disk_needed = 0;

  for (size_t idx = 0; idx < entries.size(); ++idx) {
    if (IsCancelled(cancel_flag)) {
      return absl::CancelledError("Cancelled");
    }
    const auto& entry = entries[idx];
    prog.current_file_index = static_cast<int>(idx + 1);
    prog.current_filename = entry.filename;
    report(prog);

    std::string final_path = JoinPath(dest_dir, entry.filename);
    std::error_code ec;
    fs::path fp = fs::u8path(final_path);
    if (fs::is_regular_file(fp, ec)) {
      uint64_t sz = static_cast<uint64_t>(fs::file_size(fp, ec));
      bool size_matches = (entry.size_bytes == 0 || sz == entry.size_bytes);
      if (!ec && size_matches) {
        auto hash_or = ComputeFileSha256(final_path, cancel_flag);
        if (!hash_or.ok()) return hash_or.status();
        if (*hash_or == entry.expected_sha256) {
          already_done[idx] = true;
          completed_bytes += (entry.size_bytes > 0 ? entry.size_bytes : sz);
          prog.bytes_completed = completed_bytes;
          continue;
        }
      }
    }

    // Account for existing .part bytes in remaining disk estimate.
    uint64_t part_sz = 0;
    fs::path pp = fs::u8path(final_path + ".part");
    if (fs::is_regular_file(pp, ec)) {
      part_sz = static_cast<uint64_t>(fs::file_size(pp, ec));
      if (ec || (entry.size_bytes > 0 && part_sz > entry.size_bytes)) {
        part_sz = 0;
      }
    }
    if (entry.size_bytes > part_sz) {
      remaining_disk_needed += (entry.size_bytes - part_sz);
    }
    completed_bytes += part_sz;
    prog.bytes_completed = completed_bytes;
  }

  // Verify free disk space before transferring gigabytes.
  if (remaining_disk_needed > 0) {
    auto free_or = GetAvailableDiskSpace(dest_dir);
    if (free_or.ok() && *free_or < remaining_disk_needed + kDiskMarginBytes) {
      return absl::ResourceExhaustedError(absl::StrCat(
          "Insufficient disk space in ", dest_dir, ": need ",
          FormatBytes(remaining_disk_needed + kDiskMarginBytes),
          ", available ", FormatBytes(*free_or)));
    }
  }

  // Download each missing file sequentially with live speed calculation.
  auto speed_window_start = std::chrono::steady_clock::now();
  uint64_t speed_window_bytes = 0;
  double ema_speed = 0.0;
  auto last_report = std::chrono::steady_clock::now();

  for (size_t idx = 0; idx < entries.size(); ++idx) {
    if (already_done[idx]) continue;
    if (IsCancelled(cancel_flag)) {
      return absl::CancelledError("Cancelled");
    }

    const auto& entry = entries[idx];
    std::string final_path = JoinPath(dest_dir, entry.filename);
    std::string url = absl::StrCat("https://huggingface.co/", repo, "/resolve/",
                                   branch, "/", tier, "/", entry.filename);

    prog.phase = DownloadProgress::Phase::kDownloading;
    prog.current_file_index = static_cast<int>(idx + 1);
    prog.current_filename = entry.filename;
    prog.bytes_completed = completed_bytes;
    prog.bytes_total = total_bytes;
    prog.speed_bytes_per_sec = ema_speed;
    report(prog);

    auto status = DownloadAndVerifyFile(
        url, final_path, entry.expected_sha256, entry.size_bytes, cancel_flag,
        [&](uint64_t delta) {
          completed_bytes += delta;
          speed_window_bytes += delta;
          auto now = std::chrono::steady_clock::now();
          double dt = std::chrono::duration<double>(now - speed_window_start)
                          .count();
          if (dt >= 0.5) {
            double inst = static_cast<double>(speed_window_bytes) / dt;
            ema_speed = (ema_speed <= 0.0) ? inst : (0.35 * inst + 0.65 * ema_speed);
            speed_window_start = now;
            speed_window_bytes = 0;
          }
          if (std::chrono::duration<double>(now - last_report).count() >= 0.1) {
            last_report = now;
            prog.phase = DownloadProgress::Phase::kDownloading;
            prog.bytes_completed =
                total_bytes > 0 ? std::min(completed_bytes, total_bytes)
                                : completed_bytes;
            prog.speed_bytes_per_sec = ema_speed;
            report(prog);
          }
        });
    if (!status.ok()) return status;

    prog.phase = DownloadProgress::Phase::kVerifying;
    prog.bytes_completed =
        total_bytes > 0 ? std::min(completed_bytes, total_bytes)
                        : completed_bytes;
    prog.speed_bytes_per_sec = ema_speed;
    report(prog);
  }

  // Save the exact verified SHA256SUMS.txt bytes atomically so local
  // completeness checks verify against the pinned manifest digest.
  {
    std::string sums_path = JoinPath(dest_dir, "SHA256SUMS.txt");
    std::string sums_tmp = sums_path + ".tmp";
    {
      std::ofstream ofs(fs::u8path(sums_tmp),
                        std::ios::binary | std::ios::trunc);
      if (!ofs.good()) {
        return absl::PermissionDeniedError(
            absl::StrCat("Failed to write SHA256SUMS.txt.tmp in ", dest_dir));
      }
      ofs.write(raw_sums_text.data(),
                static_cast<std::streamsize>(raw_sums_text.size()));
      ofs.flush();
      if (!ofs.good()) {
        return absl::InternalError("Failed to flush SHA256SUMS.txt.tmp");
      }
    }
#ifdef _WIN32
    if (!MoveFileExW(Utf8ToWide(sums_tmp).c_str(),
                     Utf8ToWide(sums_path).c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      return absl::InternalError(absl::StrCat(
          "Failed to finalize SHA256SUMS.txt: ", FormatWinError(GetLastError())));
    }
#else
    std::error_code ec;
    fs::rename(fs::u8path(sums_tmp), fs::u8path(sums_path), ec);
    if (ec) return absl::InternalError(ec.message());
#endif
  }

  prog.phase = DownloadProgress::Phase::kCompleted;
  prog.bytes_completed = total_bytes;
  prog.bytes_total = total_bytes;
  prog.speed_bytes_per_sec = 0.0;
  report(prog);
  return absl::OkStatus();
}

bool ShutdownJasmineServer() {
  std::unique_ptr<mozc::client::ClientInterface> client =
      mozc::client::ClientFactory::NewClient();
  if (!client || !client->PingServer()) {
    return true;  // Already stopped.
  }
  bool ok = client->Shutdown();
  // Wait briefly for the server process to release mmap handles cleanly.
  for (int i = 0; i < 30; ++i) {
    if (!client->PingServer()) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  return ok;
}

absl::Status DeletePackForTier(absl::string_view tier,
                               absl::string_view config_path_override,
                               absl::string_view packs_root_override) {
  if (!IsSupportedTierId(tier)) {
    return absl::InvalidArgumentError(
        absl::StrCat("Unsupported pack tier: ", tier));
  }
  std::string pack_dir = packs_root_override.empty()
                             ? GetPackDirForTier(tier)
                             : JoinPath(packs_root_override, tier);
  if (pack_dir.empty()) {
    return absl::InternalError("Unable to resolve LocalAppData path");
  }
  if (packs_root_override.empty() && !IsAllowedPackDirectory(pack_dir)) {
    return absl::PermissionDeniedError(absl::StrCat(
        "Refusing to delete pack directory outside allowed location: ",
        pack_dir));
  }
  InstalledConfig cur =
      ReadInstalledConfig(config_path_override, packs_root_override);
  if (cur.detected_tier == tier) {
    if (auto st = ClearInstalledConfig(config_path_override); !st.ok()) {
      return st;
    }
    if (config_path_override.empty()) {
      ShutdownJasmineServer();
    }
  }

  std::error_code ec;
  fs::remove_all(fs::u8path(pack_dir), ec);
  if (ec) {
    return absl::PermissionDeniedError(absl::StrCat(
        "Failed to remove pack directory ", pack_dir, ": ", ec.message()));
  }
  return absl::OkStatus();
}

std::string FormatBytes(uint64_t bytes) {
  constexpr double kKiB = 1024.0;
  constexpr double kMiB = 1024.0 * 1024.0;
  constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
  double b = static_cast<double>(bytes);
  if (b >= kGiB) {
    return absl::StrFormat("%.2f GB", b / 1e9);
  }
  if (b >= kMiB) {
    return absl::StrFormat("%.1f MB", b / 1e6);
  }
  if (b >= kKiB) {
    return absl::StrFormat("%.1f KB", b / 1e3);
  }
  return absl::StrFormat("%llu B", static_cast<unsigned long long>(bytes));
}

}  // namespace mozc::gui::jasmine_data
