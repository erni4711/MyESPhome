#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>

namespace hatiserve {

struct ZipEntry {
  char name[256];
  uint32_t size;
  uint32_t crc;
  uint32_t offset;
};

class StoredZipWriter {
 public:
  using Sink = bool (*)(void *, const uint8_t *, size_t);

  StoredZipWriter(Sink sink, void *context) : sink_(sink), context_(context) {}

  bool add(ZipEntry &entry, FILE *file, uint8_t *buffer, size_t capacity) {
    const size_t name_length = std::strlen(entry.name);
    if (position_ > UINT32_MAX || name_length > UINT16_MAX || capacity == 0)
      return false;
    entry.offset = static_cast<uint32_t>(position_);
    uint8_t header[30] = {};
    put32(header, 0x04034b50);
    put16(header + 4, 20);
    put16(header + 6, 0x0808);  // UTF-8 names; CRC and sizes follow the data.
    put16(header + 12, 0x0021);  // 1980-01-01
    put16(header + 26, static_cast<uint16_t>(name_length));
    if (!write(header, sizeof(header)) ||
        !write(reinterpret_cast<const uint8_t *>(entry.name), name_length))
      return false;

    uint32_t crc = UINT32_MAX;
    uint32_t remaining = entry.size;
    while (remaining > 0) {
      const size_t count = std::min<size_t>(remaining, capacity);
      if (fread(buffer, 1, count, file) != count) return false;
      for (size_t i = 0; i < count; ++i)
        crc = CRC_TABLE[(crc ^ buffer[i]) & 0xff] ^ (crc >> 8);
      if (!write(buffer, count)) return false;
      remaining -= static_cast<uint32_t>(count);
    }
    if (fgetc(file) != EOF || ferror(file)) return false;
    entry.crc = crc ^ UINT32_MAX;
    uint8_t descriptor[16] = {};
    put32(descriptor, 0x08074b50);
    put32(descriptor + 4, entry.crc);
    put32(descriptor + 8, entry.size);
    put32(descriptor + 12, entry.size);
    return write(descriptor, sizeof(descriptor));
  }

  bool finish(const ZipEntry *entries, size_t count) {
    if (position_ > UINT32_MAX || count > UINT16_MAX) return false;
    const uint32_t start = static_cast<uint32_t>(position_);
    for (size_t i = 0; i < count; ++i) {
      const auto &entry = entries[i];
      const size_t name_length = std::strlen(entry.name);
      uint8_t header[46] = {};
      put32(header, 0x02014b50);
      put16(header + 4, 20);
      put16(header + 6, 20);
      put16(header + 8, 0x0808);
      put16(header + 14, 0x0021);
      put32(header + 16, entry.crc);
      put32(header + 20, entry.size);
      put32(header + 24, entry.size);
      put16(header + 28, static_cast<uint16_t>(name_length));
      put32(header + 42, entry.offset);
      if (!write(header, sizeof(header)) ||
          !write(reinterpret_cast<const uint8_t *>(entry.name), name_length))
        return false;
    }
    uint8_t end[22] = {};
    put32(end, 0x06054b50);
    put16(end + 8, static_cast<uint16_t>(count));
    put16(end + 10, static_cast<uint16_t>(count));
    put32(end + 12, static_cast<uint32_t>(position_) - start);
    put32(end + 16, start);
    return write(end, sizeof(end));
  }

 private:
  static constexpr std::array<uint32_t, 256> CRC_TABLE = [] {
    std::array<uint32_t, 256> table = {};
    for (uint32_t i = 0; i < table.size(); ++i) {
      uint32_t crc = i;
      for (unsigned bit = 0; bit < 8; ++bit)
        crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320U : 0);
      table[i] = crc;
    }
    return table;
  }();

  static void put16(uint8_t *target, uint16_t value) {
    target[0] = static_cast<uint8_t>(value);
    target[1] = static_cast<uint8_t>(value >> 8);
  }
  static void put32(uint8_t *target, uint32_t value) {
    put16(target, static_cast<uint16_t>(value));
    put16(target + 2, static_cast<uint16_t>(value >> 16));
  }
  bool write(const uint8_t *data, size_t size) {
    if (size > UINT32_MAX - position_ || !sink_(context_, data, size)) return false;
    position_ += size;
    return true;
  }

  Sink sink_;
  void *context_;
  uint64_t position_ = 0;
};

}  // namespace hatiserve
