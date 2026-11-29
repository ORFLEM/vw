#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace vw::detail::bidi {

enum class Direction : std::uint8_t { automatic, ltr, rtl };

struct Paragraph {
  std::uint8_t level = 0;
  std::vector<std::uint8_t> levels;
};

Paragraph resolve(const std::vector<char32_t>& text, Direction direction);

std::vector<std::uint8_t> line_levels(const std::vector<char32_t>& text, const Paragraph& paragraph,
                                      std::size_t begin, std::size_t end);

std::vector<std::size_t> visual_order(const std::vector<std::uint8_t>& levels);

}  // namespace vw::detail::bidi
