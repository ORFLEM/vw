#include "vw/image.hpp"
#include "vw/animation.hpp"
#include "image_decode.hpp"
#include "image_decode_internal.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <vector>
#include <sys/eventfd.h>
#include <unistd.h>

namespace vw {
namespace {

// Decoded pixels: eight bits a channel, or sixteen when the file has more.
// One level of an image: full size, or a halving of the one before.
struct Level {
  int width = 0;
  int height = 0;
  Pixels rgba;
  DeepPixels rgba16;

  bool empty() const { return !rgba && !rgba16; }
};

struct DecodedImage {
  int width = 0;
  int height = 0;
  std::filesystem::file_time_type modified;
  // Full size; empty for a huge image kept only as its smaller levels.
  Pixels rgba;
  DeepPixels rgba16;
  // Half, quarter, ... size, down to about 32 pixels. Fitting reads the
  // smallest one that still covers the target, so an animated size costs
  // the target's pixels rather than the whole image's.
  std::vector<Level> mips;
  std::vector<std::shared_ptr<const DecodedImage>> frames;
  std::vector<int> delays_ms;
  int loops = 0;
  mutable std::optional<std::chrono::steady_clock::time_point> started;
};

// The 2x2 average of a level, edges repeated for odd sizes.
template <typename Pixel>
std::vector<Pixel> halve(const std::vector<Pixel>& source, int width, int height, int half_width, int half_height) {
  constexpr int bits = sizeof(Pixel) * 2;
  constexpr Pixel mask = (Pixel{1} << bits) - 1;
  std::vector<Pixel> result(static_cast<std::size_t>(half_width) * static_cast<std::size_t>(half_height));
  for (int y = 0; y < half_height; ++y) {
    const auto row0 = static_cast<std::size_t>(std::min(2 * y, height - 1)) * static_cast<std::size_t>(width);
    const auto row1 = static_cast<std::size_t>(std::min(2 * y + 1, height - 1)) * static_cast<std::size_t>(width);
    for (int x = 0; x < half_width; ++x) {
      const auto x0 = static_cast<std::size_t>(std::min(2 * x, width - 1));
      const auto x1 = static_cast<std::size_t>(std::min(2 * x + 1, width - 1));
      const Pixel a = source[row0 + x0], b = source[row0 + x1], c = source[row1 + x0], d = source[row1 + x1];
      Pixel out = 0;
      for (int channel = 0; channel < 4; ++channel) {
        const int shift = channel * bits;
        const Pixel sum = ((a >> shift) & mask) + ((b >> shift) & mask) + ((c >> shift) & mask) + ((d >> shift) & mask);
        out |= ((sum + 2) / 4) << shift;
      }
      result[static_cast<std::size_t>(y) * static_cast<std::size_t>(half_width) + static_cast<std::size_t>(x)] = out;
    }
  }
  return result;
}

std::vector<Level> build_mips(const Level& full) {
  std::vector<Level> mips;
  const Level* previous = &full;
  while (previous->width > 64 || previous->height > 64) {
    Level next;
    next.width = std::max(1, (previous->width + 1) / 2);
    next.height = std::max(1, (previous->height + 1) / 2);
    if (previous->rgba16)
      next.rgba16 = std::make_shared<const std::vector<std::uint64_t>>(
          halve(*previous->rgba16, previous->width, previous->height, next.width, next.height));
    else
      next.rgba = std::make_shared<const std::vector<std::uint32_t>>(
          halve(*previous->rgba, previous->width, previous->height, next.width, next.height));
    mips.push_back(std::move(next));
    previous = &mips.back();
  }
  return mips;
}

bool is_svg(const std::filesystem::path& path) {
  std::string extension = path.extension().string();
  for (char& c : extension) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return extension == ".svg" || extension == ".svgz";
}

// Size buckets leave room for nearby animated sizes without retaining a
// full panorama for a thumbnail. SVG rasterization still uses exact sizes.
int decode_bucket(int target) {
  if (target <= 0) return 0;
  int bucket = 64;
  while (bucket < target && bucket < 8192) bucket *= 2;
  return bucket;
}

std::string decode_key(const std::filesystem::path& path, int target_width, int target_height) {
  std::string key = path.string();
  if (is_svg(path))
    key += "\x1fsvg:" + std::to_string(target_width) + "x" + std::to_string(target_height);
  else if (target_width || target_height)
    key += "\x1fview:" + std::to_string(decode_bucket(target_width)) + "x" +
           std::to_string(decode_bucket(target_height));
  return key;
}

// Read the first `n` bytes of a file: enough for header-only size probes.
std::vector<std::uint8_t> read_prefix(const std::filesystem::path& path, std::size_t n) {
  std::error_code error;
  auto file_size = std::filesystem::file_size(path, error);
  if (error) return {};
  n = std::min(n, static_cast<std::size_t>(file_size));
  if (n == 0) return {};
  std::ifstream file(path, std::ios::binary);
  if (!file) return {};
  std::vector<std::uint8_t> bytes(n);
  file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(n));
  const auto got = static_cast<std::size_t>(file.gcount());
  if (got < n) bytes.resize(got);
  return bytes;
}

std::optional<std::pair<float, float>> png_size(std::span<const std::uint8_t> bytes) {
  if (bytes.size() < 24 || std::memcmp(bytes.data(), "\x89PNG\r\n\x1a\n", 8) != 0) return std::nullopt;
  detail::Reader r(bytes.subspan(16, 8));
  return std::pair{static_cast<float>(r.be32()), static_cast<float>(r.be32())};
}

std::optional<std::pair<float, float>> jpeg_size(std::span<const std::uint8_t> bytes) {
  if (bytes.size() < 4 || bytes[0] != 0xFF || bytes[1] != 0xD8) return std::nullopt;
  std::size_t pos = 2;
  while (pos + 4 <= bytes.size()) {
    if (bytes[pos] != 0xFF) { ++pos; continue; }
    const std::uint8_t marker = bytes[pos + 1];
    const bool sof =
        (marker >= 0xC0 && marker <= 0xC3 && marker != 0xC4) ||
        (marker >= 0xC5 && marker <= 0xC7) ||
        (marker >= 0xC9 && marker <= 0xCB);
    if (sof) {
      if (pos + 9 > bytes.size()) break;
      // FF, marker, two length bytes, then precision, height, width.
      detail::Reader r(bytes.subspan(pos + 4, 5));
      (void)r.u8();            // precision
      const std::uint32_t height = r.be16();
      const std::uint32_t width = r.be16();
      return std::pair{static_cast<float>(width), static_cast<float>(height)};
    }
    if (marker == 0xD9 || marker == 0xDA) break;  // EOI or SOS: no SOF follows
    if (pos + 4 > bytes.size()) break;
    detail::Reader r(bytes.subspan(pos + 2, 2));
    const std::uint32_t length = r.be16();
    if (length < 2) break;
    pos += 2 + length;
  }
  return std::nullopt;
}

std::optional<std::pair<float, float>> webp_size(std::span<const std::uint8_t> bytes) {
  if (bytes.size() < 12 || std::memcmp(bytes.data(), "RIFF", 4) != 0 ||
      std::memcmp(bytes.data() + 8, "WEBP", 4) != 0)
    return std::nullopt;
  std::size_t pos = 12;
  while (pos + 8 <= bytes.size()) {
    detail::Reader chunk(bytes.subspan(pos, 8));
    const std::uint32_t kind = chunk.le32();
    const std::uint32_t size = chunk.le32();
    const std::span<const std::uint8_t> data = bytes.subspan(pos + 8, size);
    if (kind == 0x58385056U && data.size() >= 10) {  // "VP8X"
      detail::Reader r(data.subspan(4, 6));
      const std::uint32_t width = r.le24() + 1;
      const std::uint32_t height = r.le24() + 1;
      return std::pair{static_cast<float>(width), static_cast<float>(height)};
    }
    if (kind == 0x20385056U && data.size() >= 7) {  // "VP8 "
      detail::Reader r(data.subspan(3, 4));
      const std::uint32_t width = r.le16() & 0x3FFF;
      const std::uint32_t height = r.le16() & 0x3FFF;
      return std::pair{static_cast<float>(width), static_cast<float>(height)};
    }
    if (kind == 0x4C385056U && data.size() >= 5) {  // "VP8L"
      // After the 0x2F signature byte: width-1 (14 bits), height-1 (14 bits),
      // packed LSB-first across the next 4 bytes.
      const std::uint32_t packed = static_cast<std::uint32_t>(data[1]) |
                                   static_cast<std::uint32_t>(data[2]) << 8 |
                                   static_cast<std::uint32_t>(data[3]) << 16 |
                                   static_cast<std::uint32_t>(data[4]) << 24;
      const std::uint32_t width = (packed & 0x3FFFU) + 1;
      const std::uint32_t height = ((packed >> 14) & 0x3FFFU) + 1;
      return std::pair{static_cast<float>(width), static_cast<float>(height)};
    }
    pos += 8 + size + (size & 1U);
  }
  return std::nullopt;
}

std::optional<std::pair<float, float>> bmp_size(std::span<const std::uint8_t> bytes) {
  if (bytes.size() < 14 || std::memcmp(bytes.data(), "BM", 2) != 0) return std::nullopt;
  detail::Reader r(bytes.subspan(14, 4));
  const std::uint32_t header_size = r.le32();
  if (header_size == 12) {
    if (bytes.size() < 24) return std::nullopt;
    detail::Reader s(bytes.subspan(18, 4));
    return std::pair{static_cast<float>(s.le16()), static_cast<float>(s.le16())};
  }
  if (bytes.size() < 26) return std::nullopt;
  detail::Reader s(bytes.subspan(18, 8));
  return std::pair{static_cast<float>(s.le32()), static_cast<float>(s.le32())};
}

std::optional<std::pair<float, float>> gif_size(std::span<const std::uint8_t> bytes) {
  if (bytes.size() < 10 ||
      (std::memcmp(bytes.data(), "GIF87a", 6) != 0 && std::memcmp(bytes.data(), "GIF89a", 6) != 0))
    return std::nullopt;
  detail::Reader r(bytes.subspan(6, 4));
  return std::pair{static_cast<float>(r.le16()), static_cast<float>(r.le16())};
}

// TGA has no signature: only a header that reads as one counts, or any
// other file would get its bytes taken for a size.
std::optional<std::pair<float, float>> tga_size(std::span<const std::uint8_t> bytes) {
  if (bytes.size() < 18) return std::nullopt;
  const std::uint8_t map = bytes[1], type = bytes[2], depth = bytes[16];
  if (map > 1 || !(type == 1 || type == 2 || type == 3 || type == 9 || type == 10 || type == 11) ||
      !(depth == 8 || depth == 15 || depth == 16 || depth == 24 || depth == 32))
    return std::nullopt;
  detail::Reader r(bytes.subspan(12, 4));
  return std::pair{static_cast<float>(r.le16()), static_cast<float>(r.le16())};
}

int target_dimension(float requested) { return requested > 0 ? static_cast<int>(std::ceil(requested)) : 0; }

// A process may hold additional pixels in live scenes while it is drawing.
// These limits cover ownership *by the decoded cache*, not active draws.
constexpr std::size_t decoded_budget = 64U * 1024U * 1024U;
constexpr std::size_t decoded_entry_budget = 48U * 1024U * 1024U;

std::size_t pixel_bytes(const Pixels& rgba, const DeepPixels& rgba16) {
  return (rgba ? rgba->capacity() * sizeof(std::uint32_t) : 0) +
         (rgba16 ? rgba16->capacity() * sizeof(std::uint64_t) : 0);
}

std::size_t retained_bytes(const DecodedImage& image) {
  const auto own = sizeof(DecodedImage) + pixel_bytes(image.rgba, image.rgba16) +
      image.mips.capacity() * sizeof(Level) + image.frames.capacity() * sizeof(image.frames[0]) +
      image.delays_ms.capacity() * sizeof(int);
  std::size_t total = own;
  for (const auto& mip : image.mips) total += pixel_bytes(mip.rgba, mip.rgba16);
  for (const auto& frame : image.frames) total += retained_bytes(*frame);
  return total;
}

// Keep smooth repeated animation/resize without retaining the largest
// levels. All frames use the same level cutoff, with timings untouched.
std::shared_ptr<DecodedImage> compact_image(const std::shared_ptr<DecodedImage>& image,
                                            int target_width, int target_height) {
  // For a cover crop a single axis can determine the reduction. Preserve
  // both at the chosen tier; a zero omitted axis remains unrestricted.
  const auto native_width = std::min(image->width, decode_bucket(target_width));
  const auto native_height = std::min(image->height, decode_bucket(target_height));
  std::size_t preferred_skip = 0;
  if (native_width || native_height) {
    for (const auto& mip : image->mips) {
      if (mip.width < native_width || mip.height < native_height) break;
      ++preferred_skip;
    }
  }
  if (!preferred_skip && retained_bytes(*image) <= decoded_entry_budget) return image;
  auto drop_levels = [](const DecodedImage& src, std::size_t skip) {
    auto proxy = std::make_shared<DecodedImage>();
    proxy->width = src.width;
    proxy->height = src.height;
    proxy->modified = src.modified;
    const auto first = std::min(skip - 1, src.mips.size());
    if (first < src.mips.size()) proxy->mips.assign(src.mips.begin() + first, src.mips.end());
    else if (!src.mips.empty()) proxy->mips.push_back(src.mips.back());
    else {
      proxy->rgba = src.rgba;
      proxy->rgba16 = src.rgba16;
    }
    return proxy;
  };
  for (std::size_t skip = std::max(std::size_t{1}, preferred_skip);
       skip <= std::max(std::size_t{1}, image->mips.size()); ++skip) {
    auto proxy = drop_levels(*image, skip);
    proxy->delays_ms = image->delays_ms;
    proxy->loops = image->loops;
    for (const auto& frame : image->frames) proxy->frames.push_back(drop_levels(*frame, skip));
    if (retained_bytes(*proxy) <= decoded_entry_budget) return proxy;
  }
  return {};
}

// No decoding or raster destruction while holding the cache mutex.
struct DecodeCache {
  struct Entry {
    std::shared_ptr<DecodedImage> image;
    std::size_t bytes;
    std::list<std::string>::iterator recent;
  };
  std::mutex mutex;
  std::list<std::string> recent;
  std::unordered_map<std::string, Entry> entries;
  std::size_t bytes = 0;
  // Bound missing-file metadata independently from retained pixels.
  std::unordered_map<std::string, std::filesystem::file_time_type> failed;
};

DecodeCache& decode_cache() {
  // Ensure the cache outlives Loader, which may write it while joining.
  static DecodeCache cache;
  return cache;
}

std::shared_ptr<DecodedImage> remove_entry(DecodeCache& cache, decltype(DecodeCache::entries)::iterator found) {
  auto retired = std::move(found->second.image);
  cache.bytes -= found->second.bytes;
  cache.recent.erase(found->second.recent);
  cache.entries.erase(found);
  return retired;
}

std::shared_ptr<DecodedImage> cached_image(const std::string& key, std::filesystem::file_time_type modified) {
  DecodeCache& cache = decode_cache();
  std::shared_ptr<DecodedImage> stale;
  std::lock_guard _(cache.mutex);
  const auto found = cache.entries.find(key);
  if (found == cache.entries.end()) return {};
  if (found->second.image->modified != modified) {
    stale = remove_entry(cache, found);
    return {};
  }
  cache.recent.splice(cache.recent.end(), cache.recent, found->second.recent);
  return found->second.image;
}

std::shared_ptr<DecodedImage> retain_image(const std::string& key, const std::shared_ptr<DecodedImage>& image,
                                           int target_width = 0, int target_height = 0) {
  auto stored = compact_image(image, target_width, target_height);
  if (!stored) return {};
  const std::size_t bytes = retained_bytes(*stored) + 2 * key.size();
  if (bytes > decoded_budget) return {};
  // An older decode may finish after a replacement was already cached.
  // Never evict that replacement just to install this stale decode.
  DecodeCache& cache = decode_cache();
  std::vector<std::shared_ptr<DecodedImage>> retired;
  std::lock_guard _(cache.mutex);
  if (const auto found = cache.entries.find(key); found != cache.entries.end()) {
    if (found->second.image->modified != stored->modified) return stored;
    cache.recent.splice(cache.recent.end(), cache.recent, found->second.recent);
    return found->second.image;
  }
  while (cache.bytes > decoded_budget - bytes)
    retired.push_back(remove_entry(cache, cache.entries.find(cache.recent.front())));
  cache.recent.push_back(key);
  cache.entries.emplace(key, DecodeCache::Entry{stored, bytes, std::prev(cache.recent.end())});
  cache.bytes += bytes;
  cache.failed.erase(key);
  return stored;
}

// ---------------------------------------------------------------------------
// Optional on-disk decode cache, gated behind the VW_IMAGE_CACHE environment
// variable. Stores source mtime and native dimensions, plus the largest
// retained level. Smaller levels are rebuilt on load. Animation frames are
// not persisted.

bool disk_cache_enabled() {
  const char* value = std::getenv("VW_IMAGE_CACHE");
  return value && std::strcmp(value, "1") == 0;
}

std::string cache_dir() {
  const char* home = std::getenv("HOME");
  if (!home || home[0] == 0) return "";
  std::filesystem::path dir = home;
  dir /= ".cache";
  dir /= "vw";
  dir /= "images";
  std::error_code error;
  std::filesystem::create_directories(dir, error);
  return error ? "" : dir.string();
}

// FNV-1a 64-bit, hex-encoded: short, dependency-free, collision-resistant enough.
std::string hash_key(const std::string& text) {
  std::uint64_t hash = 14695981039346656037ULL;
  for (unsigned char c : text) {
    hash ^= c;
    hash *= 1099511628211ULL;
  }
  static constexpr const char* hex = "0123456789abcdef";
  std::string out;
  out.reserve(16);
  for (int i = 60; i >= 0; i -= 4)
    out.push_back(hex[(hash >> static_cast<unsigned>(i)) & 15U]);
  return out;
}

std::shared_ptr<DecodedImage> read_disk_cache(
    const std::filesystem::path& path, std::filesystem::file_time_type modified) {
  std::ifstream file(path, std::ios::binary);
  if (!file) return {};
  char magic[4];
  if (!file.read(magic, 4) || std::memcmp(magic, "VWIM", 4) != 0) return {};
  const auto read = [&](auto& value) {
    return static_cast<bool>(file.read(reinterpret_cast<char*>(&value), sizeof(value)));
  };
  std::uint32_t version = 0;
  std::int64_t timestamp = 0;
  std::int32_t width = 0, height = 0, level_width = 0, level_height = 0;
  std::uint8_t deep = 0;
  if (!read(version) || version != 2 || !read(timestamp) ||
      timestamp != modified.time_since_epoch().count() || !read(width) || !read(height) ||
      !read(level_width) || !read(level_height) || !read(deep)) return {};
  if (width <= 0 || height <= 0 || level_width <= 0 || level_height <= 0 || deep > 1 ||
      width > (1 << 24) || height > (1 << 24) || static_cast<std::uint64_t>(width) * height > (1ULL << 28) ||
      static_cast<std::uint64_t>(level_width) * level_height > decoded_entry_budget / (deep ? 8 : 4))
    return {};
  // Reject impossible mip geometries before allocating.
  int mip_width = width, mip_height = height;
  while ((mip_width != level_width || mip_height != level_height) && (mip_width > 64 || mip_height > 64)) {
    mip_width = (mip_width + 1) / 2;
    mip_height = (mip_height + 1) / 2;
  }
  if (mip_width != level_width || mip_height != level_height) return {};
  const auto pixels = static_cast<std::size_t>(level_width) * level_height;
  constexpr std::size_t header = 4 + 4 + 8 + 4 * 4 + 1;
  std::error_code error;
  const auto bytes = std::filesystem::file_size(path, error);
  if (error || bytes != header + pixels * (deep ? 8 : 4)) return {};
  Level largest{level_width, level_height, {}, {}};
  if (deep) {
    std::vector<std::uint64_t> data(pixels);
    if (!file.read(reinterpret_cast<char*>(data.data()), pixels * sizeof(data[0]))) return {};
    largest.rgba16 = std::make_shared<const std::vector<std::uint64_t>>(std::move(data));
  } else {
    std::vector<std::uint32_t> data(pixels);
    if (!file.read(reinterpret_cast<char*>(data.data()), pixels * sizeof(data[0]))) return {};
    largest.rgba = std::make_shared<const std::vector<std::uint32_t>>(std::move(data));
  }
  auto image = std::make_shared<DecodedImage>();
  image->modified = modified;
  image->width = width;
  image->height = height;
  image->mips = build_mips(largest);
  if (width == level_width && height == level_height) {
    image->rgba = std::move(largest.rgba);
    image->rgba16 = std::move(largest.rgba16);
  } else {
    image->mips.insert(image->mips.begin(), std::move(largest));
  }
  return image;
}

bool write_disk_cache(const std::filesystem::path& path, const DecodedImage& image) {
  const Level level = image.rgba || image.rgba16
      ? Level{image.width, image.height, image.rgba, image.rgba16} : image.mips.front();
  const auto pixels = static_cast<std::size_t>(level.width) * level.height;
  const std::string temporary = path.string() + ".tmp." + std::to_string(getpid());
  std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
  if (!file) return false;
  const auto write = [&](const auto& value) {
    file.write(reinterpret_cast<const char*>(&value), sizeof(value));
  };
  file.write("VWIM", 4);
  write(std::uint32_t{2});
  write(static_cast<std::int64_t>(image.modified.time_since_epoch().count()));
  write(static_cast<std::int32_t>(image.width));
  write(static_cast<std::int32_t>(image.height));
  write(static_cast<std::int32_t>(level.width));
  write(static_cast<std::int32_t>(level.height));
  write(static_cast<std::uint8_t>(level.rgba16 ? 1 : 0));
  if (level.rgba16)
    file.write(reinterpret_cast<const char*>(level.rgba16->data()), pixels * sizeof(std::uint64_t));
  else
    file.write(reinterpret_cast<const char*>(level.rgba->data()), pixels * sizeof(std::uint32_t));
  file.close();
  std::error_code error;
  if (file) std::filesystem::rename(temporary, path, error);
  if (!file || error) {
    std::filesystem::remove(temporary, error);
    return false;
  }
  return true;
}

// The source region `crop`, area-averaged down to target_width x
// target_height when it is larger (never upscaled: the raster shader
// stretches). Averaging per channel is enough for photos and icons.
struct Crop {
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
};

template <typename Pixel>
std::vector<Pixel> resample(const std::vector<Pixel>& source, int source_width, const Crop& crop,
                            int target_width, int target_height) {
  constexpr int bits = sizeof(Pixel) * 2;
  constexpr Pixel mask = (Pixel{1} << bits) - 1;
  std::vector<Pixel> pixels(static_cast<std::size_t>(target_width) * static_cast<std::size_t>(target_height));
  const double step_x = static_cast<double>(crop.width) / target_width;
  const double step_y = static_cast<double>(crop.height) / target_height;
  for (int y = 0; y < target_height; ++y) {
    const int y0 = crop.y + static_cast<int>(y * step_y);
    const int y1 = std::max(y0 + 1, std::min(crop.y + crop.height, crop.y + static_cast<int>((y + 1) * step_y)));
    for (int x = 0; x < target_width; ++x) {
      const int x0 = crop.x + static_cast<int>(x * step_x);
      const int x1 = std::max(x0 + 1, std::min(crop.x + crop.width, crop.x + static_cast<int>((x + 1) * step_x)));
      std::uint64_t sum[4] = {0, 0, 0, 0};
      for (int sy = y0; sy < y1; ++sy)
        for (int sx = x0; sx < x1; ++sx) {
          const Pixel pixel = source[static_cast<std::size_t>(sy) * static_cast<std::size_t>(source_width) + static_cast<std::size_t>(sx)];
          for (int channel = 0; channel < 4; ++channel) sum[channel] += (pixel >> (channel * bits)) & mask;
        }
      const auto count = static_cast<std::uint64_t>((x1 - x0) * (y1 - y0));
      Pixel result = 0;
      for (int channel = 0; channel < 4; ++channel)
        result |= static_cast<Pixel>((sum[channel] + count / 2) / count) << (channel * bits);
      pixels[static_cast<std::size_t>(y) * static_cast<std::size_t>(target_width) + static_cast<std::size_t>(x)] = result;
    }
  }
  return pixels;
}

std::shared_ptr<DecodedImage> decode_image(const std::filesystem::path& path,
                                            float requested_width, float requested_height,
                                            std::uint32_t max_width = 0, std::uint32_t max_height = 0, bool retain = true,
                                            bool prefer_exact = false) {
  const bool svg = is_svg(path);
  const int target_width = target_dimension(requested_width);
  const int target_height = target_dimension(requested_height);
  std::string key = decode_key(path, target_width, target_height);
  if (!svg && (max_width || max_height))
    key += "\x1f" + std::to_string(max_width) + "x" + std::to_string(max_height);
  const auto modified = std::filesystem::last_write_time(path);
  if (retain) {
    if (auto found = cached_image(key, modified)) return found;
    if (!svg && !max_width && !max_height && (target_width || target_height))
      if (auto natural = cached_image(decode_key(path, 0, 0), modified)) return natural;
  }

  // The cache payload is stamped with the source revision. Incompatible
  // or outdated payloads are ordinary misses and overwritten on success.
  std::filesystem::path disk_file;
  if (retain && disk_cache_enabled()) {
    const std::string dir = cache_dir();
    if (!dir.empty()) {
      disk_file = dir + '/' + hash_key(key) + ".vwi";
      if (auto decoded = read_disk_cache(disk_file, modified)) {
        auto stored = retain_image(key, decoded);
        return (prefer_exact || !stored) ? decoded : stored;
      }
    }
  }

  DecodeCache& cache = decode_cache();
  detail::DecodedRaster raster;
  try {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("could not open image " + path.string());
    const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    try {
      raster = svg ? detail::render_svg(bytes, target_width, target_height, path.parent_path())
                   : detail::decode_raster(bytes);
    } catch (const std::exception& error) {
      throw std::runtime_error(std::string(svg ? "could not render SVG " : "could not decode image ") + key + ": " +
                               error.what());
    }
  } catch (...) {
    std::lock_guard _(cache.mutex);
    if (retain) {
      if (cache.failed.size() >= 256) cache.failed.erase(cache.failed.begin());
      cache.failed[key] = modified;
    }
    throw;
  }
  auto decoded = std::make_shared<DecodedImage>();
  decoded->modified = modified;
  decoded->width = raster.width;
  decoded->height = raster.height;
  if (raster.deep()) decoded->rgba16 = std::make_shared<const std::vector<std::uint64_t>>(std::move(raster.rgba16));
  else decoded->rgba = std::make_shared<const std::vector<std::uint32_t>>(std::move(raster.rgba));

  // Explicit bounded bitmap loads may keep a smaller raster as their source;
  // its key is separate. Scene images share the original geometry and mip
  // chain across sizes, including cover crops and resize animations.
  const auto width = static_cast<std::uint32_t>(decoded->width);
  const auto height = static_cast<std::uint32_t>(decoded->height);
  const float scale = std::min({1.0F, max_width ? static_cast<float>(max_width) / width : 1.0F,
                              max_height ? static_cast<float>(max_height) / height : 1.0F});
  if (scale < 1.0F) {
    const int new_width = std::max(1, static_cast<int>(std::round(width * scale)));
    const int new_height = std::max(1, static_cast<int>(std::round(height * scale)));
    Crop full{0, 0, decoded->width, decoded->height};
    if (decoded->rgba)
      decoded->rgba = std::make_shared<const std::vector<std::uint32_t>>(
          resample(*decoded->rgba, decoded->width, full, new_width, new_height));
    else
      decoded->rgba16 = std::make_shared<const std::vector<std::uint64_t>>(
          resample(*decoded->rgba16, decoded->width, full, new_width, new_height));
    decoded->width = new_width;
    decoded->height = new_height;
    // A bounded bitmap load only uses the first frame; don't cache a mixed
    // resolution animation under that key.
    raster.next_frames.clear();
    raster.delays_ms.clear();
    raster.loops = 0;
  }

  if (!retain) return decoded;
  decoded->mips = build_mips({decoded->width, decoded->height, decoded->rgba, decoded->rgba16});
  decoded->delays_ms = std::move(raster.delays_ms);
  decoded->loops = raster.loops;
  for (auto& pixels : raster.next_frames) {
    auto frame = std::make_shared<DecodedImage>();
    frame->modified = modified;
    frame->width = raster.width;
    frame->height = raster.height;
    frame->rgba = std::make_shared<const std::vector<std::uint32_t>>(std::move(pixels));
    frame->mips = build_mips({frame->width, frame->height, frame->rgba, {}});
    decoded->frames.push_back(std::move(frame));
  }
  std::error_code stat_error;
  if (std::filesystem::last_write_time(path, stat_error) != modified || stat_error)
    return decoded;
  const auto stored = retain_image(key, decoded, svg ? 0 : target_width, svg ? 0 : target_height);
  // Preserve the optional persistent still cache. A single background writer
  // holds a shared raster, not an extra full copy, and never holds the mutex.
  if (!disk_file.empty() && stored && stored->frames.empty() && (stored->rgba || stored->rgba16 || !stored->mips.empty())) {
    static std::atomic_flag disk_writer;
    if (!disk_writer.test_and_set()) {
      try {
        std::thread([disk_file, stored] {
          try { (void)write_disk_cache(disk_file, *stored); } catch (...) {}
          disk_writer.clear();
        }).detach();
      } catch (...) {
        disk_writer.clear();
      }
    }
  }
  return (prefer_exact || !stored) ? decoded : stored;
}

bool failed_before(const std::string& key, std::filesystem::file_time_type modified) {
  DecodeCache& cache = decode_cache();
  std::lock_guard _(cache.mutex);
  const auto found = cache.failed.find(key);
  return found != cache.failed.end() && found->second == modified;
}

// Decodes queued files on one worker thread; each finished file makes the
// event fd readable.
class Loader {
 public:
  Loader() : event_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) { (void)decode_cache(); }
  ~Loader() {
    {
      std::lock_guard _(mutex_);
      stopping_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
    if (event_ >= 0) close(event_);
  }

  void enqueue(std::filesystem::path path, int width, int height) {
    const std::string key = decode_key(path, width, height);
    {
      std::lock_guard _(mutex_);
      if (!queued_.insert(key).second) return;
      jobs_.push_back({std::move(path), width, height, key});
      if (!thread_.joinable()) thread_ = std::thread([this] { run(); });
    }
    wake_.notify_one();
  }
  int fd() const { return event_; }
  bool drain() const {
    std::uint64_t count = 0;
    bool any = false;
    while (event_ >= 0 && read(event_, &count, sizeof(count)) > 0) any = true;
    return any;
  }

 private:
  struct Job {
    std::filesystem::path path;
    int width = 0, height = 0;
    std::string key;
  };

  void run() {
    std::unique_lock lock(mutex_);
    for (;;) {
      wake_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
      if (stopping_) return;
      Job job = std::move(jobs_.front());
      jobs_.pop_front();
      lock.unlock();
      try {
        (void)decode_image(job.path, static_cast<float>(job.width), static_cast<float>(job.height));
      } catch (const std::exception&) {
        // Recorded as failed; drawing the file reports the error.
      }
      lock.lock();
      queued_.erase(job.key);
      const std::uint64_t one = 1;
      const auto _ = write(event_, &one, sizeof(one));
    }
  }

  const int event_;
  std::mutex mutex_;
  std::condition_variable wake_;
  std::deque<Job> jobs_;
  std::set<std::string> queued_;
  bool stopping_ = false;
  std::thread thread_;
};

Loader& loader() {
  static Loader instance;
  return instance;
}

}  // namespace

namespace {

// Fitted images by file, modification time, fit and size, so a fitted
// wallpaper is decoded, cropped and scaled once rather than on every build.
struct Fitted {
  Pixels pixels;
  DeepPixels deep;
  // The part of the pixels shown, 0..1.
  std::array<float, 4> source{0.0F, 0.0F, 1.0F, 1.0F};
  std::uint32_t pixel_width = 0;
  std::uint32_t pixel_height = 0;
  float width = 0;
  float height = 0;
};

std::mutex fitted_mutex;
std::vector<std::pair<std::string, Fitted>>& fitted_cache() {
  static std::vector<std::pair<std::string, Fitted>> cache;
  return cache;
}


// Crops and downscales `source` to width x height the way `fit` asks.
// One omitted dimension preserves the aspect ratio; both keep natural size.
Fitted fit_image(const DecodedImage& source_image, float width, float height, ImageFit fit,
                 bool* insufficient = nullptr) {
  const DecodedImage* source = &source_image;
  if (source->width > 0 && source->height > 0) {
    if (width > 0 && height <= 0)
      height = std::max(1.0F, static_cast<float>(std::ceil(static_cast<double>(width) * source->height / source->width)));
    else if (height > 0 && width <= 0)
      width = std::max(1.0F, static_cast<float>(std::ceil(static_cast<double>(height) * source->width / source->height)));
  }
  const bool sized = width > 0 && height > 0;
  // Every level, full size first when it is kept.
  std::vector<Level> levels;
  if (source->rgba || source->rgba16) levels.push_back({source->width, source->height, source->rgba, source->rgba16});
  levels.insert(levels.end(), source->mips.begin(), source->mips.end());
  if (levels.empty()) throw std::runtime_error("image has no pixels");
  const Level& largest = levels.front();
  const bool proxy = !source->rgba && !source->rgba16;
  if (insufficient && proxy && !sized) {
    *insufficient = true;
    return {};
  }
  std::uint32_t source_width = static_cast<std::uint32_t>(largest.width);
  std::uint32_t source_height = static_cast<std::uint32_t>(largest.height);
  Pixels pixels = largest.rgba;
  DeepPixels deep = largest.rgba16;
  if (sized && source->width > 0 && source->height > 0) {
    const double box = static_cast<double>(width) / height;
    const double image = static_cast<double>(source->width) / source->height;
    Crop crop{0, 0, source->width, source->height};
    if (fit == ImageFit::contain || fit == ImageFit::aspect) {
      if (image > box) height = static_cast<float>(width / image);
      else width = static_cast<float>(height * image);
    } else if (fit == ImageFit::cover && std::abs(image - box) > 1e-6) {
      if (image > box) {
        crop.width = std::max(1, static_cast<int>(std::lround(source->height * box)));
        crop.x = (source->width - crop.width) / 2;
      } else {
        crop.height = std::max(1, static_cast<int>(std::lround(source->width / box)));
        crop.y = (source->height - crop.height) / 2;
      }
    }
    const int target_width = std::max(1, static_cast<int>(std::ceil(width)));
    const int target_height = std::max(1, static_cast<int>(std::ceil(height)));
    // The crop in a level's pixels.
    const auto crop_in = [&](const Level& level) {
      const double sx = static_cast<double>(level.width) / source->width;
      const double sy = static_cast<double>(level.height) / source->height;
      Crop scaled{static_cast<int>(std::floor(crop.x * sx)), static_cast<int>(std::floor(crop.y * sy)),
                  std::max(1, static_cast<int>(std::lround(crop.width * sx))),
                  std::max(1, static_cast<int>(std::lround(crop.height * sy)))};
      scaled.width = std::min(scaled.width, level.width - scaled.x);
      scaled.height = std::min(scaled.height, level.height - scaled.y);
      return scaled;
    };
    if (insufficient && proxy) {
      const auto available = crop_in(largest);
      if (available.width < std::min(target_width, crop.width) ||
          available.height < std::min(target_height, crop.height)) {
        *insufficient = true;
        return {};
      }
    }
    // The smallest level that still covers the target.
    const Level* level = &levels.front();
    for (const Level& candidate : levels) {
      const Crop scaled = crop_in(candidate);
      if (scaled.width < std::min(target_width, crop.width) || scaled.height < std::min(target_height, crop.height))
        break;
      level = &candidate;
    }
    const Crop scaled = crop_in(*level);
    const int out_width = std::min(scaled.width, target_width);
    const int out_height = std::min(scaled.height, target_height);
    pixels = level->rgba;
    deep = level->rgba16;
    source_width = static_cast<std::uint32_t>(level->width);
    source_height = static_cast<std::uint32_t>(level->height);
    if (scaled.x != 0 || scaled.y != 0 || out_width != level->width || out_height != level->height) {
      if (deep)
        deep = std::make_shared<const std::vector<std::uint64_t>>(
            resample(*level->rgba16, level->width, scaled, out_width, out_height));
      else
        pixels = std::make_shared<const std::vector<std::uint32_t>>(
            resample(*level->rgba, level->width, scaled, out_width, out_height));
      source_width = static_cast<std::uint32_t>(out_width);
      source_height = static_cast<std::uint32_t>(out_height);
    }
  }
  const unsigned int output_width = static_cast<unsigned int>(
      width > 0 ? width : static_cast<float>(source->width));
  const unsigned int output_height = static_cast<unsigned int>(
      height > 0 ? height : static_cast<float>(source->height));
  if (output_width == 0 || output_height == 0 || output_width > 8192 || output_height > 8192) {
    throw std::runtime_error("image dimensions must be between 1 and 8192 pixels");
  }
  const Fitted fitted{deep ? Pixels{} : std::move(pixels), std::move(deep), {0.0F, 0.0F, 1.0F, 1.0F},
                      source_width, source_height,
                      static_cast<float>(output_width), static_cast<float>(output_height)};
  return fitted;
}
}  // namespace

namespace {

void push_fitted(Scene& scene, const Fitted& fitted, const Rectangle& style) {
  Rectangle carrier = style;
  carrier.width = fitted.width;
  carrier.height = fitted.height;
  carrier.visible = false;
  const std::size_t carrier_index = scene.rectangles.size();
  scene.add(carrier);
  Raster raster;
  raster.carrier = carrier_index;
  raster.width = fitted.pixel_width;
  raster.height = fitted.pixel_height;
  raster.rgba = fitted.pixels;
  raster.rgba16 = fitted.deep;
  raster.source = fitted.source;
  scene.rasters.push_back(std::move(raster));
}

// For sizes that change every frame: no resampling, just the smallest
// cached level that covers the size, and the crop as a source rectangle the
// GPU applies.
Fitted animated_fit(const DecodedImage& image, float width, float height, ImageFit fit) {
  std::vector<Level> levels;
  if (image.rgba || image.rgba16) levels.push_back({image.width, image.height, image.rgba, image.rgba16});
  levels.insert(levels.end(), image.mips.begin(), image.mips.end());
  if (levels.empty()) throw std::runtime_error("image has no pixels");
  if (width <= 0 && height <= 0) {
    width = static_cast<float>(image.width);
    height = static_cast<float>(image.height);
  } else if (width <= 0) {
    width = height * static_cast<float>(image.width) / static_cast<float>(image.height);
  } else if (height <= 0) {
    height = width * static_cast<float>(image.height) / static_cast<float>(image.width);
  }
  const double box = static_cast<double>(width) / height;
  const double aspect = static_cast<double>(image.width) / image.height;
  std::array<float, 4> source{0.0F, 0.0F, 1.0F, 1.0F};
  if (fit == ImageFit::contain || fit == ImageFit::aspect) {
    if (aspect > box) height = static_cast<float>(width / aspect);
    else width = static_cast<float>(height * aspect);
  } else if (fit == ImageFit::cover && std::abs(aspect - box) > 1e-6) {
    if (aspect > box) {
      source[2] = static_cast<float>(box / aspect);
      source[0] = (1.0F - source[2]) / 2.0F;
    } else {
      source[3] = static_cast<float>(aspect / box);
      source[1] = (1.0F - source[3]) / 2.0F;
    }
  }
  if (width < 1 || height < 1 || width > 8192 || height > 8192)
    throw std::runtime_error("image dimensions must be between 1 and 8192 pixels");
  const Level* chosen = &levels.front();
  for (const Level& level : levels) {
    if (static_cast<float>(level.width) * source[2] < width || static_cast<float>(level.height) * source[3] < height)
      break;
    chosen = &level;
  }
  return {chosen->rgba16 ? Pixels{} : chosen->rgba, chosen->rgba16, source,
          static_cast<std::uint32_t>(chosen->width), static_cast<std::uint32_t>(chosen->height), width, height};
}

// Fitted bitmaps by their pixels, fit and size: a capture redrawn on every
// build is downscaled once. Holding the pixels keeps the key unambiguous.
struct FittedBitmap {
  Pixels source;
  DeepPixels deep_source;
  float width = 0;
  float height = 0;
  ImageFit fit = ImageFit::stretch;
  Fitted fitted;
};

std::vector<FittedBitmap>& fitted_bitmaps() {
  static std::vector<FittedBitmap> cache;
  return cache;
}

}  // namespace

Bitmap load_backdrop_bitmap(const std::filesystem::path& path, float w, float h) {
  const auto f = fit_image(*decode_image(path, w, h, 0, 0, false), w, h, ImageFit::cover);
  return {f.pixel_width, f.pixel_height, f.pixels, f.deep};
}
Bitmap load_preview_bitmap(const std::filesystem::path& path, float w, float h) {
  const auto f = fit_image(*decode_image(path, w, h, 0, 0, false), w, h, ImageFit::cover);
  return {f.pixel_width, f.pixel_height, f.pixels, f.deep};
}
std::pair<float,float> add_prepared_image(Scene& scene, const Bitmap& bitmap, float width, float height, const Rectangle& style) {
  const auto count = static_cast<std::size_t>(bitmap.width) * bitmap.height;
  if (bitmap.empty() || (bitmap.rgba16 ? bitmap.rgba16->size() : bitmap.rgba->size()) != count ||
      !(width > 0) || !(height > 0))
    throw std::invalid_argument("invalid prepared bitmap or bounds");
  push_fitted(scene, {bitmap.rgba, bitmap.rgba16, {0,0,1,1}, bitmap.width, bitmap.height, width, height}, style);
  return {width, height};
}

std::optional<std::pair<float, float>> image_size(const std::filesystem::path& path) {
  if (path.empty()) return std::nullopt;
  try {
    const auto modified = std::filesystem::last_write_time(path);
    // Header-only fast paths: dimensions without decoding the whole file.
    const std::vector<std::uint8_t> head = read_prefix(path, 64);
    const std::span<const std::uint8_t> bytes(head);
    if (auto size = png_size(bytes)) return size;
    if (bytes.size() >= 2 && bytes[0] == 0xFF && bytes[1] == 0xD8) {
      // EXIF and colour profiles come before the frame header and can run
      // to megabytes: read on until it turns up.
      if (auto size = jpeg_size(bytes)) return size;
      for (std::size_t n = 64U * 1024U; n <= 16U * 1024U * 1024U; n *= 4)
        if (auto size = jpeg_size(read_prefix(path, n))) return size;
    } else if (auto size = webp_size(bytes)) {
      return size;
    }
    if (auto size = bmp_size(bytes)) return size;
    if (auto size = gif_size(bytes)) return size;
    if (auto size = tga_size(bytes)) return size;
    if (is_svg(path)) {
      using Size = std::optional<std::pair<float, float>>;
      struct Entry { std::filesystem::file_time_type modified; Size size; };
      static std::mutex mutex;
      static std::unordered_map<std::string, Entry> cache;
      const auto key = path.string();
      std::lock_guard _(mutex);
      if (const auto it = cache.find(key); it != cache.end() && it->second.modified == modified)
        return it->second.size;
      std::ifstream file(path, std::ios::binary);
      if (!file) return std::nullopt;
      const std::vector<std::uint8_t> svg_bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
      const auto intrinsic = detail::svg_intrinsic_size(svg_bytes);
      Size size;
      if (intrinsic && intrinsic->first > 0 && intrinsic->second > 0 &&
          std::isfinite(intrinsic->first) && std::isfinite(intrinsic->second)) {
        const float w = static_cast<float>(intrinsic->first), h = static_cast<float>(intrinsic->second);
        if (std::isfinite(w) && std::isfinite(h) && w > 0 && h > 0) size = std::pair{w, h};
      }
      if (cache.size() >= 256) cache.clear();
      cache.insert_or_assign(key, Entry{modified, size});
      return size;
    }
    // Everything else (PSD, HDR, PNM, ...): fall back to a full decode.
    const auto image = decode_image(path, 0, 0);
    if (image->width <= 0 || image->height <= 0) return std::nullopt;
    return std::pair{static_cast<float>(image->width), static_cast<float>(image->height)};
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

std::pair<float, float> add_image(Scene& scene, const Bitmap& bitmap,
                                  float width, float height, const Rectangle& style,
                                  ImageFit fit) {
  const std::size_t count = static_cast<std::size_t>(bitmap.width) * bitmap.height;
  if (bitmap.empty() || (bitmap.rgba16 ? bitmap.rgba16->size() : bitmap.rgba->size()) != count)
    throw std::invalid_argument("bitmap pixels do not match its size");
  const Pixels pixels = bitmap.rgba16 ? Pixels{} : bitmap.rgba;
  std::lock_guard _(fitted_mutex);
  auto& cache = fitted_bitmaps();
  const auto found = std::ranges::find_if(cache, [&](const FittedBitmap& entry) {
    return entry.source == pixels && entry.deep_source == bitmap.rgba16 && entry.width == width &&
           entry.height == height && entry.fit == fit;
  });
  // Decided before the cache changes: erase and push_back invalidate `found`.
  const bool missing = found == cache.end();
  if (missing) {
    const DecodedImage source{static_cast<int>(bitmap.width), static_cast<int>(bitmap.height), {}, pixels,
                              bitmap.rgba16, {}, {}, {}, 0, {}};
    if (cache.size() >= 16) cache.erase(cache.begin());
    cache.push_back({pixels, bitmap.rgba16, width, height, fit, fit_image(source, width, height, fit)});
  }
  const Fitted& fitted = missing ? cache.back().fitted : found->fitted;
  push_fitted(scene, fitted, style);
  return {fitted.width, fitted.height};
}

std::pair<float, float> add_image(Scene& scene, const std::filesystem::path& path,
                                  float width, float height, const Rectangle& style,
                                  ImageFit fit) {
  std::pair<float, float> size;
  add_image(scene, path, width, height, style, fit, {}, &size);
  return size;
}

const DecodedImage& playing_frame(const DecodedImage& image) {
  if (image.frames.empty() || image.delays_ms.size() != image.frames.size() + 1) return image;
  static std::mutex mutex;
  const auto now = animation_time();
  std::chrono::steady_clock::time_point start;
  {
    std::lock_guard _(mutex);
    if (!image.started) image.started = now;
    start = *image.started;
  }
  long long total = 0;
  for (const int delay : image.delays_ms) total += delay;
  const long long elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
  if (total <= 0) return image;
  if (image.loops > 0 && elapsed >= total * image.loops) return *image.frames.back();
  request_animation_continuation();
  long long at = elapsed % total;
  for (std::size_t index = 0; index < image.delays_ms.size(); ++index) {
    if (at < image.delays_ms[index]) return index == 0 ? image : *image.frames[index - 1];
    at -= image.delays_ms[index];
  }
  return *image.frames.back();
}

bool add_image(Scene& scene, const std::filesystem::path& path, float width, float height,
               const Rectangle& style, ImageFit fit, const ImageLoad& load, std::pair<float, float>* size) {
  const auto push = [&](const Fitted& fitted) {
    push_fitted(scene, fitted, style);
    if (size != nullptr) *size = {fitted.width, fitted.height};
    return true;
  };
  if (load.async) {
    const auto modified = std::filesystem::last_write_time(path);
    const int target_width = target_dimension(width), target_height = target_dimension(height);
    const std::string key = decode_key(path, target_width, target_height);
    if (!cached_image(key, modified) && (is_svg(path) || !cached_image(decode_key(path, 0, 0), modified)) &&
        !failed_before(key, modified)) {
      loader().enqueue(path, target_width, target_height);
      if (size != nullptr) *size = {std::max(0.0F, width), std::max(0.0F, height)};
      return false;
    }
  }
  if (load.animated) {
    const auto decoded = decode_image(path, width, height);
    return push(animated_fit(load.play ? playing_frame(*decoded) : *decoded, width, height, fit));
  }
  if (load.play) {
    const auto decoded = decode_image(path, width, height);
    if (!decoded->frames.empty()) return push(animated_fit(playing_frame(*decoded), width, height, fit));
  }

  const bool sized = width > 0 || height > 0;
  std::string key;
  if (sized) {
    key = path.string() + '\x1f' + std::to_string(static_cast<int>(fit)) + '\x1f' +
          std::to_string(width) + 'x' + std::to_string(height) + '\x1f' +
          std::to_string(std::filesystem::last_write_time(path).time_since_epoch().count());
    std::lock_guard _(fitted_mutex);
    for (const auto& [entry_key, fitted] : fitted_cache())
      if (entry_key == key) return push(fitted);
  }

  bool insufficient = false;
  auto fitted = fit_image(*decode_image(path, width, height, 0, 0, true, true), width, height, fit, &insufficient);
  if (insufficient)
    fitted = fit_image(*decode_image(path, width, height, 0, 0, false), width, height, fit);
  if (sized) {
    std::lock_guard _(fitted_mutex);
    auto& cache = fitted_cache();
    if (cache.size() >= 64) cache.erase(cache.begin());
    cache.emplace_back(key, fitted);
  }
  return push(fitted);
}

std::optional<Bitmap> load_image(const std::filesystem::path& path, std::uint32_t max_width,
                                 std::uint32_t max_height, std::string* reason) {
  try {
    std::shared_ptr<const DecodedImage> decoded;
    if (is_svg(path)) {
      decoded = decode_image(path, static_cast<float>(max_width), static_cast<float>(max_height), 0, 0, true, true);
    } else {
      decoded = decode_image(path, 0, 0, max_width, max_height, true, true);
    }
    float width = static_cast<float>(decoded->width), height = static_cast<float>(decoded->height);
    const float scale = std::min({1.0F, max_width > 0 ? static_cast<float>(max_width) / width : 1.0F,
                                  max_height > 0 ? static_cast<float>(max_height) / height : 1.0F});
    width = std::max(1.0F, std::round(width * scale));
    height = std::max(1.0F, std::round(height * scale));
    bool insufficient = false;
    auto fitted = fit_image(*decoded, width, height, ImageFit::stretch, &insufficient);
    if (insufficient)
      fitted = fit_image(*decode_image(path, static_cast<float>(max_width), static_cast<float>(max_height),
                                       max_width, max_height, false), width, height, ImageFit::stretch);
    return Bitmap{fitted.pixel_width, fitted.pixel_height, fitted.pixels, fitted.deep};
  } catch (const std::exception& error) {
    if (reason != nullptr) *reason = error.what();
    return std::nullopt;
  }
}

bool save_png(const Bitmap& bitmap, const std::filesystem::path& path) {
  const std::size_t count = static_cast<std::size_t>(bitmap.width) * bitmap.height;
  if (bitmap.empty() || (bitmap.rgba16 ? bitmap.rgba16->size() : bitmap.rgba->size()) != count) return false;
  const std::vector<std::uint8_t> png = bitmap.rgba16
      ? detail::encode_png(bitmap.width, bitmap.height, nullptr, bitmap.rgba16->data())
      : detail::encode_png(bitmap.width, bitmap.height, bitmap.rgba->data(), nullptr);
  std::error_code error;
  if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), error);
  const std::filesystem::path temporary = path.string() + ".tmp" + std::to_string(getpid());
  {
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
    if (!output.flush()) {
      std::filesystem::remove(temporary, error);
      return false;
    }
  }
  std::filesystem::rename(temporary, path, error);
  if (error) std::filesystem::remove(temporary, error);
  return !error;
}

void preload_image(const std::filesystem::path& path) {
  std::error_code error;
  const auto modified = std::filesystem::last_write_time(path, error);
  if (error) return;
  const std::string key = decode_key(path, 0, 0);
  if (cached_image(key, modified) || failed_before(key, modified)) return;
  loader().enqueue(path, 0, 0);
}

bool image_ready(const std::filesystem::path& path) {
  std::error_code error;
  const auto modified = std::filesystem::last_write_time(path, error);
  return !error && cached_image(decode_key(path, 0, 0), modified) != nullptr;
}

int image_event_fd() { return loader().fd(); }
bool drain_image_events() { return loader().drain(); }

}  // namespace vw
