#pragma once

#include <cstddef>
#include <string_view>
#include <utility>
#include <vector>

#include "vw/scene.hpp"

namespace vw {

struct TextOptions {
  float max_width = 0.0F;
  int max_lines = 0;
  std::string_view align = "start";
  std::string_view ellipsize = "end";
  bool pixel_snap = true;
  std::string_view direction = "auto";
};

struct CaretStop {
  std::size_t offset = 0;  // byte offset of a UTF-8 character boundary
  float x = 0.0F;          // logical pixels from the text origin
};

// Caret positions at every character boundary of one unwrapped line,
// including the end of the text, laid out exactly as add_text draws it.
std::vector<CaretStop> caret_stops(std::string_view text, std::string_view font, float size,
                                   int weight, std::string_view direction = "auto");

std::pair<float, float> add_text(Scene& scene, std::string_view text,
                                 std::string_view font, float size, int weight,
                                 const Rectangle& style,
                                 const TextOptions& options = {});

// A copy of shifted text drawn quarter_x and quarter_y quarters of a pixel
// right and down (0..3), the size of the raster that carries it.
Pixels shifted_text(const ShiftedText& text, int quarter_x, int quarter_y);

}  // namespace vw
