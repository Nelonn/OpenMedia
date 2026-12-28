#include <algorithm>
#include <cstring>
#include <fstream>
#include <openmedia/io.hpp>
#include <vector>

#if defined(_WIN32) && !defined(__MINGW32__)
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace openmedia {

#if defined(_WIN32) && !defined(__MINGW32__)
static auto utf8_to_wstring(const std::string& str) -> std::wstring {
  if (str.empty()) return {};
  int size = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), static_cast<int>(str.size()), nullptr, 0);
  if (size <= 0) return {};
  std::wstring result(size, 0);
  MultiByteToWideChar(CP_UTF8, 0, str.c_str(), static_cast<int>(str.size()), result.data(), size);
  return result;
}
#endif

#if defined(_WIN32) && !defined(__MINGW32__)
// Not over std::ifstream: the MSVC library reads a file 4 KiB per call however much is asked for,
// which costs a system call for every 4 KiB of a payload.
class FileInputStream final : public InputStream {
private:
  HANDLE file_ = INVALID_HANDLE_VALUE;
  std::string path_;
  int64_t size_ = 0;
  int64_t pos_ = 0;
  bool eof_ = false;

public:
  explicit FileInputStream(const std::string& filename)
      : path_(filename) {
    file_ = CreateFileW(utf8_to_wstring(filename).c_str(), GENERIC_READ,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
    LARGE_INTEGER size {};
    if (isValid() && GetFileSizeEx(file_, &size)) size_ = size.QuadPart;
  }

  ~FileInputStream() override {
    if (isValid()) CloseHandle(file_);
  }

  FileInputStream(const FileInputStream&) = delete;
  auto operator=(const FileInputStream&) -> FileInputStream& = delete;

  auto read(std::span<uint8_t> buffer) -> size_t override {
    if (!isValid()) return 0;

    size_t done = 0;
    while (done < buffer.size()) {
      constexpr size_t MAX_CALL = size_t {1} << 30; // the count is 32-bit
      const auto want = static_cast<DWORD>(std::min(buffer.size() - done, MAX_CALL));
      OVERLAPPED at {};
      at.Offset = static_cast<DWORD>(pos_);
      at.OffsetHigh = static_cast<DWORD>(pos_ >> 32);
      DWORD got = 0;
      if (!ReadFile(file_, buffer.data() + done, want, &got, &at) || got == 0) {
        eof_ = true;
        break;
      }
      done += got;
      pos_ += got;
    }
    return done;
  }

  auto tell() const -> int64_t override { return isValid() ? pos_ : -1; }

  auto isEOF() const -> bool override { return !isValid() || eof_; }

  auto isValid() const -> bool override { return file_ != INVALID_HANDLE_VALUE; }

  auto skip(size_t bytes) -> bool override {
    if (bytes == 0) return true;
    return seek(static_cast<int64_t>(bytes), Whence::CUR);
  }

  auto canSeek() const -> bool override { return true; }

  auto seek(int64_t pos, Whence whence) -> bool override {
    if (!isValid()) return false;

    int64_t base = 0;
    switch (whence) {
      case Whence::BEG: break;
      case Whence::CUR: base = pos_; break;
      case Whence::END: {
        // Asked again, not `size_`: the file may still be growing.
        LARGE_INTEGER size {};
        if (!GetFileSizeEx(file_, &size)) return false;
        base = size.QuadPart;
        break;
      }
      default: return false;
    }
    if (pos < -base) return false;
    pos_ = base + pos;
    eof_ = false;
    return true;
  }

  auto size() const -> int64_t override { return size_; }

  auto sourcePath() const -> std::string override { return path_; }
};
#else
class FileInputStream final : public InputStream {
private:
  std::ifstream file_stream_;
  std::string path_;
  int64_t size_;
  bool is_open_;

public:
  explicit FileInputStream(const std::string& filename)
      : path_(filename), size_(0), is_open_(false) {
    file_stream_.open(filename, std::ios::in | std::ios::binary);
    if (file_stream_.is_open()) {
      file_stream_.seekg(0, std::ios::end);
      size_ = static_cast<int64_t>(file_stream_.tellg());
      file_stream_.seekg(0, std::ios::beg);
      is_open_ = true;
    }
  }

  ~FileInputStream() override {
    if (is_open_) {
      file_stream_.close();
    }
  }

  auto read(std::span<uint8_t> buffer) -> size_t override {
    if (!is_open_) {
      return 0;
    }

    file_stream_.read(reinterpret_cast<char*>(buffer.data()), buffer.size());
    return static_cast<size_t>(file_stream_.gcount());
  }

  auto tell() const -> int64_t override {
    if (!is_open_) return -1;
    return static_cast<int64_t>(const_cast<std::ifstream&>(file_stream_).tellg());
  }

  auto isEOF() const -> bool override {
    return !is_open_ || file_stream_.eof();
  }

  auto isValid() const -> bool override {
    return is_open_;
  }

  auto skip(size_t bytes) -> bool override {
    if (bytes == 0) return true;
    return seek(bytes, Whence::CUR);
  }

  auto canSeek() const -> bool override {
    return true;
  }

  auto seek(int64_t pos, Whence whence) -> bool override {
    if (!is_open_) return false;

    std::ios_base::seekdir dir;
    switch (whence) {
      case Whence::BEG:
        dir = std::ios::beg;
        break;
      case Whence::CUR:
        dir = std::ios::cur;
        break;
      case Whence::END:
        dir = std::ios::end;
        break;
      default: return false;
    }

    file_stream_.clear();
    file_stream_.seekg(pos, dir);
    return !file_stream_.fail();
  }

  auto size() const -> int64_t override {
    return size_;
  }

  auto sourcePath() const -> std::string override { return path_; }
};
#endif

class MemoryInputStream final : public InputStream {
private:
  std::span<const uint8_t> data_;
  size_t pos_;

public:
  MemoryInputStream(std::span<const uint8_t> data)
      : data_(data), pos_(0) {}

  auto read(std::span<uint8_t> buffer) -> size_t override {
    size_t available = data_.size() - pos_;
    size_t to_read = std::min(buffer.size(), available);
    if (to_read > 0) {
      std::memcpy(buffer.data(), data_.data() + pos_, to_read);
      pos_ += to_read;
    }
    return to_read;
  }

  auto tell() const -> int64_t override { return pos_; }

  auto isEOF() const -> bool override { return pos_ >= data_.size(); }

  auto isValid() const -> bool override { return true; }

  auto skip(size_t bytes) -> bool override {
    return seek(static_cast<int64_t>(bytes), Whence::CUR);
  }

  auto canSeek() const -> bool override {
    return true;
  }

  auto seek(int64_t pos, Whence whence) -> bool override {
    int64_t new_pos = 0;
    switch (whence) {
      case Whence::BEG:
        new_pos = pos;
        break;
      case Whence::CUR:
        new_pos = static_cast<int64_t>(pos_) + pos;
        break;
      case Whence::END:
        new_pos = static_cast<int64_t>(data_.size()) + pos;
        break;
      default: return false;
    }

    if (new_pos < 0 || new_pos > static_cast<int64_t>(data_.size())) return false;
    pos_ = static_cast<size_t>(new_pos);
    return true;
  }

  auto size() const -> int64_t override {
    return data_.size();
  }
};

auto InputStream::createFileStream(const std::string& path) noexcept -> std::unique_ptr<InputStream> {
  auto stream = std::make_unique<FileInputStream>(path);
  return stream->isValid() ? std::move(stream) : nullptr;
}

auto InputStream::createMemoryStream(std::span<const uint8_t> data) noexcept -> std::unique_ptr<InputStream> {
  if (data.empty()) return nullptr;
  return std::make_unique<MemoryInputStream>(data);
}

class FileOutputStream final : public OutputStream {
private:
  // Read and write, so the muxers can move what they wrote.
  std::fstream file_stream_;
  bool is_open_;

public:
  explicit FileOutputStream(const std::string& filename)
      : is_open_(false) {
#if defined(_WIN32) && !defined(__MINGW32__)
    file_stream_.open(utf8_to_wstring(filename), std::ios::in | std::ios::out | std::ios::binary | std::ios::trunc);
#else
    file_stream_.open(filename, std::ios::in | std::ios::out | std::ios::binary | std::ios::trunc);
#endif
    if (file_stream_.is_open()) {
      is_open_ = true;
    }
  }

  ~FileOutputStream() override {
    if (is_open_) {
      file_stream_.close();
    }
  }

  auto write(std::span<const uint8_t> data) -> size_t override {
    if (!is_open_ || data.empty()) {
      return 0;
    }

    file_stream_.write(reinterpret_cast<const char*>(data.data()), data.size());
    return file_stream_.good() ? data.size() : 0;
  }

  auto tell() const -> int64_t override {
    if (!is_open_) return -1;
    return static_cast<int64_t>(const_cast<std::fstream&>(file_stream_).tellp());
  }

  auto isValid() const -> bool override {
    return is_open_ && file_stream_.good();
  }

  auto canSeek() const -> bool override {
    return true;
  }

  auto seek(int64_t pos, Whence whence) -> bool override {
    if (!is_open_) return false;

    std::ios_base::seekdir dir;
    switch (whence) {
      case Whence::BEG:
        dir = std::ios::beg;
        break;
      case Whence::CUR:
        dir = std::ios::cur;
        break;
      case Whence::END:
        dir = std::ios::end;
        break;
      default: return false;
    }

    file_stream_.clear();
    file_stream_.seekp(pos, dir);
    return !file_stream_.fail();
  }

  auto flush() -> bool override {
    if (!is_open_) return false;
    file_stream_.flush();
    return file_stream_.good();
  }

  auto canRead() const -> bool override {
    return is_open_;
  }

  // One position serves reading and writing; seek() goes between the two.
  auto read(std::span<uint8_t> data) -> size_t override {
    if (!is_open_ || data.empty()) return 0;
    file_stream_.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
    const auto n = static_cast<size_t>(file_stream_.gcount());
    // Reading up to the end is no fault of the stream: let the next seek() and write() go on.
    if (file_stream_.eof()) file_stream_.clear();
    return n;
  }
};

auto OutputStream::createFileStream(const std::string& path) noexcept -> std::unique_ptr<OutputStream> {
  auto stream = std::make_unique<FileOutputStream>(path);
  return stream->isValid() ? std::move(stream) : nullptr;
}

} // namespace openmedia
