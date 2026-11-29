#pragma once

#include <cstdint>
#include <vector>

namespace vw::detail {

enum class Break : std::uint8_t { none, allowed, mandatory };

std::vector<Break> line_breaks(const std::vector<char32_t>& text);

}  // namespace vw::detail
