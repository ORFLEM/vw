#include "vw/image.hpp"
#include "vw/animation.hpp"
#include "image_decode.hpp"
#include "image_decode_internal.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <iterator>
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

std::string decode_key(const std::filesystem::path& path, int target_width, int target_height) {
  return path.string() + (is_svg(path) ? ":" + std::to_string(target_width) + "x" + std::to_string(target_height) : "");
}

int target_dimension(float requested) { return requested > 0 ? static_cast<int>(std::ceil(requested)) : 0; }

// Decoded images by file (and size, for SVG). The lock covers lookups only:
// decoding runs outside it, so a worker decode never stalls a build.
struct DecodeCache {
  std::mutex mutex;
  std::unordered_map<std::string, std::shared_ptr<const DecodedImage>> entries;
  // Files that failed, by key and modification time, so async loads do not
  // retry them on every rebuild.
  std::unordered_map<std::string, std::filesystem::file_time_type> failed;
};

DecodeCache& decode_cache() {
  static DecodeCache cache;
  return cache;
}

std::shared_ptr<const DecodedImage> cached_image(const std::string& key, std::filesystem::file_time_type modified) {
  DecodeCache& cache = decode_cache();
  std::lock_guard lock(cache.mutex);
  const auto found = cache.entries.find(key);
  if (found != cache.entries.end() && found->second->modified == modified) return found->second;
  return nullptr;
}

std::shared_ptr<const DecodedImage> decode_image(const std::filesystem::path& path,
                                                  float requested_width, float requested_height) {
  const bool svg = is_svg(path);
  const int target_width = target_dimension(requested_width);
  const int target_height = target_dimension(requested_height);
  const std::string key = decode_key(path, target_width, target_height);
  const auto modified = std::filesystem::last_write_time(path);
  if (auto found = cached_image(key, modified)) return found;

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
    std::lock_guard lock(cache.mutex);
    cache.failed[key] = modified;
    throw;
  }
  auto decoded = std::make_shared<DecodedImage>();
  decoded->modified = modified;
  decoded->width = raster.width;
  decoded->height = raster.height;
  if (raster.deep()) decoded->rgba16 = std::make_shared<const std::vector<std::uint64_t>>(std::move(raster.rgba16));
  else decoded->rgba = std::make_shared<const std::vector<std::uint32_t>>(std::move(raster.rgba));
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
  // Huge photos keep only their smaller levels in the cache: a 100 MB decode
  // would cost memory, while re-decoding on every new size made animated
  // wallpaper cards stutter.
  constexpr std::size_t retained_pixels = 16U * 1024U * 1024U;
  std::shared_ptr<const DecodedImage> stored = decoded;
  if (static_cast<std::size_t>(raster.width) * static_cast<std::size_t>(raster.height) > retained_pixels) {
    auto proxy = std::make_shared<DecodedImage>(*decoded);
    proxy->rgba = {};
    proxy->rgba16 = {};
    stored = proxy;
  }
  std::lock_guard lock(cache.mutex);
  cache.entries[key] = stored;
  cache.failed.erase(key);
  return decoded;
}

bool failed_before(const std::string& key, std::filesystem::file_time_type modified) {
  DecodeCache& cache = decode_cache();
  std::lock_guard lock(cache.mutex);
  const auto found = cache.failed.find(key);
  return found != cache.failed.end() && found->second == modified;
}

// Decodes queued files on one worker thread; each finished file makes the
// event fd readable.
class Loader {
 public:
  Loader() : event_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}
  ~Loader() {
    {
      std::lock_guard lock(mutex_);
      stopping_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) thread_.join();
    if (event_ >= 0) close(event_);
  }

  void enqueue(std::filesystem::path path, int width, int height) {
    const std::string key = decode_key(path, width, height);
    {
      std::lock_guard lock(mutex_);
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
      const auto written = write(event_, &one, sizeof(one));
      (void)written;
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

struct Crop {
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
};

// The source region `crop`, area-averaged down to target_width x
// target_height when it is larger (never upscaled: the raster shader
// stretches). Averaging per channel is enough for photos and icons.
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
Fitted fit_image(const DecodedImage& source_image, float width, float height, ImageFit fit) {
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

std::optional<std::pair<float, float>> image_size(const std::filesystem::path& path) {
  if (path.empty()) return std::nullopt;
  try {
    if (!is_svg(path)) {
      const auto image = decode_image(path, 0, 0);
      if (image->width <= 0 || image->height <= 0) return std::nullopt;
      return std::pair{static_cast<float>(image->width), static_cast<float>(image->height)};
    }
    using Size = std::optional<std::pair<float, float>>;
    struct Entry { std::filesystem::file_time_type modified; Size size; };
    static std::mutex mutex;
    static std::unordered_map<std::string, Entry> cache;
    const auto modified = std::filesystem::last_write_time(path);
    const auto key = path.string();
    std::lock_guard lock(mutex);
    if (const auto it = cache.find(key); it != cache.end() && it->second.modified == modified)
      return it->second.size;
    std::ifstream file(path, std::ios::binary);
    if (!file) return std::nullopt;
    const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    const auto intrinsic = detail::svg_intrinsic_size(bytes);
    Size size;
    if (intrinsic && intrinsic->first > 0 && intrinsic->second > 0 &&
        std::isfinite(intrinsic->first) && std::isfinite(intrinsic->second)) {
      const float w = static_cast<float>(intrinsic->first), h = static_cast<float>(intrinsic->second);
      if (std::isfinite(w) && std::isfinite(h) && w > 0 && h > 0) size = std::pair{w, h};
    }
    if (cache.size() >= 256) cache.clear();
    cache.insert_or_assign(key, Entry{modified, size});
    return size;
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
  std::lock_guard lock(fitted_mutex);
  auto& cache = fitted_bitmaps();
  const auto found = std::ranges::find_if(cache, [&](const FittedBitmap& entry) {
    return entry.source == pixels && entry.deep_source == bitmap.rgba16 && entry.width == width &&
           entry.height == height && entry.fit == fit;
  });
  if (found == cache.end()) {
    const DecodedImage source{static_cast<int>(bitmap.width), static_cast<int>(bitmap.height), {}, pixels,
                              bitmap.rgba16, {}, {}, {}, 0};
    if (cache.size() >= 16) cache.erase(cache.begin());
    cache.push_back({pixels, bitmap.rgba16, width, height, fit, fit_image(source, width, height, fit)});
  }
  const Fitted& fitted = found == cache.end() ? cache.back().fitted : found->fitted;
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
  static std::unordered_map<const DecodedImage*, std::chrono::steady_clock::time_point> started;
  const auto now = animation_time();
  std::chrono::steady_clock::time_point start;
  {
    std::lock_guard lock(mutex);
    if (started.size() > 256) started.clear();
    start = started.try_emplace(&image, now).first->second;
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
    if (!cached_image(key, modified) && !failed_before(key, modified)) {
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
    std::lock_guard lock(fitted_mutex);
    for (const auto& [entry_key, fitted] : fitted_cache())
      if (entry_key == key) return push(fitted);
  }

  const Fitted fitted = fit_image(*decode_image(path, width, height), width, height, fit);
  if (sized) {
    std::lock_guard lock(fitted_mutex);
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
      decoded = decode_image(path, static_cast<float>(max_width), static_cast<float>(max_height));
    } else {
      decoded = decode_image(path, 0, 0);
    }
    float width = static_cast<float>(decoded->width), height = static_cast<float>(decoded->height);
    const float scale = std::min({1.0F, max_width > 0 ? static_cast<float>(max_width) / width : 1.0F,
                                  max_height > 0 ? static_cast<float>(max_height) / height : 1.0F});
    width = std::max(1.0F, std::round(width * scale));
    height = std::max(1.0F, std::round(height * scale));
    const Fitted fitted = fit_image(*decoded, width, height, ImageFit::stretch);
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
