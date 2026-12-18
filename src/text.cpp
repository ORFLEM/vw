#include "vw/text.hpp"
#include "text_engine.hpp"
#include "text_internal.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vw {
namespace {

constexpr std::size_t max_cache_entries = 512;
constexpr std::size_t max_cache_bytes = 32 * 1024 * 1024;
constexpr float text_scale = 1.0F;

using detail::TextAlign;
using detail::TextClusters;
using detail::TextEllipsize;
using detail::TextDirection;
using detail::contains_color_glyph;

struct TextMetrics {
  float width = 0.0F;
  float top = 0.0F;
  float bottom = 0.0F;
};

struct TextBitmap {
  std::uint32_t width = 1;
  std::uint32_t height = 1;
  float offset_x = 0.0F;
  float offset_y = 0.0F;
  TextMetrics metrics;
  Pixels pixels;
  bool alpha_mask = true;
};

struct TextKey {
  std::string text;
  std::string family;
  std::uint32_t size_bits = 0;
  std::uint32_t max_width_bits = 0;
  std::uint32_t color_rgb = 0;
  int weight = 0;
  int max_lines = 0;
  TextAlign align = TextAlign::start;
  TextEllipsize ellipsize = TextEllipsize::end;
  TextDirection direction = TextDirection::automatic;
  TextClusters clusters = TextClusters::extended;
  bool cluster_fonts = false;
  // Drawn this many quarter pixels right and down, on a bitmap one pixel
  // larger each way (padded), for text placed between pixels.
  std::uint8_t shift_x = 0;
  std::uint8_t shift_y = 0;
  bool padded = false;

  bool operator==(const TextKey&) const = default;
};

void hash_combine(std::size_t& seed, std::size_t value) {
  seed ^= value + 0x9e3779b97f4a7c15ULL + (seed << 12U) + (seed >> 4U);
}

struct TextKeyHash {
  std::size_t operator()(const TextKey& key) const noexcept {
    std::size_t seed = 0x7e4b2a9c5d3f8161ULL;
    hash_combine(seed, std::hash<std::string>{}(key.text));
    hash_combine(seed, std::hash<std::string>{}(key.family));
    hash_combine(seed, key.size_bits);
    hash_combine(seed, key.max_width_bits);
    hash_combine(seed, key.color_rgb);
    hash_combine(seed, static_cast<std::size_t>(key.weight));
    hash_combine(seed, static_cast<std::size_t>(key.max_lines));
    hash_combine(seed, static_cast<std::size_t>(key.align));
    hash_combine(seed, static_cast<std::size_t>(key.ellipsize));
    hash_combine(seed, static_cast<std::size_t>(key.direction));
    hash_combine(seed, static_cast<std::size_t>(key.clusters) | (static_cast<std::size_t>(key.cluster_fonts) << 8U));
    hash_combine(seed, static_cast<std::size_t>(key.shift_x) | (static_cast<std::size_t>(key.shift_y) << 8U) |
                           (static_cast<std::size_t>(key.padded) << 16U));
    return seed;
  }
};

struct CacheEntry {
  std::shared_ptr<const TextBitmap> bitmap;
  std::list<TextKey>::iterator lru;
  std::size_t bytes = 0;
};

std::uint8_t channel(float value) {
  return static_cast<std::uint8_t>(
      std::lround(std::clamp(value, 0.0F, 1.0F) * 255.0F));
}

std::uint32_t pack_rgb(const std::array<float, 4>& color) {
  return static_cast<std::uint32_t>(channel(color[0])) << 16U |
         static_cast<std::uint32_t>(channel(color[1])) << 8U |
         static_cast<std::uint32_t>(channel(color[2]));
}

class TextRenderer {
 public:
  TextRenderer() {
    cache_.max_load_factor(1.0F);
    cache_.reserve(max_cache_entries + 16);
  }

  TextRenderer(const TextRenderer&) = delete;
  TextRenderer& operator=(const TextRenderer&) = delete;

  std::shared_ptr<const TextBitmap> render(const TextKey& key, float size,
                                           float max_width,
                                           const std::array<float, 4>& color) {
    std::lock_guard _(mutex_);
    if (const auto found = cache_.find(key); found != cache_.end()) {
      lru_.splice(lru_.begin(), lru_, found->second.lru);
      return found->second.bitmap;
    }

    const detail::TextLayout layout = build_layout(key, size, max_width);
    auto bitmap = rasterize(layout, color, key.color_rgb == 0U, key.shift_x, key.shift_y, key.padded);

    lru_.push_front(key);
    const std::size_t bytes = bitmap->pixels->size() * sizeof(std::uint32_t);
    cache_.emplace(key, CacheEntry{bitmap, lru_.begin(), bytes});
    cache_bytes_ += bytes;
    evict_if_needed();
    return bitmap;
  }

  std::vector<CaretStop> caret_stops(const TextKey& key, float size) {
    const detail::TextLayout layout = build_layout(key, size, 0.0F);
    std::vector<CaretStop> stops;
    for (const auto& [offset, x] : detail::caret_positions(layout, key.text))
      stops.push_back({offset, x / text_scale});
    return stops;
  }

  std::vector<std::pair<std::size_t,std::size_t>> wrapped_lines(const TextKey& key,float size,float width) {
    auto uncut = key;
    uncut.max_lines = 0;
    uncut.ellipsize = TextEllipsize::none;
    const auto layout = build_layout(uncut, size, width);
    std::vector<std::pair<std::size_t,std::size_t>> out;
    out.reserve(layout.lines.size());
    for (const auto& line : layout.lines)
      if (line.source != std::string::npos)
        out.emplace_back(line.source, line.source + line.text.size());
    if (out.empty()) out.emplace_back(0,0);
    return out;
  }

 private:
  static detail::TextLayout build_layout(const TextKey& key, float size, float max_width) {
    detail::FontSpec font;
    font.family = key.family;
    font.weight = key.weight;
    font.size = std::max(1.0F, size) * text_scale;
    detail::LayoutOptions options;
    options.max_width = max_width * text_scale;
    options.max_lines = key.max_lines;
    options.align = key.align;
    options.ellipsize = key.ellipsize;
    options.direction = key.direction;
    options.clusters = key.clusters;
    options.cluster_fonts = key.cluster_fonts;
    return detail::layout_text(key.text, font, options);
  }

  static TextMetrics measure(const detail::TextLayout& layout) {
    constexpr float units = 1.0F / text_scale;
    const float ascent = layout.first_baseline() * units;
    const float descent = (layout.height - layout.first_baseline()) * units;
    return {
        layout.width * units,
        layout.clip_valid ? std::min(layout.clip_top * units, -ascent) : -ascent,
        layout.clip_valid ? std::max(layout.clip_bottom * units, descent) : descent,
    };
  }

  static std::shared_ptr<TextBitmap> rasterize(const detail::TextLayout& layout,
                                                const std::array<float, 4>& color,
                                                bool alpha_mask, int shift_x, int shift_y,
                                                bool padded) {
    const detail::TextRaster raster =
        detail::rasterize_layout(layout, alpha_mask, color, shift_x, shift_y, padded);
    const TextMetrics metrics = measure(layout);
    const int baseline = static_cast<int>(std::floor(layout.first_baseline())) + raster.extra_top;

    auto bitmap = std::make_shared<TextBitmap>();
    bitmap->width = static_cast<std::uint32_t>(raster.width);
    bitmap->height = static_cast<std::uint32_t>(raster.height);
    bitmap->offset_x = static_cast<float>(-raster.extra_left) / text_scale;
    bitmap->offset_y = -metrics.top - static_cast<float>(baseline) / text_scale;
    bitmap->metrics = metrics;
    bitmap->alpha_mask = alpha_mask;
    const std::size_t pixel_count = static_cast<std::size_t>(raster.width) * raster.height;
    std::vector<std::uint32_t> pixels(alpha_mask ? (pixel_count + 3U) / 4U : pixel_count);
    for (std::size_t index = 0; index < pixel_count; ++index) {
      if (alpha_mask) {
        pixels[index / 4U] |= static_cast<std::uint32_t>(raster.data[index]) << ((index & 3U) * 8U);
      } else {
        const std::uint8_t* pixel = raster.data.data() + index * 4;
        pixels[index] = static_cast<std::uint32_t>(pixel[0]) |
            static_cast<std::uint32_t>(pixel[1]) << 8U |
            static_cast<std::uint32_t>(pixel[2]) << 16U |
            static_cast<std::uint32_t>(pixel[3]) << 24U;
      }
    }
    bitmap->pixels = std::make_shared<const std::vector<std::uint32_t>>(std::move(pixels));
    return bitmap;
  }

  void evict_if_needed() {
    while (lru_.size() > 1 &&
           (cache_.size() > max_cache_entries || cache_bytes_ > max_cache_bytes)) {
      const auto found = cache_.find(lru_.back());
      if (found != cache_.end()) {
        cache_bytes_ -= found->second.bytes;
        cache_.erase(found);
      }
      lru_.pop_back();
    }
  }

  std::mutex mutex_;
  std::unordered_map<TextKey, CacheEntry, TextKeyHash> cache_;
  std::list<TextKey> lru_;
  std::size_t cache_bytes_ = 0;
};

TextRenderer& text_renderer() {
  static TextRenderer renderer;
  return renderer;
}

// The part of a bitmap from (clip_x, clip_y) on: ink left of or above the
// surface is cut off rather than drawn at a negative position.
Pixels crop(const TextBitmap& bitmap, std::uint32_t clip_x, std::uint32_t clip_y) {
  if (clip_x == 0 && clip_y == 0) return bitmap.pixels;
  const std::uint32_t visible_width = bitmap.width - clip_x;
  const std::uint32_t visible_height = bitmap.height - clip_y;
  const std::size_t count = static_cast<std::size_t>(visible_width) * visible_height;
  std::vector<std::uint32_t> pixels(bitmap.alpha_mask ? (count + 3U) / 4U : count);
  for (std::uint32_t y = 0; y < visible_height; ++y) {
    for (std::uint32_t x = 0; x < visible_width; ++x) {
      const std::size_t src = static_cast<std::size_t>(y + clip_y) * bitmap.width + x + clip_x;
      const std::size_t dst = static_cast<std::size_t>(y) * visible_width + x;
      if (bitmap.alpha_mask) {
        const auto alpha = ((*bitmap.pixels)[src / 4U] >> ((src & 3U) * 8U)) & 255U;
        pixels[dst / 4U] |= alpha << ((dst & 3U) * 8U);
      } else pixels[dst] = (*bitmap.pixels)[src];
    }
  }
  return std::make_shared<const std::vector<std::uint32_t>>(std::move(pixels));
}

}  // namespace

struct ShiftedText {
  TextKey key;
  float size = 0.0F;
  float max_width = 0.0F;
  std::array<float, 4> color{};
  std::uint32_t clip_x = 0;
  std::uint32_t clip_y = 0;
};

bool operator==(const ShiftedText& a, const ShiftedText& b) {
  return a.key == b.key && a.clip_x == b.clip_x && a.clip_y == b.clip_y && a.color == b.color;
}

Pixels shifted_text(const ShiftedText& text, int quarter_x, int quarter_y) {
  TextKey key = text.key;
  key.shift_x = static_cast<std::uint8_t>(quarter_x);
  key.shift_y = static_cast<std::uint8_t>(quarter_y);
  return crop(*text_renderer().render(key, text.size, text.max_width, text.color), text.clip_x, text.clip_y);
}

std::vector<std::size_t> grapheme_offsets(std::string_view text) { return detail::grapheme_offsets(text); }

std::vector<CaretStop> caret_stops(std::string_view text, std::string_view font, float size,
                                   int weight, TextDirection direction) {
  if (!std::isfinite(size) || size <= 0.0F)
    throw std::invalid_argument("text size must be positive and finite");
  TextKey key;
  key.text.assign(text);
  key.family.assign(font.empty() ? "sans-serif" : font);
  key.size_bits = std::bit_cast<std::uint32_t>(size);
  key.weight = weight;
  key.direction = direction;
  return text_renderer().caret_stops(key, size);
}

std::vector<std::pair<std::size_t,std::size_t>> wrapped_text_lines(
    std::string_view text,std::string_view font,float size,int weight,float width) {
  if (!std::isfinite(size) || size<=0 || !std::isfinite(width) || width<=0)
    throw std::invalid_argument("text size and wrap width must be positive and finite");
  if (text.empty()) return {{0,0}};
  TextKey key;
  key.text.assign(text);
  key.family.assign(font.empty()?"sans-serif":font);
  key.size_bits=std::bit_cast<std::uint32_t>(size);
  key.weight=weight;
  return text_renderer().wrapped_lines(key,size,width);
}

std::pair<float, float> add_text(Scene& scene, std::string_view text,
                                 std::string_view font, float size, int weight,
                                 const Rectangle& style,
                                 const TextOptions& options) {
  if (!std::isfinite(size) || size <= 0.0F)
    throw std::invalid_argument("text size must be positive and finite");
  if (!std::isfinite(options.max_width) || options.max_width < 0.0F)
    throw std::invalid_argument("text max_width must be finite and non-negative");
  if (options.max_lines < 0)
    throw std::invalid_argument("text max_lines cannot be negative");
  if (text.empty()) return {0.0F, 0.0F};

  const bool alpha_mask = !contains_color_glyph(text);
  TextKey key;
  key.text.assign(text);
  key.family.assign(font.empty() ? "sans-serif" : font);
  key.size_bits = std::bit_cast<std::uint32_t>(size);
  key.max_width_bits = std::bit_cast<std::uint32_t>(options.max_width);
  key.color_rgb = alpha_mask ? 0U : pack_rgb(style.color);
  key.weight = weight;
  key.max_lines = options.max_lines;
  key.align = options.align;
  key.ellipsize = options.ellipsize;
  key.direction = options.direction;
  key.clusters = options.clusters;
  key.cluster_fonts = options.cluster_fonts;
  key.padded = !options.pixel_snap;

  const auto bitmap = text_renderer().render(
      key, size, options.max_width, style.color);
  Rectangle carrier = style;
  carrier.x += bitmap->offset_x;
  carrier.y += bitmap->offset_y;
  carrier.width = static_cast<float>(bitmap->width) / text_scale;
  carrier.height = static_cast<float>(bitmap->height) / text_scale;
  // Ink may extend left or above the logical origin. Clip only the raster;
  // keep the logical metrics intact for parent layout and hit testing.
  const auto clipped_pixels = [](float origin, std::uint32_t extent) {
    return std::min(extent, static_cast<std::uint32_t>(
        std::max(0.0F, -std::round(origin))));
  };
  const std::uint32_t clip_x = clipped_pixels(carrier.x, bitmap->width);
  const std::uint32_t clip_y = clipped_pixels(carrier.y, bitmap->height);
  if (clip_x == bitmap->width || clip_y == bitmap->height)
    return {bitmap->metrics.width, bitmap->metrics.bottom - bitmap->metrics.top};
  carrier.x = std::max(0.0F, carrier.x + static_cast<float>(clip_x));
  carrier.y = std::max(0.0F, carrier.y + static_cast<float>(clip_y));
  const std::uint32_t visible_width = bitmap->width - clip_x;
  const std::uint32_t visible_height = bitmap->height - clip_y;
  carrier.width = static_cast<float>(visible_width) / text_scale;
  carrier.height = static_cast<float>(visible_height) / text_scale;
  carrier.visible = false;
  carrier.color = bitmap->alpha_mask
      ? style.color
      : std::array<float, 4>{1.0F, 1.0F, 1.0F, style.color[3]};
  const std::size_t carrier_index = scene.rectangles.size();
  scene.add(carrier);
  Raster raster;
  raster.carrier = carrier_index;
  raster.width = visible_width;
  raster.height = visible_height;
  raster.rgba = crop(*bitmap, clip_x, clip_y);
  raster.use_tint = raster.alpha_mask = bitmap->alpha_mask;
  raster.pixel_snap = true;
  if (!options.pixel_snap) {
    auto shifted = std::make_shared<ShiftedText>();
    shifted->key = key;
    shifted->size = size;
    shifted->max_width = options.max_width;
    shifted->color = style.color;
    shifted->clip_x = clip_x;
    shifted->clip_y = clip_y;
    raster.shifted = std::move(shifted);
  }
  scene.rasters.push_back(std::move(raster));
  return {bitmap->metrics.width, bitmap->metrics.bottom - bitmap->metrics.top};
}

namespace detail {

TextImage rasterize_text(std::string_view text, std::string_view font, float size, int weight,
                         const std::array<float, 4>& color) {
  if (!std::isfinite(size) || size <= 0.0F) throw std::invalid_argument("text size must be positive and finite");
  TextImage image;
  if (text.empty()) return image;
  const bool alpha_mask = !contains_color_glyph(text);
  TextKey key;
  key.text.assign(text);
  key.family.assign(font.empty() ? "sans-serif" : font);
  key.size_bits = std::bit_cast<std::uint32_t>(size);
  key.max_width_bits = std::bit_cast<std::uint32_t>(0.0F);
  key.color_rgb = alpha_mask ? 0U : pack_rgb(color);
  key.weight = weight;
  key.align = TextAlign::start;
  key.ellipsize = TextEllipsize::none;
  const auto bitmap = text_renderer().render(key, size, 0.0F, color);
  image.width = bitmap->width;
  image.height = bitmap->height;
  image.pixels = bitmap->pixels;
  image.alpha_mask = bitmap->alpha_mask;
  image.origin_x = -bitmap->offset_x * text_scale;
  image.baseline_y = -(bitmap->offset_y + bitmap->metrics.top) * text_scale;
  image.scale = text_scale;
  image.advance = bitmap->metrics.width;
  return image;
}

}  // namespace detail

}  // namespace vw
