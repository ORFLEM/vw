// vw-unicodegen <ucd-dir> > src/unicode_data.hpp

#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <print>
#include <regex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr std::uint32_t code_space = 0x110000;

const std::vector<std::string> bidi_names = {
    "L", "R", "AL", "EN", "ES", "ET", "AN", "CS", "NSM", "BN", "B", "S",
    "WS", "ON", "LRE", "LRO", "RLE", "RLO", "PDF", "LRI", "RLI", "FSI", "PDI"};

const std::map<std::string, std::string> bidi_long_names = {
    {"Left_To_Right", "L"},     {"Right_To_Left", "R"},     {"Arabic_Letter", "AL"},
    {"European_Number", "EN"},  {"European_Separator", "ES"}, {"European_Terminator", "ET"},
    {"Arabic_Number", "AN"},    {"Common_Separator", "CS"}, {"Nonspacing_Mark", "NSM"},
    {"Boundary_Neutral", "BN"}, {"Paragraph_Separator", "B"}, {"Segment_Separator", "S"},
    {"White_Space", "WS"},      {"Other_Neutral", "ON"}};

const std::vector<std::string> line_break_names = {
    "XX", "BK", "CR", "LF", "NL", "SP", "ZW", "ZWJ", "CM", "WJ", "GL", "BA", "BB", "B2",
    "HY", "HH", "CB", "CL", "CP", "EX", "IN", "NS", "OP", "QU", "IS", "NU", "PO", "PR",
    "SY", "AI", "AK", "AL", "AP", "AS", "CJ", "EB", "EM", "H2", "H3", "HL", "ID", "JL",
    "JV", "JT", "RI", "SA", "SG", "VF", "VI"};

struct Entry {
  std::uint32_t first = 0;
  std::uint32_t last = 0;
  std::string value;
};

std::string trim(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r'))
    text.remove_suffix(1);
  return std::string(text);
}

std::optional<Entry> parse(std::string_view line) {
  const std::size_t semicolon = line.find(';');
  if (semicolon == std::string_view::npos) return std::nullopt;
  const std::string range = trim(line.substr(0, semicolon));
  std::string_view rest = line.substr(semicolon + 1);
  rest = rest.substr(0, rest.find('#'));
  rest = rest.substr(0, rest.find(';'));
  if (range.empty()) return std::nullopt;
  Entry entry;
  const std::size_t dots = range.find("..");
  entry.first = static_cast<std::uint32_t>(std::stoul(range.substr(0, dots), nullptr, 16));
  entry.last = dots == std::string::npos
      ? entry.first : static_cast<std::uint32_t>(std::stoul(range.substr(dots + 2), nullptr, 16));
  entry.value = trim(rest);
  return entry;
}

void read_property(const std::filesystem::path& path, std::vector<std::string>& values) {
  std::ifstream input(path);
  if (!input) throw std::runtime_error("cannot read " + path.string());
  std::vector<Entry> missing;
  std::vector<Entry> data;
  for (std::string line; std::getline(input, line);) {
    constexpr std::string_view marker = "# @missing:";
    if (line.starts_with(marker)) {
      if (auto entry = parse(std::string_view(line).substr(marker.size()))) missing.push_back(*entry);
      continue;
    }
    if (line.empty() || line.front() == '#') continue;
    if (auto entry = parse(line)) data.push_back(*entry);
  }
  for (const auto* list : {&missing, &data})
    for (const auto& entry : *list)
      for (std::uint32_t c = entry.first; c <= entry.last && c < code_space; ++c) values[c] = entry.value;
}

std::size_t index_of(const std::vector<std::string>& names, const std::string& name,
                     const char* property) {
  for (std::size_t i = 0; i < names.size(); ++i) if (names[i] == name) return i;
  throw std::runtime_error(std::string("unknown ") + property + " value " + name);
}

void emit_ranges(const char* name, const std::vector<std::uint8_t>& values) {
  std::println("inline constexpr Range {}[] = {{", name);
  std::size_t count = 0;
  std::string line;
  for (std::uint32_t c = 0; c < code_space; ++c) {
    if (c != 0 && values[c] == values[c - 1]) continue;
    line += std::format("{{0x{:X},{}}},", c, values[c]);
    if (++count % 8 == 0) {
      std::println("    {}", line);
      line.clear();
    }
  }
  if (!line.empty()) std::println("    {}", line);
  std::println("}};");
}

void emit_enum(const char* name, const std::vector<std::string>& names) {
  std::print("enum class {} : std::uint8_t {{", name);
  for (std::size_t i = 0; i < names.size(); ++i)
    std::print("{}{}{}", i % 12 == 0 ? "\n  " : " ", names[i], i + 1 < names.size() ? "," : "");
  std::println("\n}};");
}

std::string version_of(const std::filesystem::path& path) {
  std::ifstream input(path);
  std::string first;
  std::getline(input, first);
  static const std::regex pattern(R"(-(\d+\.\d+\.\d+)\.txt)");
  std::smatch match;
  return std::regex_search(first, match, pattern) ? match[1].str() : "unknown";
}

}  // namespace

int main(int argc, char** argv) try {
  if (argc != 2) {
    std::println(stderr, "usage: vw-unicodegen <ucd-dir> > src/unicode_data.hpp");
    return 2;
  }
  const std::filesystem::path root = argv[1];

  std::vector<std::string> text(code_space);
  read_property(root / "extracted/DerivedBidiClass.txt", text);
  std::vector<std::uint8_t> bidi(code_space);
  for (std::uint32_t c = 0; c < code_space; ++c) {
    std::string name = text[c];
    if (const auto found = bidi_long_names.find(name); found != bidi_long_names.end()) name = found->second;
    bidi[c] = static_cast<std::uint8_t>(index_of(bidi_names, name, "Bidi_Class"));
  }

  std::fill(text.begin(), text.end(), std::string());
  read_property(root / "LineBreak.txt", text);
  std::vector<std::uint8_t> line_break(code_space);
  for (std::uint32_t c = 0; c < code_space; ++c)
    line_break[c] = static_cast<std::uint8_t>(index_of(line_break_names, text[c], "Line_Break"));

  std::fill(text.begin(), text.end(), std::string());
  read_property(root / "EastAsianWidth.txt", text);
  std::vector<std::uint8_t> east_asian(code_space);
  for (std::uint32_t c = 0; c < code_space; ++c)
    east_asian[c] = text[c] == "F" || text[c] == "W" || text[c] == "H";

  std::vector<std::uint8_t> pictographic(code_space);
  {
    std::ifstream input(root / "emoji/emoji-data.txt");
    if (!input) throw std::runtime_error("cannot read emoji/emoji-data.txt");
    for (std::string line; std::getline(input, line);) {
      if (line.empty() || line.front() == '#') continue;
      const auto entry = parse(line);
      if (!entry || entry->value != "Extended_Pictographic") continue;
      for (std::uint32_t c = entry->first; c <= entry->last; ++c) pictographic[c] = 1;
    }
  }

  struct Bracket { std::uint32_t code, pair; bool opening; };
  std::vector<Bracket> brackets;
  {
    std::ifstream input(root / "BidiBrackets.txt");
    if (!input) throw std::runtime_error("cannot read BidiBrackets.txt");
    for (std::string line; std::getline(input, line);) {
      if (line.empty() || line.front() == '#') continue;
      std::vector<std::string> fields;
      std::string_view rest = std::string_view(line).substr(0, line.find('#'));
      while (true) {
        const std::size_t semicolon = rest.find(';');
        fields.push_back(trim(rest.substr(0, semicolon)));
        if (semicolon == std::string_view::npos) break;
        rest.remove_prefix(semicolon + 1);
      }
      if (fields.size() < 3) continue;
      brackets.push_back({static_cast<std::uint32_t>(std::stoul(fields[0], nullptr, 16)),
                          static_cast<std::uint32_t>(std::stoul(fields[1], nullptr, 16)),
                          fields[2] == "o"});
    }
  }

  std::println("#pragma once");
  std::println();
  std::println("// Generated by tools/vw-unicodegen.cpp, Unicode {}.", version_of(root / "LineBreak.txt"));
  std::println();
  std::println("#include <algorithm>");
  std::println("#include <cstdint>");
  std::println("#include <iterator>");
  std::println();
  std::println("namespace vw::detail::unicode {{");
  std::println();
  emit_enum("BidiClass", bidi_names);
  std::println();
  emit_enum("LineBreak", line_break_names);
  std::println();
  std::println("struct Range {{");
  std::println("  char32_t first;");
  std::println("  std::uint8_t value;");
  std::println("}};");
  std::println();
  emit_ranges("bidi_class_ranges", bidi);
  std::println();
  emit_ranges("line_break_ranges", line_break);
  std::println();
  emit_ranges("east_asian_ranges", east_asian);
  std::println();
  emit_ranges("pictographic_ranges", pictographic);
  std::println();
  std::println("struct Bracket {{");
  std::println("  char32_t code;");
  std::println("  char32_t pair;");
  std::println("  bool opening;");
  std::println("}};");
  std::println();
  std::println("inline constexpr Bracket brackets[] = {{");
  for (const auto& bracket : brackets)
    std::println("    {{0x{:X}, 0x{:X}, {}}},", bracket.code, bracket.pair, bracket.opening);
  std::println("}};");
  std::println();
  std::println(R"(template <std::size_t N>
constexpr std::uint8_t lookup(const Range (&ranges)[N], char32_t c) {{
  const auto found = std::upper_bound(std::begin(ranges), std::end(ranges), c,
      [](char32_t value, const Range& range) {{ return value < range.first; }});
  return std::prev(found)->value;
}}

constexpr BidiClass bidi_class(char32_t c) {{
  return c < 0x110000 ? static_cast<BidiClass>(lookup(bidi_class_ranges, c)) : BidiClass::L;
}}
constexpr LineBreak line_break(char32_t c) {{
  return c < 0x110000 ? static_cast<LineBreak>(lookup(line_break_ranges, c)) : LineBreak::XX;
}}
constexpr bool east_asian(char32_t c) {{
  return c < 0x110000 && lookup(east_asian_ranges, c) != 0;
}}
constexpr bool extended_pictographic(char32_t c) {{
  return c < 0x110000 && lookup(pictographic_ranges, c) != 0;
}}
constexpr const Bracket* bracket(char32_t c) {{
  const auto found = std::lower_bound(std::begin(brackets), std::end(brackets), c,
      [](const Bracket& entry, char32_t value) {{ return entry.code < value; }});
  return found != std::end(brackets) && found->code == c ? found : nullptr;
}})");
  std::println();
  std::println("}}  // namespace vw::detail::unicode");
  return 0;
} catch (const std::exception& error) {
  std::println(stderr, "vw-unicodegen: {}", error.what());
  return 1;
}
