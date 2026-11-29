#include "bidi.hpp"

#include "unicode_data.hpp"

#include <algorithm>
#include <optional>

namespace vw::detail::bidi {
namespace {

using C = unicode::BidiClass;
constexpr std::size_t npos = static_cast<std::size_t>(-1);
constexpr int max_depth = 125;
constexpr std::size_t max_brackets = 63;

bool removed(C t) {
  return t == C::RLE || t == C::LRE || t == C::RLO || t == C::LRO || t == C::PDF || t == C::BN;
}

bool initiator(C t) { return t == C::LRI || t == C::RLI || t == C::FSI; }

bool neutral(C t) {
  return t == C::B || t == C::S || t == C::WS || t == C::ON || initiator(t) || t == C::PDI;
}

std::optional<C> strong(C t) {
  if (t == C::L) return C::L;
  if (t == C::R || t == C::AL || t == C::EN || t == C::AN) return C::R;
  return std::nullopt;
}

char32_t canonical(char32_t c) {
  if (c == 0x2329) return 0x3008;
  if (c == 0x232A) return 0x3009;
  return c;
}

std::vector<std::size_t> matching_pdi(const std::vector<C>& types) {
  std::vector<std::size_t> match(types.size(), npos);
  std::vector<std::size_t> stack;
  for (std::size_t i = 0; i < types.size(); ++i) {
    if (initiator(types[i])) stack.push_back(i);
    else if (types[i] == C::PDI && !stack.empty()) {
      match[stack.back()] = i;
      stack.pop_back();
    } else if (types[i] == C::B) stack.clear();
  }
  return match;
}

std::optional<std::uint8_t> first_strong(const std::vector<C>& types, const std::vector<std::size_t>& match,
                                         std::size_t begin, std::size_t end) {
  for (std::size_t i = begin; i < end; ++i) {
    const C t = types[i];
    if (t == C::L) return 0;
    if (t == C::R || t == C::AL) return 1;
    if (t == C::B) break;
    if (initiator(t)) {
      if (match[i] == npos) break;
      i = match[i];
    }
  }
  return std::nullopt;
}

struct Sequence {
  std::vector<std::size_t> indices;
  C sos = C::L;
  C eos = C::L;
  std::uint8_t level = 0;
};

void resolve_weak(const Sequence& sequence, const std::vector<C>& original, std::vector<C>& types) {
  const auto& seq = sequence.indices;
  const std::size_t count = seq.size();
  for (std::size_t k = 0; k < count; ++k) {
    C& t = types[seq[k]];
    if (t != C::NSM) continue;
    if (k == 0) t = sequence.sos;
    else {
      const C previous = original[seq[k - 1]];
      t = initiator(previous) || previous == C::PDI ? C::ON : types[seq[k - 1]];
    }
  }
  C last = sequence.sos;
  for (std::size_t k = 0; k < count; ++k) {
    C& t = types[seq[k]];
    if (t == C::L || t == C::R || t == C::AL) last = t;
    else if (t == C::EN && last == C::AL) t = C::AN;
  }
  for (std::size_t k = 0; k < count; ++k)
    if (types[seq[k]] == C::AL) types[seq[k]] = C::R;
  for (std::size_t k = 1; k + 1 < count; ++k) {
    C& t = types[seq[k]];
    const C before = types[seq[k - 1]];
    const C after = types[seq[k + 1]];
    if (t == C::ES && before == C::EN && after == C::EN) t = C::EN;
    else if (t == C::CS && before == after && (before == C::EN || before == C::AN)) t = before;
  }
  for (std::size_t k = 0; k < count;) {
    if (types[seq[k]] != C::ET) {
      ++k;
      continue;
    }
    std::size_t end = k;
    while (end < count && types[seq[end]] == C::ET) ++end;
    const bool touches = (k > 0 && types[seq[k - 1]] == C::EN) || (end < count && types[seq[end]] == C::EN);
    if (touches)
      for (std::size_t j = k; j < end; ++j) types[seq[j]] = C::EN;
    k = end;
  }
  for (std::size_t k = 0; k < count; ++k) {
    C& t = types[seq[k]];
    if (t == C::ES || t == C::ET || t == C::CS) t = C::ON;
  }
  last = sequence.sos;
  for (std::size_t k = 0; k < count; ++k) {
    C& t = types[seq[k]];
    if (t == C::L || t == C::R) last = t;
    else if (t == C::EN && last == C::L) t = C::L;
  }
}

void resolve_brackets(const Sequence& sequence, const std::vector<char32_t>& text,
                      const std::vector<C>& original, std::vector<C>& types) {
  const auto& seq = sequence.indices;
  struct Open {
    char32_t pair;
    std::size_t position;
  };
  std::vector<Open> stack;
  std::vector<std::pair<std::size_t, std::size_t>> pairs;
  for (std::size_t k = 0; k < seq.size(); ++k) {
    if (types[seq[k]] != C::ON) continue;
    const auto* bracket = unicode::bracket(text[seq[k]]);
    if (bracket == nullptr) continue;
    if (bracket->opening) {
      if (stack.size() == max_brackets) break;
      stack.push_back({canonical(bracket->pair), k});
      continue;
    }
    const char32_t closing = canonical(text[seq[k]]);
    for (std::size_t s = stack.size(); s-- > 0;) {
      if (stack[s].pair != closing) continue;
      pairs.emplace_back(stack[s].position, k);
      stack.resize(s);
      break;
    }
  }
  std::sort(pairs.begin(), pairs.end());
  const C embedding = sequence.level % 2 != 0 ? C::R : C::L;
  const C opposite = embedding == C::L ? C::R : C::L;
  const auto set = [&](std::size_t k, C value) {
    types[seq[k]] = value;
    for (std::size_t j = k + 1; j < seq.size() && original[seq[j]] == C::NSM; ++j) types[seq[j]] = value;
  };
  for (const auto& [open, close] : pairs) {
    bool found_embedding = false;
    bool found_opposite = false;
    for (std::size_t k = open + 1; k < close; ++k) {
      const auto s = strong(types[seq[k]]);
      if (!s) continue;
      if (*s == embedding) {
        found_embedding = true;
        break;
      }
      found_opposite = true;
    }
    std::optional<C> value;
    if (found_embedding) value = embedding;
    else if (found_opposite) {
      C context = sequence.sos;
      for (std::size_t k = open; k-- > 0;) {
        if (const auto s = strong(types[seq[k]])) {
          context = *s;
          break;
        }
      }
      value = context == opposite ? opposite : embedding;
    }
    if (!value) continue;
    set(open, *value);
    set(close, *value);
  }
}

void resolve_neutral(const Sequence& sequence, std::vector<C>& types) {
  const auto& seq = sequence.indices;
  const C embedding = sequence.level % 2 != 0 ? C::R : C::L;
  for (std::size_t k = 0; k < seq.size();) {
    if (!neutral(types[seq[k]])) {
      ++k;
      continue;
    }
    std::size_t end = k;
    while (end < seq.size() && neutral(types[seq[end]])) ++end;
    const C before = k == 0 ? sequence.sos : strong(types[seq[k - 1]]).value_or(embedding);
    const C after = end == seq.size() ? sequence.eos : strong(types[seq[end]]).value_or(embedding);
    const C value = before == after ? before : embedding;
    for (std::size_t j = k; j < end; ++j) types[seq[j]] = value;
    k = end;
  }
}

}  // namespace

Paragraph resolve(const std::vector<char32_t>& text, Direction direction) {
  const std::size_t n = text.size();
  std::vector<C> original(n);
  for (std::size_t i = 0; i < n; ++i) original[i] = unicode::bidi_class(text[i]);
  std::vector<C> types = original;
  const auto match = matching_pdi(original);

  Paragraph paragraph;
  if (direction == Direction::automatic) paragraph.level = first_strong(original, match, 0, n).value_or(0);
  else paragraph.level = direction == Direction::rtl ? 1 : 0;
  auto& levels = paragraph.levels;
  levels.assign(n, paragraph.level);

  struct Entry {
    std::uint8_t level;
    C override;
    bool isolate;
  };
  std::vector<Entry> stack{{paragraph.level, C::ON, false}};
  int overflow_isolate = 0;
  int overflow_embedding = 0;
  int valid_isolate = 0;
  const auto next_level = [&](bool rtl) {
    const int current = stack.back().level;
    return rtl ? (current + 1) | 1 : (current + 2) & ~1;
  };
  const auto apply_override = [&](std::size_t i) {
    if (stack.back().override != C::ON) types[i] = stack.back().override;
  };
  for (std::size_t i = 0; i < n; ++i) {
    const C t = original[i];
    switch (t) {
      case C::RLE: case C::LRE: case C::RLO: case C::LRO: {
        levels[i] = stack.back().level;
        const int level = next_level(t == C::RLE || t == C::RLO);
        if (level <= max_depth && overflow_isolate == 0 && overflow_embedding == 0)
          stack.push_back({static_cast<std::uint8_t>(level),
                           t == C::RLO ? C::R : t == C::LRO ? C::L : C::ON, false});
        else if (overflow_isolate == 0) ++overflow_embedding;
        break;
      }
      case C::RLI: case C::LRI: case C::FSI: {
        levels[i] = stack.back().level;
        apply_override(i);
        bool rtl = t == C::RLI;
        if (t == C::FSI) rtl = first_strong(original, match, i + 1, match[i] == npos ? n : match[i]) == 1;
        const int level = next_level(rtl);
        if (level <= max_depth && overflow_isolate == 0 && overflow_embedding == 0) {
          ++valid_isolate;
          stack.push_back({static_cast<std::uint8_t>(level), C::ON, true});
        } else ++overflow_isolate;
        break;
      }
      case C::PDI:
        if (overflow_isolate > 0) --overflow_isolate;
        else if (valid_isolate > 0) {
          overflow_embedding = 0;
          while (!stack.back().isolate) stack.pop_back();
          stack.pop_back();
          --valid_isolate;
        }
        levels[i] = stack.back().level;
        apply_override(i);
        break;
      case C::PDF:
        if (overflow_isolate > 0) {
        } else if (overflow_embedding > 0) --overflow_embedding;
        else if (!stack.back().isolate && stack.size() >= 2) stack.pop_back();
        levels[i] = stack.back().level;
        break;
      case C::B: levels[i] = paragraph.level; break;
      case C::BN: levels[i] = stack.back().level; break;
      default:
        levels[i] = stack.back().level;
        apply_override(i);
        break;
    }
  }

  std::vector<std::vector<std::size_t>> runs;
  std::vector<std::size_t> run_of(n, npos);
  for (std::size_t i = 0; i < n; ++i) {
    if (removed(original[i])) continue;
    if (runs.empty() || levels[runs.back().back()] != levels[i]) runs.emplace_back();
    runs.back().push_back(i);
    run_of[i] = runs.size() - 1;
  }
  std::vector<bool> matched_pdi(n, false);
  for (std::size_t i = 0; i < n; ++i)
    if (match[i] != npos) matched_pdi[match[i]] = true;

  const auto level_before = [&](std::size_t index) -> std::uint8_t {
    for (std::size_t k = index; k-- > 0;)
      if (!removed(original[k])) return levels[k];
    return paragraph.level;
  };
  const auto level_after = [&](std::size_t index) -> std::uint8_t {
    for (std::size_t k = index + 1; k < n; ++k)
      if (!removed(original[k])) return levels[k];
    return paragraph.level;
  };

  for (const auto& run : runs) {
    if (matched_pdi[run.front()]) continue;
    Sequence sequence;
    sequence.indices = run;
    while (true) {
      const std::size_t last = sequence.indices.back();
      if (!initiator(original[last]) || match[last] == npos || run_of[match[last]] == npos) break;
      const auto& next = runs[run_of[match[last]]];
      sequence.indices.insert(sequence.indices.end(), next.begin(), next.end());
    }
    sequence.level = levels[sequence.indices.front()];
    const std::uint8_t start = std::max(sequence.level, level_before(sequence.indices.front()));
    const std::size_t last = sequence.indices.back();
    const std::uint8_t end_level = initiator(original[last]) ? paragraph.level : level_after(last);
    const std::uint8_t end = std::max(sequence.level, end_level);
    sequence.sos = start % 2 != 0 ? C::R : C::L;
    sequence.eos = end % 2 != 0 ? C::R : C::L;

    resolve_weak(sequence, original, types);
    resolve_brackets(sequence, text, original, types);
    resolve_neutral(sequence, types);
    for (const std::size_t i : sequence.indices) {
      const C t = types[i];
      if (levels[i] % 2 == 0) {
        if (t == C::R) levels[i] += 1;
        else if (t == C::AN || t == C::EN) levels[i] += 2;
      } else if (t == C::L || t == C::EN || t == C::AN) levels[i] += 1;
    }
  }
  for (std::size_t i = 0; i < n; ++i)
    if (removed(original[i])) levels[i] = i > 0 ? levels[i - 1] : paragraph.level;
  return paragraph;
}

std::vector<std::uint8_t> line_levels(const std::vector<char32_t>& text, const Paragraph& paragraph,
                                      std::size_t begin, std::size_t end) {
  std::vector<std::uint8_t> levels(paragraph.levels.begin() + static_cast<std::ptrdiff_t>(begin),
                                   paragraph.levels.begin() + static_cast<std::ptrdiff_t>(end));
  bool trailing = true;
  for (std::size_t i = end; i-- > begin;) {
    const C t = unicode::bidi_class(text[i]);
    if (t == C::S || t == C::B) {
      levels[i - begin] = paragraph.level;
      trailing = true;
    } else if (trailing && (t == C::WS || initiator(t) || t == C::PDI || removed(t))) {
      levels[i - begin] = paragraph.level;
    } else trailing = false;
  }
  return levels;
}

std::vector<std::size_t> visual_order(const std::vector<std::uint8_t>& levels) {
  std::vector<std::size_t> order(levels.size());
  for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
  if (levels.empty()) return order;
  const std::uint8_t highest = *std::max_element(levels.begin(), levels.end());
  std::uint8_t lowest_odd = 255;
  for (const auto level : levels)
    if (level % 2 != 0) lowest_odd = std::min(lowest_odd, level);
  if (lowest_odd == 255) return order;
  for (int level = highest; level >= lowest_odd; --level) {
    for (std::size_t i = 0; i < levels.size();) {
      if (levels[order[i]] < level) {
        ++i;
        continue;
      }
      std::size_t end = i;
      while (end < levels.size() && levels[order[end]] >= level) ++end;
      std::reverse(order.begin() + static_cast<std::ptrdiff_t>(i), order.begin() + static_cast<std::ptrdiff_t>(end));
      i = end;
    }
  }
  return order;
}

}  // namespace vw::detail::bidi
