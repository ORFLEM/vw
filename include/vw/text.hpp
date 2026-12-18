#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

#include "vw/scene.hpp"

namespace vw {

enum class TextAlign : std::uint8_t { start, center, end };
// Where text that does not fit is cut and marked with an ellipsis.
enum class TextEllipsize : std::uint8_t { none, start, middle, end };
// automatic takes the direction of the first strong character.
enum class TextDirection : std::uint8_t { automatic, ltr, rtl };
// What counts as one character when cutting and choosing fonts: extended
// grapheme clusters, or legacy ones (no prepended marks or spacing marks).
enum class TextClusters : std::uint8_t { extended, legacy };

struct TextOptions {
  float max_width = 0.0F;
  int max_lines = 0;
  TextAlign align = TextAlign::start;
  TextEllipsize ellipsize = TextEllipsize::end;
  bool pixel_snap = true;
  TextDirection direction = TextDirection::automatic;
  TextClusters clusters = TextClusters::extended;
  bool cluster_fonts = false;
};

struct CaretStop {
  std::size_t offset = 0;  // byte offset of a UTF-8 character boundary
  float x = 0.0F;          // logical pixels from the text origin
};

// Caret positions at every character boundary of one unwrapped line,
// including the end of the text, laid out exactly as add_text draws it.
std::vector<CaretStop> caret_stops(std::string_view text, std::string_view font, float size,
                                   int weight, TextDirection direction = TextDirection::automatic);

// Byte offsets where each user-perceived character (extended grapheme
// cluster) of UTF-8 text starts, then text.size().
std::vector<std::size_t> grapheme_offsets(std::string_view text);

// The byte ranges of the visual lines, wrapping at word/grapheme boundaries.
std::vector<std::pair<std::size_t,std::size_t>> wrapped_text_lines(
    std::string_view text, std::string_view font, float size, int weight, float width);

std::pair<float, float> add_text(Scene& scene, std::string_view text,
                                 std::string_view font, float size, int weight,
                                 const Rectangle& style,
                                 const TextOptions& options = {});

// A copy of shifted text drawn quarter_x and quarter_y quarters of a pixel
// right and down (0..3), the size of the raster that carries it.
Pixels shifted_text(const ShiftedText& text, int quarter_x, int quarter_y);

}  // namespace vw
