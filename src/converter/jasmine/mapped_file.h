#ifndef MOZC_CONVERTER_JASMINE_MAPPED_FILE_H_
#define MOZC_CONVERTER_JASMINE_MAPPED_FILE_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"

namespace mozc::jasmine {

// Cross-platform read-only 64-bit memory-mapped file (single contiguous view).
class MappedFile {
 public:
  MappedFile() = default;
  ~MappedFile();

  MappedFile(const MappedFile&) = delete;
  MappedFile& operator=(const MappedFile&) = delete;
  MappedFile(MappedFile&& other) noexcept;
  MappedFile& operator=(MappedFile&& other) noexcept;

  // Opens `path` as a read-only memory mapping.
  // When `random_access` is true, advises the OS to disable sequential
  // read-ahead (FILE_FLAG_RANDOM_ACCESS on Windows, MADV_RANDOM on POSIX).
  static absl::StatusOr<MappedFile> Open(absl::string_view path,
                                         bool random_access = false);

  // Releases clean page-cache pages on POSIX via madvise(MADV_DONTNEED).
  // No-op returning false on Windows or empty mappings.
  bool AdviseDontNeed() const;

  const uint8_t* data() const { return data_; }
  size_t size() const { return size_; }
  bool empty() const { return size_ == 0; }

  bool HasRange(size_t byte_offset, size_t length) const {
    return byte_offset <= size_ && size_ - byte_offset >= length;
  }

  template <typename T>
  T ReadAtByte(size_t byte_offset) const {
    if (!HasRange(byte_offset, sizeof(T))) {
      return T{};
    }
    T v;
    std::memcpy(&v, data_ + byte_offset, sizeof(T));
    return v;
  }

  int32_t Int32(size_t index) const {
    if (index > size_ / 4) return 0;
    return ReadAtByte<int32_t>(index * 4);
  }
  uint32_t UInt32(size_t index) const {
    if (index > size_ / 4) return 0;
    return ReadAtByte<uint32_t>(index * 4);
  }
  uint16_t UInt16AtByte(size_t byte_offset) const {
    return ReadAtByte<uint16_t>(byte_offset);
  }
  int32_t Int32AtByte(size_t byte_offset) const {
    return ReadAtByte<int32_t>(byte_offset);
  }
  uint32_t UInt32AtByte(size_t byte_offset) const {
    return ReadAtByte<uint32_t>(byte_offset);
  }
  uint64_t UInt64AtByte(size_t byte_offset) const {
    return ReadAtByte<uint64_t>(byte_offset);
  }
  int64_t Int64AtByte(size_t byte_offset) const {
    return ReadAtByte<int64_t>(byte_offset);
  }
  float Float(size_t index) const {
    if (index > size_ / 4) return 0.0f;
    return ReadAtByte<float>(index * 4);
  }
  uint8_t Byte(size_t byte_offset) const {
    return byte_offset < size_ ? data_[byte_offset] : 0;
  }
  int8_t SByte(size_t byte_offset) const {
    return byte_offset < size_ ? static_cast<int8_t>(data_[byte_offset]) : 0;
  }

  // Bounds-safe 32-bit/64-bit little-endian reads near EOF (zero-padded past
  // `size_`), matching KkcBTables.kt intAtSafe / longAtSafe.
  uint32_t UInt32AtByteSafe(size_t byte_offset) const {
    if (HasRange(byte_offset, 4)) {
      uint32_t v;
      std::memcpy(&v, data_ + byte_offset, sizeof(v));
      return v;
    }
    if (byte_offset >= size_) return 0;
    const size_t avail = std::min<size_t>(4, size_ - byte_offset);
    uint32_t v = 0;
    for (size_t i = 0; i < avail; ++i) {
      v |= static_cast<uint32_t>(data_[byte_offset + i]) << (i * 8);
    }
    return v;
  }

  uint64_t UInt64AtByteSafe(size_t byte_offset) const {
    if (HasRange(byte_offset, 8)) {
      uint64_t v;
      std::memcpy(&v, data_ + byte_offset, sizeof(v));
      return v;
    }
    if (byte_offset >= size_) return 0;
    const size_t avail = std::min<size_t>(8, size_ - byte_offset);
    uint64_t v = 0;
    for (size_t i = 0; i < avail; ++i) {
      v |= static_cast<uint64_t>(data_[byte_offset + i]) << (i * 8);
    }
    return v;
  }

 private:
  void Close();

  const uint8_t* data_ = nullptr;
  size_t size_ = 0;
#ifdef _WIN32
  void* file_handle_ = nullptr;
  void* mapping_handle_ = nullptr;
#else
  int fd_ = -1;
#endif
};

}  // namespace mozc::jasmine

#endif  // MOZC_CONVERTER_JASMINE_MAPPED_FILE_H_
