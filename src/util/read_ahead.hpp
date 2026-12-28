#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <openmedia/io.hpp>

namespace openmedia {

/**
 * Reads payloads that lie in several runs, each read forwards: the tracks of an interleaved file.
 *
 * One window would be thrown away at every step from one track's run to another's, so there are
 * a few, and any track's read may be answered from any of them. A window starts small, so a lone
 * read after a seek stays cheap, and doubles each time reading goes on from its end.
 */
class ReadAhead {
  static constexpr size_t MIN_WINDOW = size_t {16} << 10;
  static constexpr size_t MAX_WINDOW = size_t {256} << 10;
  // What is left of a payload this large goes straight to its destination, not through a window.
  static constexpr size_t DIRECT = size_t {64} << 10;

  struct Window {
    std::unique_ptr<uint8_t[]> data;
    size_t capacity = 0;
    size_t pos = 0;
    size_t size = 0;      // 0 after a direct read, when `pos` is where that ended
    size_t next_load = 0; // 0 while the window has never been used
    uint64_t last_use = 0;
  };

  InputStream* input_ = nullptr;
  size_t stream_size_ = 0;
  std::array<Window, 8> windows_;
  uint64_t clock_ = 0;

  auto windowHolding(size_t pos) -> Window* {
    for (Window& w : windows_) {
      if (pos >= w.pos && pos - w.pos < w.size) return &w;
    }
    return nullptr;
  }

  // The window whose run `pos` continues, or else the one unused for longest.
  auto windowToFill(size_t pos) -> Window& {
    Window* oldest = &windows_[0];
    for (Window& w : windows_) {
      if (w.next_load != 0 && w.pos + w.size == pos) return w;
      if (w.last_use < oldest->last_use) oldest = &w;
    }
    oldest->next_load = MIN_WINDOW;
    return *oldest;
  }

  auto readInput(size_t pos, uint8_t* dst, size_t n) -> size_t {
    if (!input_->seek(static_cast<int64_t>(pos), Whence::BEG)) return 0;
    return input_->read({dst, n});
  }

public:
  ReadAhead() = default;
  ReadAhead(InputStream* input, size_t stream_size) : input_(input), stream_size_(stream_size) {}

  auto read(size_t pos, uint8_t* dst, size_t n) -> bool {
    if (!input_ || n > stream_size_ || pos > stream_size_ - n) return false;

    while (n > 0) {
      if (Window* w = windowHolding(pos)) {
        const size_t at = pos - w->pos;
        const size_t take = std::min(n, w->size - at);
        memcpy(dst, w->data.get() + at, take);
        w->last_use = ++clock_;
        pos += take;
        dst += take;
        n -= take;
        continue;
      }

      Window& w = windowToFill(pos);
      w.last_use = ++clock_;
      w.size = 0;
      const size_t load = std::min(w.next_load, stream_size_ - pos);
      w.next_load = std::min(w.next_load * 2, MAX_WINDOW);

      if (n >= DIRECT) {
        const bool complete = readInput(pos, dst, n) == n;
        w.pos = pos + n;
        return complete;
      }

      if (w.capacity < load) {
        w.data = std::make_unique_for_overwrite<uint8_t[]>(load);
        w.capacity = load;
      }
      w.pos = pos;
      w.size = readInput(pos, w.data.get(), load);
      if (w.size == 0) return false;
    }
    return true;
  }
};

} // namespace openmedia
