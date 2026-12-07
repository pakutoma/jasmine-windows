#include "converter/jasmine/mapped_file.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <utility>

#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace mozc::jasmine {
namespace {

#ifdef _WIN32
std::wstring Utf8ToWide(absl::string_view s) {
  if (s.empty()) return {};
  int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(),
                                   static_cast<int>(s.size()), nullptr, 0);
  if (needed <= 0) return {};
  std::wstring out(static_cast<size_t>(needed), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                      out.data(), needed);
  return out;
}
#endif

}  // namespace

MappedFile::~MappedFile() { Close(); }

MappedFile::MappedFile(MappedFile&& other) noexcept
    : data_(other.data_),
      size_(other.size_),
#ifdef _WIN32
      file_handle_(other.file_handle_),
      mapping_handle_(other.mapping_handle_)
#else
      fd_(other.fd_)
#endif
{
  other.data_ = nullptr;
  other.size_ = 0;
#ifdef _WIN32
  other.file_handle_ = nullptr;
  other.mapping_handle_ = nullptr;
#else
  other.fd_ = -1;
#endif
}

MappedFile& MappedFile::operator=(MappedFile&& other) noexcept {
  if (this != &other) {
    Close();
    data_ = other.data_;
    size_ = other.size_;
#ifdef _WIN32
    file_handle_ = other.file_handle_;
    mapping_handle_ = other.mapping_handle_;
    other.file_handle_ = nullptr;
    other.mapping_handle_ = nullptr;
#else
    fd_ = other.fd_;
    other.fd_ = -1;
#endif
    other.data_ = nullptr;
    other.size_ = 0;
  }
  return *this;
}

void MappedFile::Close() {
#ifdef _WIN32
  if (data_ != nullptr) {
    UnmapViewOfFile(data_);
    data_ = nullptr;
  }
  if (mapping_handle_ != nullptr) {
    CloseHandle(static_cast<HANDLE>(mapping_handle_));
    mapping_handle_ = nullptr;
  }
  if (file_handle_ != nullptr) {
    CloseHandle(static_cast<HANDLE>(file_handle_));
    file_handle_ = nullptr;
  }
#else
  if (data_ != nullptr && size_ > 0) {
    munmap(const_cast<uint8_t*>(data_), size_);
    data_ = nullptr;
  }
  if (fd_ >= 0) {
    close(fd_);
    fd_ = -1;
  }
#endif
  size_ = 0;
}

absl::StatusOr<MappedFile> MappedFile::Open(absl::string_view path,
                                            bool random_access) {
  MappedFile mf;
#ifdef _WIN32
  if (path.size() >= 2 &&
      ((path[0] == '\\' && path[1] == '\\') ||
       (path[0] == '/' && path[1] == '/'))) {
    return absl::InvalidArgumentError(
        absl::StrCat("UNC/device paths are not allowed: ", path));
  }
  std::wstring wpath = Utf8ToWide(path);
  const DWORD flags =
      random_access ? FILE_FLAG_RANDOM_ACCESS : FILE_ATTRIBUTE_NORMAL;
  HANDLE fh = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                          OPEN_EXISTING, flags, nullptr);
  if (fh == INVALID_HANDLE_VALUE) {
    return absl::NotFoundError(
        absl::StrCat("CreateFileW failed: ", path, " err=", GetLastError()));
  }
  if (GetFileType(fh) != FILE_TYPE_DISK) {
    CloseHandle(fh);
    return absl::InvalidArgumentError(
        absl::StrCat("Non-disk file is not allowed: ", path));
  }
  LARGE_INTEGER li{};
  if (!GetFileSizeEx(fh, &li) || li.QuadPart < 0) {
    DWORD err = GetLastError();
    CloseHandle(fh);
    return absl::InternalError(
        absl::StrCat("GetFileSizeEx failed: ", path, " err=", err));
  }
  mf.file_handle_ = fh;
  mf.size_ = static_cast<size_t>(li.QuadPart);
  if (mf.size_ == 0) {
    return mf;
  }
  HANDLE mh = CreateFileMappingW(fh, nullptr, PAGE_READONLY, 0, 0, nullptr);
  if (mh == nullptr) {
    DWORD err = GetLastError();
    mf.Close();
    return absl::InternalError(
        absl::StrCat("CreateFileMappingW failed: ", path, " err=", err));
  }
  mf.mapping_handle_ = mh;
  void* view = MapViewOfFile(mh, FILE_MAP_READ, 0, 0, 0);
  if (view == nullptr) {
    DWORD err = GetLastError();
    mf.Close();
    return absl::InternalError(
        absl::StrCat("MapViewOfFile failed: ", path, " err=", err));
  }
  mf.data_ = static_cast<const uint8_t*>(view);
  return mf;
#else
  std::string path_str(path);
  int fd = open(path_str.c_str(), O_RDONLY);
  if (fd < 0) {
    return absl::NotFoundError(absl::StrCat("open failed: ", path));
  }
  struct stat st{};
  if (fstat(fd, &st) != 0) {
    close(fd);
    return absl::InternalError(absl::StrCat("fstat failed: ", path));
  }
  mf.fd_ = fd;
  mf.size_ = static_cast<size_t>(st.st_size);
  if (mf.size_ == 0) {
    return mf;
  }
  void* view = mmap(nullptr, mf.size_, PROT_READ, MAP_PRIVATE, fd, 0);
  if (view == MAP_FAILED) {
    mf.Close();
    return absl::InternalError(absl::StrCat("mmap failed: ", path));
  }
  if (random_access) {
    madvise(view, mf.size_, MADV_RANDOM);
  }
  mf.data_ = static_cast<const uint8_t*>(view);
  return mf;
#endif
}

bool MappedFile::AdviseDontNeed() const {
#ifdef _WIN32
  return false;
#else
  if (data_ == nullptr || size_ == 0) return false;
  return madvise(const_cast<uint8_t*>(data_), size_, MADV_DONTNEED) == 0;
#endif
}

}  // namespace mozc::jasmine
