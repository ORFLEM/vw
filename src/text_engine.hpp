#pragma once

#include "bidi.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vw::detail {

using vw::TextAlign;
using vw::TextClusters;
using vw::TextDirection;
using vw::TextEllipsize;

struct FontSpec {
  std::string_view family = "sans-serif";
  int weight = 80;
  bool italic = false;
  float size = 16.0F;
};

struct LayoutOptions {
  float max_width = 0.0F;
  int max_lines = 0;
  TextAlign align = TextAlign::start;
  TextEllipsize ellipsize = TextEllipsize::end;
  TextDirection direction = TextDirection::automatic;
  TextClusters clusters = TextClusters::extended;
  bool cluster_fonts = false;
};

struct ShapedGlyph {
  std::uint32_t font = 0;
  std::uint32_t index = 0;
  float x = 0.0F;
  float y = 0.0F;
  float advance = 0.0F;
  std::uint32_t cluster = 0;
  bool rtl = false;
};

struct TextLine {
  std::string text;
  std::size_t source = std::string::npos;
  std::vector<ShapedGlyph> glyphs;
  float x = 0.0F;
  float width = 0.0F;
  float ascent = 0.0F;
  float descent = 0.0F;
  float baseline = 0.0F;
  bool rtl = false;
};

struct TextLayout {
  std::vector<TextLine> lines;
  float size = 0.0F;
  float width = 0.0F;
  float height = 0.0F;
  float clip_top = 0.0F;
  float clip_bottom = 0.0F;
  bool clip_valid = false;

  float first_baseline() const { return lines.empty() ? 0.0F : lines.front().baseline; }
};

TextLayout layout_text(std::string_view text, const FontSpec& font,
                       const LayoutOptions& options = {});

struct TextRaster {
  int width = 1;
  int height = 1;
  int extra_left = 0;
  int extra_top = 0;
  bool alpha_mask = true;
  std::vector<std::uint8_t> data;
};

TextRaster rasterize_layout(const TextLayout& layout, bool alpha_mask,
                            const std::array<float, 4>& color, int quarter_x = 0,
                            int quarter_y = 0, bool padded = false);

class OutlineSink {
 public:
  virtual ~OutlineSink() = default;
  virtual void move_to(double x, double y) = 0;
  virtual void line_to(double x, double y) = 0;
  virtual void cubic_to(double x1, double y1, double x2, double y2, double x, double y) = 0;
  virtual void close() = 0;
};

void outline_layout(const TextLayout& layout, double x, double y, OutlineSink& sink);

std::vector<std::pair<std::size_t, float>> caret_positions(const TextLayout& layout,
                                                           std::string_view text);

bool contains_color_glyph(std::string_view text);

std::vector<std::size_t> grapheme_offsets(std::string_view text);

}  // namespace vw::detail
