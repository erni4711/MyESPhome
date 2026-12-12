#ifdef HATI_GIF_DECODER_IMPLEMENTATION
// Included after stb_image.h's implementation, which provides the incremental
// GIF decoder and the PSRAM-backed STBI_MALLOC/STBI_FREE functions.
class GalleryGifDecoder {
 public:
  enum class Result { FRAME, END, ERROR };

  GalleryGifDecoder(const uint8_t *data, size_t size)
      : data_(data), size_(size) {}

  ~GalleryGifDecoder() { reset(); }

  void set_input(const uint8_t *data, size_t size) {
    reset();
    data_ = data;
    size_ = size;
  }

  bool initialize(size_t max_pixels) {
    failure_reason_ = "Invalid or truncated GIF structure";
    if (!validate(max_pixels)) return false;
    frame_count_ = 0;
    transparent_canvas_ = false;
    state_ = static_cast<stbi__gif *>(STBI_MALLOC(sizeof(stbi__gif)));
    if (state_ == nullptr) {
      failure_reason_ = "Unable to allocate GIF decoder state in PSRAM";
      return false;
    }
    std::memset(state_, 0, sizeof(*state_));
    stbi__start_mem(&context_, data_, static_cast<int>(size_));
    failure_reason_ = "";
    return true;
  }

  Result next() {
    if (state_ == nullptr) {
      failure_reason_ = "GIF decoder is not initialized";
      return Result::ERROR;
    }
    const bool first_frame = state_->out == nullptr;
    if (state_->out != nullptr) {
      const int disposal = (state_->eflags >> 2) & 7;
      if (disposal == 2) {
        const uint8_t *color = background_;
        const uint8_t transparent[4] = {};
        const uint8_t opaque_black[4] = {0, 0, 0, 255};
        if ((state_->eflags & 1) != 0)
          color = transparent_canvas_ ? transparent : opaque_black;
        const int left = state_->start_x / 4;
        const int top = state_->start_y / state_->line_size;
        const int right = state_->max_x / 4;
        const int bottom = state_->max_y / state_->line_size;
        for (int y = top; y < bottom; ++y) {
          for (int x = left; x < right; ++x)
            std::memcpy(state_->out + (y * state_->w + x) * 4, color, 4);
        }
      } else if (disposal == 3 &&
                 (frame_count_ > 1 || transparent_canvas_)) {
        std::memcpy(state_->out, state_->background,
                    static_cast<size_t>(state_->w) * state_->h * 4);
      }
      state_->eflags &= ~0x1c;
    }
    int components = 0;
    stbi_uc *frame = stbi__gif_load_next(&context_, state_, &components, 4,
                                         nullptr);
    if (frame == reinterpret_cast<stbi_uc *>(&context_)) return Result::END;
    if (frame == nullptr) {
      failure_reason_ = stbi_failure_reason() ? stbi_failure_reason() : "GIF frame decode failed";
      return Result::ERROR;
    }
    ++frame_count_;
    if (first_frame) transparent_canvas_ = (state_->eflags & 1) != 0;
    if (first_frame && (state_->eflags & 1) == 0) {
      const size_t count = static_cast<size_t>(state_->w) * state_->h;
      for (size_t i = 0; i < count; ++i) {
        std::memcpy(state_->background + i * 4, background_, 4);
        if (!state_->history[i])
          std::memcpy(state_->out + i * 4, background_, 4);
      }
    }
    return Result::FRAME;
  }

  bool restart() {
    reset();
    return initialize(max_pixels_);
  }

  const uint8_t *pixels() const { return state_->out; }
  int width() const { return state_->w; }
  int height() const { return state_->h; }
  int delay_ms() const { return std::max(20, state_->delay); }
  int repeat_count() const { return repeat_count_; }
  const char *failure_reason() const { return failure_reason_; }

 private:
  const char *failure_reason_ = "";
  void reset() {
    if (state_ == nullptr) return;
    STBI_FREE(state_->out);
    STBI_FREE(state_->background);
    STBI_FREE(state_->history);
    STBI_FREE(state_);
    state_ = nullptr;
  }

  bool validate(size_t max_pixels) {
    max_pixels_ = max_pixels;
    repeat_count_ = -1;
    if (size_ < 13 || size_ > static_cast<size_t>(INT_MAX) ||
        (std::memcmp(data_, "GIF87a", 6) != 0 &&
         std::memcmp(data_, "GIF89a", 6) != 0))
      return false;
    const unsigned width = data_[6] | (data_[7] << 8);
    const unsigned height = data_[8] | (data_[9] << 8);
    if (width == 0 || height == 0 || width > max_pixels / height) {
      failure_reason_ = "GIF dimensions are zero or exceed the pixel limit";
      return false;
    }
    size_t pos = 13;
    const unsigned flags = data_[10];
    if (flags & 0x80) {
      const size_t bytes = 3U * (2U << (flags & 7));
      if (bytes > size_ - pos) return false;
      const unsigned background_index = data_[11];
      if (background_index < bytes / 3) {
        const uint8_t *color = data_ + pos + background_index * 3;
        background_[0] = color[0];
        background_[1] = color[1];
        background_[2] = color[2];
        background_[3] = 255;
      }
      pos += bytes;
    }
    bool has_frame = false;
    while (pos < size_) {
      const uint8_t tag = data_[pos++];
      if (tag == 0x3b) return has_frame;
      if (tag == 0x21) {
        if (pos == size_) return false;
        const uint8_t extension = data_[pos++];
        if (extension == 0xf9 &&
            (size_ - pos < 6 || data_[pos] != 4 || data_[pos + 5] != 0))
          return false;
        if (extension == 0xff && size_ - pos >= 17 && data_[pos] == 11 &&
            (std::memcmp(data_ + pos + 1, "NETSCAPE2.0", 11) == 0 ||
             std::memcmp(data_ + pos + 1, "ANIMEXTS1.0", 11) == 0) &&
            data_[pos + 12] == 3 && data_[pos + 13] == 1) {
          repeat_count_ = data_[pos + 14] | (data_[pos + 15] << 8);
        }
      } else if (tag == 0x2c) {
        if (size_ - pos < 9) return false;
        const unsigned x = data_[pos] | (data_[pos + 1] << 8);
        const unsigned y = data_[pos + 2] | (data_[pos + 3] << 8);
        const unsigned w = data_[pos + 4] | (data_[pos + 5] << 8);
        const unsigned h = data_[pos + 6] | (data_[pos + 7] << 8);
        const unsigned local_flags = data_[pos + 8];
        pos += 9;
        if (w == 0 || h == 0 || x + w > width || y + h > height)
          return false;
        if (local_flags & 0x80) {
          const size_t bytes = 3U * (2U << (local_flags & 7));
          if (bytes > size_ - pos) return false;
          pos += bytes;
        } else if (!(flags & 0x80)) {
          return false;
        }
        if (pos == size_ || data_[pos] < 2 || data_[pos] > 8) return false;
        ++pos;
        has_frame = true;
      } else {
        return false;
      }
      bool terminated = false;
      while (pos < size_) {
        const size_t length = data_[pos++];
        if (length == 0) {
          terminated = true;
          break;
        }
        if (length > size_ - pos) return false;
        pos += length;
      }
      if (!terminated) return false;
    }
    return false;
  }

  const uint8_t *data_;
  size_t size_;
  size_t max_pixels_ = 0;
  size_t frame_count_ = 0;
  int repeat_count_ = -1;
  bool transparent_canvas_ = false;
  uint8_t background_[4] = {};
  stbi__context context_{};
  stbi__gif *state_ = nullptr;
};
#endif
