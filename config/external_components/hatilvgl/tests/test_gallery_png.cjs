const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const {spawnSync} = require('node:child_process');
const test = require('node:test');
const zlib = require('node:zlib');

const harness = `
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
static std::unordered_map<void *, size_t> allocations;
static int calls = 0, fail_at = -1;
static size_t budget = static_cast<size_t>(-1);
static size_t allocation_limit = static_cast<size_t>(-1);
static size_t used() {
  size_t total = 0;
  for (const auto &allocation : allocations) total += allocation.second;
  return total;
}
static void *test_malloc(size_t n) {
  if (calls++ == fail_at) return nullptr;
  if (n > allocation_limit || n > budget - used()) return nullptr;
  void *p = malloc(n);
  if (p) allocations[p] = n;
  return p;
}
static void test_free(void *p) {
  if (p) { if (allocations.erase(p) != 1) std::abort(); free(p); }
}
static void *test_realloc(void *p, size_t n) {
  if (calls++ == fail_at) return nullptr;
  const size_t old_size = p ? allocations.at(p) : 0;
  if (n > allocation_limit || n > budget - (used() - old_size)) return nullptr;
  void *result = realloc(p, n);
  if (result) { allocations.erase(p); allocations[result] = n; }
  return result;
}
#define STBI_MALLOC test_malloc
#define STBI_REALLOC test_realloc
#define STBI_FREE test_free
#define STBI_ONLY_PNG
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
static std::vector<unsigned char> read_file(const std::string &name) {
  FILE *f = fopen(name.c_str(), "rb");
  if (!f) std::abort();
  fseek(f, 0, SEEK_END); size_t n = ftell(f); rewind(f);
  std::vector<unsigned char> data(n);
  if (fread(data.data(), 1, n, f) != n) std::abort();
  fclose(f); return data;
}
static bool decode_png(const std::vector<unsigned char> &data,
                       const std::vector<unsigned char> &expected, int width, int height) {
  const auto original = data;
  int x = 0, y = 0;
  auto *pixels = stbi__png_load_rgb565_from_memory(data.data(), data.size(), &x, &y);
  if (data != original) std::abort();
  if (pixels) {
    if (x != width || y != height || allocations.at(pixels) != expected.size() / 3 * 2) std::abort();
    for (size_t i = 0; i < expected.size() / 3; ++i) {
      uint16_t actual;
      memcpy(&actual, pixels + i * 2, 2);
      const uint16_t wanted = (expected[i * 3] >> 3) << 11 |
                             (expected[i * 3 + 1] >> 2) << 5 | (expected[i * 3 + 2] >> 3);
      if (actual != wanted) std::abort();
    }
  }
  const bool success = pixels != nullptr;
  test_free(pixels);
  if (!allocations.empty()) std::abort();
  return success;
}
static bool decode(const std::vector<unsigned char> &data,
                   const std::vector<unsigned char> &expected, int api) {
  int size = -1;
  const char *input = reinterpret_cast<const char *>(data.data());
  char *output = nullptr;
  std::vector<char> borrowed(expected.size());
  if (api == 0) output = stbi_zlib_decode_malloc_guesssize(input, data.size(), 8, &size);
  if (api == 1) output = stbi_zlib_decode_malloc(input, data.size(), &size);
  if (api == 2) output = stbi_zlib_decode_malloc_guesssize_headerflag(input, data.size(), 8, &size, 1);
  if (api == 3) output = stbi_zlib_decode_malloc_guesssize_headerflag(input, data.size(), 8, &size, 0);
  if (api == 4) output = stbi_zlib_decode_noheader_malloc(input, data.size(), &size);
  if (api == 5) size = stbi_zlib_decode_buffer(borrowed.data(), borrowed.size(), input, data.size());
  if (api == 6) size = stbi_zlib_decode_noheader_buffer(borrowed.data(), borrowed.size(), input, data.size());
  if (api == 7) {
    int width = 0, height = 0, channels = 0;
    output = reinterpret_cast<char *>(stbi_load_from_memory(data.data(), data.size(), &width, &height, &channels, 3));
    if (output && (width != 128 || height != 128)) std::abort();
    size = width * height * 3;
  }
  const bool success = api == 5 || api == 6 ? size >= 0 : output != nullptr;
  if (success && (size != static_cast<int>(expected.size()) ||
      memcmp(output ? output : borrowed.data(), expected.data(), expected.size()) != 0))
    std::abort();
  test_free(output);
  if (!allocations.empty()) std::abort();
  return success;
}
int main(int argc, char **argv) {
  if (argc != 2 && argc != 3) return 1;
  const std::string root = argv[1];
  if (argc == 3) {
    budget = 11 * 1024 * 1024;
    allocation_limit = 10 * 1024 * 1024;
    const auto expected = read_file(root + "/large-pixels.bin");
    for (const char *name : {"/large.png", "/large-rgba.png"}) {
      if (!decode_png(read_file(root + name), expected, 1920, 1080)) {
        fprintf(stderr, "PNG decode failed under 11 MiB: %s\\n", stbi_failure_reason()); return 8;
      }
    }
    return allocations.empty() ? 0 : 10;
  }
  const auto expected = read_file(root + "/payload.bin");
  const auto pixels = read_file(root + "/pixels.bin");
  for (int api = 0; api <= 7; ++api) {
    const auto data = read_file(root + (api == 7 ? "/image.png" :
                           api == 3 || api == 4 || api == 6 ? "/raw.bin" : "/dynamic.bin"));
    const auto &result = api == 7 ? pixels : expected;
    calls = 0; fail_at = -1;
    if (!decode(data, result, api)) return 2;
    const int count = calls;
    for (int fail = 0; fail < count; ++fail) {
      calls = 0; fail_at = fail;
      if (decode(data, result, api)) return 3;
      const char *reason = stbi_failure_reason();
      if (!reason || strcmp(reason, "outofmem") != 0) return 4;
    }
    fail_at = -1;
  }
  const auto png = read_file(root + "/image.png");
  calls = 0; fail_at = -1;
  if (!decode_png(png, pixels, 128, 128)) return 11;
  const int png_calls = calls;
  for (int fail = 0; fail < png_calls; ++fail) {
    calls = 0; fail_at = fail;
    if (decode_png(png, pixels, 128, 128) || strcmp(stbi_failure_reason(), "outofmem")) return 12;
  }
  fail_at = -1;
  auto truncated = png;
  truncated.resize(truncated.size() - 30);
  if (decode_png(truncated, pixels, 128, 128) || strcmp(stbi_failure_reason(), "outofdata")) return 13;
  if (decode_png(read_file(root + "/bad-filter.png"), pixels, 128, 128) ||
      strcmp(stbi_failure_reason(), "invalid filter")) return 17;
  for (const char *name : {"/gray.png", "/grayalpha.png", "/gray4.png", "/rgb16.png",
                           "/rgba16.png", "/palette.png", "/trans.png", "/adam7.png"}) {
    const auto data = read_file(root + name);
    int width = 0, height = 0, channels = 0;
    auto *standard = stbi_load_from_memory(data.data(), data.size(), &width, &height, &channels, 3);
    if (!standard) return 14;
    std::vector<unsigned char> wanted(standard, standard + width * height * 3);
    test_free(standard);
    calls = 0;
    if (!decode_png(data, wanted, width, height)) return 15;
    const int count = calls;
    for (int fail = 0; fail < count; ++fail) {
      calls = 0; fail_at = fail;
      if (decode_png(data, wanted, width, height) || strcmp(stbi_failure_reason(), "outofmem")) return 16;
    }
    fail_at = -1;
  }
  for (const char *name : {"/fixed.bin", "/stored.bin"}) {
    if (!decode(read_file(root + name), expected, 0)) return 5;
  }
  const auto dynamic = read_file(root + "/dynamic.bin");
  char small[1];
  if (stbi_zlib_decode_buffer(small, sizeof(small),
      reinterpret_cast<const char *>(dynamic.data()), dynamic.size()) != -1 || !allocations.empty())
    return 6;
  const unsigned char corrupt[] = {0x78, 0x9c, 0x05, 0, 0, 0, 0};
  int outlen = 0;
  char *out = stbi_zlib_decode_malloc(reinterpret_cast<const char *>(corrupt), sizeof(corrupt), &outlen);
  if (out || !allocations.empty() || strcmp(stbi_failure_reason(), "bad codelengths") != 0) return 7;
}
`;

function chunk(type, data) {
  const body = Buffer.concat([Buffer.from(type), data]);
  let crc = 0xffffffff;
  for (const byte of body) {
    crc ^= byte;
    for (let bit = 0; bit < 8; bit++) crc = (crc >>> 1) ^ ((crc & 1) ? 0xedb88320 : 0);
  }
  const header = Buffer.alloc(4);
  const trailer = Buffer.alloc(4);
  header.writeUInt32BE(data.length);
  trailer.writeUInt32BE((crc ^ 0xffffffff) >>> 0);
  return Buffer.concat([header, body, trailer]);
}

function pngRows(pixels, width, height, channels, depth, filters) {
  const rowBytes = Math.ceil(width * channels * depth / 8);
  const bpp = Math.max(1, Math.ceil(channels * depth / 8));
  const rows = Buffer.alloc(height * (rowBytes + 1));
  for (let y = 0; y < height; y++) {
    pixels.copy(rows, y * (rowBytes + 1) + 1, y * rowBytes, (y + 1) * rowBytes);
    if (filters) {
      const filter = y % 5;
      rows[y * (rowBytes + 1)] = filter;
      for (let x = 0; x < rowBytes; x++) {
        const a = x >= bpp ? pixels[y * rowBytes + x - bpp] : 0;
        const b = y > 0 ? pixels[(y - 1) * rowBytes + x] : 0;
        const c = y > 0 && x >= bpp ? pixels[(y - 1) * rowBytes + x - bpp] : 0;
        const p = a + b - c;
        const pa = Math.abs(p - a), pb = Math.abs(p - b), pc = Math.abs(p - c);
        const predictor = filter === 1 ? a : filter === 2 ? b : filter === 3 ? (a + b) >>> 1 :
          filter === 4 ? (pa <= pb && pa <= pc ? a : pb <= pc ? b : c) : 0;
        rows[y * (rowBytes + 1) + 1 + x] = pixels[y * rowBytes + x] - predictor;
      }
    }
  }
  return rows;
}

function makePng(pixels, width, height, channels,
  {split = false, chunkSize = 4093, filters = false, depth = 8, palette, transparency, interlaced = false} = {}) {
  let rows = pngRows(pixels, width, height, channels, depth, filters);
  if (interlaced) {
    assert.equal(depth, 8);
    const passes = [];
    for (const [x0, y0, dx, dy] of [[0, 0, 8, 8], [4, 0, 8, 8], [0, 4, 4, 8],
      [2, 0, 4, 4], [0, 2, 2, 4], [1, 0, 2, 2], [0, 1, 1, 2]]) {
      const w = Math.max(0, Math.ceil((width - x0) / dx));
      const h = Math.max(0, Math.ceil((height - y0) / dy));
      if (!w || !h) continue;
      const data = Buffer.alloc(w * h * channels);
      for (let y = 0; y < h; y++) {
        for (let x = 0; x < w; x++) {
          const source = ((y0 + y * dy) * width + x0 + x * dx) * channels;
          pixels.copy(data, (y * w + x) * channels, source, source + channels);
        }
      }
      passes.push(pngRows(data, w, h, channels, depth, filters));
    }
    rows = Buffer.concat(passes);
  }
  const header = Buffer.alloc(13);
  header.writeUInt32BE(width); header.writeUInt32BE(height, 4);
  header[8] = depth;
  header[9] = palette ? 3 : {1: 0, 2: 4, 3: 2, 4: 6}[channels];
  header[12] = interlaced ? 1 : 0;
  const idat = zlib.deflateSync(rows);
  const chunks = [];
  if (split) {
    chunks.push(chunk('IDAT', idat.subarray(0, 1)), chunk('IDAT', idat.subarray(1, 3)));
    for (let offset = 3; offset < idat.length; offset += chunkSize) {
      chunks.push(chunk('IDAT', idat.subarray(offset, offset + chunkSize)));
    }
  } else {
    chunks.push(chunk('IDAT', idat));
  }
  return {idat, png: Buffer.concat([
    Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]),
    chunk('IHDR', header),
    ...(palette ? [chunk('PLTE', palette)] : []),
    ...(transparency ? [chunk('tRNS', transparency)] : []),
    ...chunks, chunk('IEND', Buffer.alloc(0)),
  ])};
}

function writeFormatFixtures(temp) {
  const width = 13, height = 7;
  for (const [name, channels, depth] of [['gray', 1, 8], ['grayalpha', 2, 8],
    ['rgb16', 3, 16], ['rgba16', 4, 16], ['trans', 3, 8], ['adam7', 4, 8]]) {
    const pixels = Buffer.alloc(width * height * channels * (depth / 8));
    for (let i = 0; i < pixels.length; i++) pixels[i] = (i * 37 + 29) & 255;
    const transparency = name === 'trans' ? Buffer.from([0, pixels[0], 0, pixels[1], 0, pixels[2]]) : undefined;
    fs.writeFileSync(path.join(temp, `${name}.png`), makePng(pixels, width, height, channels,
      {depth, filters: true, split: true, transparency, interlaced: name === 'adam7'}).png);
  }
  for (const [name, depth] of [['gray4', 4], ['palette', 2]]) {
    const rowBytes = Math.ceil(width * depth / 8);
    const pixels = Buffer.alloc(rowBytes * height);
    for (let y = 0; y < height; y++) {
      for (let x = 0; x < width; x++) {
        const value = (x + y) % (1 << depth);
        pixels[y * rowBytes + Math.floor(x * depth / 8)] |= value << (8 - depth - x * depth % 8);
      }
    }
    const palette = name === 'palette' ? Buffer.from([255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 0]) : undefined;
    const transparency = palette ? Buffer.from([0, 128, 255, 1]) : undefined;
    fs.writeFileSync(path.join(temp, `${name}.png`), makePng(pixels, width, height, 1,
      {depth, palette, transparency, split: true, filters: true}).png);
  }
}

function compile(temp) {
  const source = path.join(temp, 'png.cpp');
  const executable = path.join(temp, 'png-test.exe');
  fs.writeFileSync(source, harness);
  const result = spawnSync('g++', ['-std=c++17', '-Os', '-fno-inline',
    '-fstack-usage', '-I', path.resolve(__dirname, '..'), source, '-o', executable],
  {encoding: 'utf8', cwd: temp});
  assert.equal(result.status, 0, result.error?.message || result.stderr);
  return executable;
}

test('PNG and zlib heap scratch preserves decoding and handles allocation failures', () => {
  const temp = fs.mkdtempSync(path.join(os.tmpdir(), 'hati-png-heap-'));
  try {
    const payload = Buffer.from('Gallery PNG Huffman heap scratch '.repeat(4096));
    const dynamic = zlib.deflateSync(payload);
    assert.equal((dynamic[2] >>> 1) & 3, 2);
    fs.writeFileSync(path.join(temp, 'payload.bin'), payload);
    fs.writeFileSync(path.join(temp, 'dynamic.bin'), dynamic);
    fs.writeFileSync(path.join(temp, 'raw.bin'), zlib.deflateRawSync(payload));
    fs.writeFileSync(path.join(temp, 'fixed.bin'), zlib.deflateSync(payload, {strategy: zlib.constants.Z_FIXED}));
    fs.writeFileSync(path.join(temp, 'stored.bin'), zlib.deflateSync(payload, {level: 0}));
    const pixels = Buffer.alloc(128 * 128 * 3);
    for (let y = 0; y < 128; y++) {
      for (let x = 0; x < 128; x++) {
        const i = (y * 128 + x) * 3;
        pixels[i] = x < 64 ? 255 : 0;
        pixels[i + 1] = y < 64 ? 0 : 255;
        pixels[i + 2] = x < 64 ? 0 : 255;
      }
    }
    const {png, idat} = makePng(pixels, 128, 128, 3, {split: true, chunkSize: 7});
    assert.equal((idat[2] >>> 1) & 3, 2);
    fs.writeFileSync(path.join(temp, 'pixels.bin'), pixels);
    fs.writeFileSync(path.join(temp, 'image.png'), png);
    const badRows = pngRows(pixels, 128, 128, 3, 8, false);
    badRows[0] = 5;
    fs.writeFileSync(path.join(temp, 'bad-filter.png'), Buffer.concat([
      png.subarray(0, 33), chunk('IDAT', zlib.deflateSync(badRows)), chunk('IEND', Buffer.alloc(0)),
    ]));
    writeFormatFixtures(temp);
    const run = spawnSync(compile(temp), [temp], {encoding: 'utf8'});
    assert.equal(run.status, 0, run.error?.message || run.stderr);
  } finally {
    fs.rmSync(temp, {recursive: true, force: true});
  }
});

test('full-HD PNG decoding fits an 11 MiB PSRAM budget', () => {
  const temp = fs.mkdtempSync(path.join(os.tmpdir(), 'hati-png-large-'));
  try {
    const pixels = Buffer.alloc(1920 * 1080 * 3);
    let state = 12345;
    for (let i = 0; i < pixels.length; i++) {
      state = (Math.imul(state, 1664525) + 1013904223) >>> 0;
      pixels[i] = state >>> 24;
    }
    fs.writeFileSync(path.join(temp, 'large-pixels.bin'), pixels);
    fs.writeFileSync(path.join(temp, 'large.png'), makePng(pixels, 1920, 1080, 3, {split: true, filters: true}).png);
    const rgba = Buffer.alloc(1920 * 1080 * 4);
    for (let i = 0; i < pixels.length / 3; i++) {
      pixels.copy(rgba, i * 4, i * 3, i * 3 + 3);
      rgba[i * 4 + 3] = i & 255;
    }
    fs.writeFileSync(path.join(temp, 'large-rgba.png'), makePng(rgba, 1920, 1080, 4, {split: true, filters: true}).png);
    const run = spawnSync(compile(temp), [temp, 'large'], {encoding: 'utf8'});
    assert.equal(run.status, 0, run.error?.message || run.stderr);
  } finally {
    fs.rmSync(temp, {recursive: true, force: true});
  }
});

test('zlib and Huffman decoder stack frames stay below 1 KiB', t => {
  const temp = fs.mkdtempSync(path.join(os.tmpdir(), 'hati-png-stack-'));
  try {
    compile(temp);
    const files = fs.readdirSync(temp).filter(name => name.endsWith('.su'));
    assert.ok(files.length);
    const frames = files.flatMap(name => fs.readFileSync(path.join(temp, name), 'utf8').trim().split('\n'))
      .filter(line => /\bstbi(?:__z\w+|__compute_huffman_codes\w*|__parse_(?:zlib|huffman_block|uncompressed_block)|__do_zlib|_zlib_decode_\w+)\(/.test(line));
    assert.ok(frames.length >= 7);
    for (const frame of frames) {
      const size = Number(frame.split('\t')[1]);
      assert.ok(size <= 1024, `Decoder stack frame exceeds 1 KiB: ${frame}`);
    }
    t.diagnostic(`Largest measured PNG/zlib decoder frame: ${Math.max(...frames.map(frame => Number(frame.split('\t')[1])))} bytes`);
  } finally {
    fs.rmSync(temp, {recursive: true, force: true});
  }
});
