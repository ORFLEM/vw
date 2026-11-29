#include "linebreak.hpp"

#include "unicode_data.hpp"

#include <hb.h>

#include <cstddef>
#include <initializer_list>

namespace vw::detail {
namespace {

using L = unicode::LineBreak;
constexpr std::size_t npos = static_cast<std::size_t>(-1);

bool in(L value, std::initializer_list<L> set) {
  for (const L item : set)
    if (item == value) return true;
  return false;
}

hb_unicode_general_category_t category(char32_t c) {
  return hb_unicode_general_category(hb_unicode_funcs_get_default(), c);
}

L resolve(char32_t c) {
  const L value = unicode::line_break(c);
  switch (value) {
    case L::AI: case L::SG: case L::XX: return L::AL;
    case L::SA: {
      const auto gc = category(c);
      return gc == HB_UNICODE_GENERAL_CATEGORY_NON_SPACING_MARK ||
                     gc == HB_UNICODE_GENERAL_CATEGORY_SPACING_MARK ? L::CM : L::AL;
    }
    case L::CJ: return L::NS;
    default: return value;
  }
}

class Breaker {
 public:
  explicit Breaker(const std::vector<char32_t>& text) : text_(text), n_(text.size()) {
    raw_.resize(n_);
    eff_.resize(n_);
    base_.resize(n_);
    letter_.assign(n_, false);
    for (std::size_t i = 0; i < n_; ++i) {
      raw_[i] = resolve(text[i]);
      base_[i] = i;
      eff_[i] = raw_[i];
      if (raw_[i] != L::CM && raw_[i] != L::ZWJ) continue;
      if (i > 0 && !in(eff_[base_[i - 1]], {L::BK, L::CR, L::LF, L::NL, L::SP, L::ZW})) {
        base_[i] = base_[i - 1];
        eff_[i] = eff_[base_[i]];
      } else {
        eff_[i] = L::AL;
        letter_[i] = true;
      }
    }
  }

  std::vector<Break> run() const {
    std::vector<Break> result(n_ + 1, Break::none);
    if (n_ == 0) return result;
    result[n_] = Break::mandatory;
    for (std::size_t i = 1; i < n_; ++i) result[i] = decide(i);
    return result;
  }

 private:
  bool absorbed(std::size_t i) const { return base_[i] != i; }

  std::size_t previous(std::size_t unit) const {
    return unit == 0 ? npos : base_[unit - 1];
  }

  std::size_t next(std::size_t i) const {
    for (std::size_t k = i + 1; k < n_; ++k)
      if (!absorbed(k)) return k;
    return npos;
  }

  std::size_t skip_spaces(std::size_t unit) const {
    while (unit != npos && eff_[unit] == L::SP) unit = previous(unit);
    return unit;
  }

  hb_unicode_general_category_t gc(std::size_t unit) const {
    return letter_[unit] ? HB_UNICODE_GENERAL_CATEGORY_UPPERCASE_LETTER : category(text_[unit]);
  }

  bool east_asian(std::size_t unit) const { return !letter_[unit] && unicode::east_asian(text_[unit]); }

  bool pictographic(std::size_t unit) const {
    return !letter_[unit] && unicode::extended_pictographic(text_[unit]);
  }

  bool initial_quote(std::size_t unit) const {
    return eff_[unit] == L::QU && gc(unit) == HB_UNICODE_GENERAL_CATEGORY_INITIAL_PUNCTUATION;
  }

  bool final_quote(std::size_t unit) const {
    return eff_[unit] == L::QU && gc(unit) == HB_UNICODE_GENERAL_CATEGORY_FINAL_PUNCTUATION;
  }

  bool aksara(std::size_t unit) const {
    return unit != npos && (eff_[unit] == L::AK || eff_[unit] == L::AS || text_[unit] == 0x25CC);
  }

  bool aksara_or_circle(std::size_t unit) const {
    return unit != npos && (eff_[unit] == L::AK || text_[unit] == 0x25CC);
  }

  Break decide(std::size_t i) const {
    const L before_raw = raw_[i - 1];
    const L after_raw = raw_[i];
    if (before_raw == L::BK) return Break::mandatory;
    if (before_raw == L::CR && after_raw == L::LF) return Break::none;
    if (in(before_raw, {L::CR, L::LF, L::NL})) return Break::mandatory;
    if (in(after_raw, {L::BK, L::CR, L::LF, L::NL})) return Break::none;
    if (in(after_raw, {L::SP, L::ZW})) return Break::none;
    {
      std::size_t k = i - 1;
      while (k > 0 && raw_[k] == L::SP) --k;
      if (raw_[k] == L::ZW) return Break::allowed;
    }
    if (before_raw == L::ZWJ) return Break::none;
    if (absorbed(i)) return Break::none;

    const std::size_t b = base_[i - 1];
    const L a = eff_[b];
    const L c = eff_[i];
    const std::size_t p = previous(b);
    const std::size_t after = next(i);
    const L after_next = after == npos ? L::XX : eff_[after];

    if (c == L::WJ || a == L::WJ) return Break::none;
    if (a == L::GL) return Break::none;
    if (c == L::GL && !in(a, {L::SP, L::HY, L::HH})) return Break::none;
    if (in(c, {L::CL, L::CP, L::EX, L::SY})) return Break::none;
    if (const std::size_t s = skip_spaces(b); s != npos && eff_[s] == L::OP) return Break::none;
    if (const std::size_t q = skip_spaces(b); q != npos && initial_quote(q)) {
      const std::size_t before_quote = previous(q);
      if (before_quote == npos ||
          in(eff_[before_quote], {L::BK, L::CR, L::LF, L::NL, L::OP, L::QU, L::GL, L::SP, L::ZW}))
        return Break::none;
    }
    if (final_quote(i) &&
        (after == npos || in(after_next, {L::SP, L::GL, L::WJ, L::CL, L::QU, L::CP, L::EX, L::IS,
                                          L::SY, L::BK, L::CR, L::LF, L::NL, L::ZW})))
      return Break::none;
    if (a == L::SP && c == L::IS && after_next == L::NU && after != npos) return Break::allowed;
    if (c == L::IS) return Break::none;
    if (c == L::NS) {
      if (const std::size_t s = skip_spaces(b); s != npos && in(eff_[s], {L::CL, L::CP})) return Break::none;
    }
    if (c == L::B2) {
      if (const std::size_t s = skip_spaces(b); s != npos && eff_[s] == L::B2) return Break::none;
    }
    if (a == L::SP) return Break::allowed;
    if (c == L::QU && gc(i) != HB_UNICODE_GENERAL_CATEGORY_INITIAL_PUNCTUATION) return Break::none;
    if (a == L::QU && gc(b) != HB_UNICODE_GENERAL_CATEGORY_FINAL_PUNCTUATION) return Break::none;
    if (c == L::QU) {
      if (!east_asian(b)) return Break::none;
      if (after == npos || !east_asian(after)) return Break::none;
    }
    if (a == L::QU) {
      if (!east_asian(i)) return Break::none;
      if (p == npos || !east_asian(p)) return Break::none;
    }
    if (c == L::CB || a == L::CB) return Break::allowed;
    if (in(a, {L::HY, L::HH}) && in(c, {L::AL, L::HL}) &&
        (p == npos || in(eff_[p], {L::BK, L::CR, L::LF, L::NL, L::SP, L::ZW, L::CB, L::GL})))
      return Break::none;
    if (in(c, {L::BA, L::HH, L::HY, L::NS})) return Break::none;
    if (a == L::BB) return Break::none;
    if (in(a, {L::HY, L::HH}) && p != npos && eff_[p] == L::HL && c != L::HL) return Break::none;
    if (a == L::SY && c == L::HL) return Break::none;
    if (c == L::IN) return Break::none;
    if (in(a, {L::AL, L::HL}) && c == L::NU) return Break::none;
    if (a == L::NU && in(c, {L::AL, L::HL})) return Break::none;
    if (a == L::PR && in(c, {L::ID, L::EB, L::EM})) return Break::none;
    if (in(a, {L::ID, L::EB, L::EM}) && c == L::PO) return Break::none;
    if (in(a, {L::PR, L::PO}) && in(c, {L::AL, L::HL})) return Break::none;
    if (in(a, {L::AL, L::HL}) && in(c, {L::PR, L::PO})) return Break::none;

    if (in(c, {L::PO, L::PR})) {
      std::size_t k = b;
      if (in(eff_[k], {L::CL, L::CP})) k = previous(k);
      while (k != npos && in(eff_[k], {L::SY, L::IS})) k = previous(k);
      if (k != npos && eff_[k] == L::NU) return Break::none;
    }
    if (in(a, {L::PO, L::PR}) && c == L::OP && after != npos) {
      if (after_next == L::NU) return Break::none;
      const std::size_t after2 = next(after);
      if (after_next == L::IS && after2 != npos && eff_[after2] == L::NU) return Break::none;
    }
    if (in(a, {L::PO, L::PR, L::HY, L::IS}) && c == L::NU) return Break::none;
    if (c == L::NU) {
      std::size_t k = b;
      while (k != npos && in(eff_[k], {L::SY, L::IS})) k = previous(k);
      if (k != npos && eff_[k] == L::NU) return Break::none;
    }

    if (a == L::JL && in(c, {L::JL, L::JV, L::H2, L::H3})) return Break::none;
    if (in(a, {L::JV, L::H2}) && in(c, {L::JV, L::JT})) return Break::none;
    if (in(a, {L::JT, L::H3}) && c == L::JT) return Break::none;
    if (in(a, {L::JL, L::JV, L::JT, L::H2, L::H3}) && c == L::PO) return Break::none;
    if (a == L::PR && in(c, {L::JL, L::JV, L::JT, L::H2, L::H3})) return Break::none;

    if (in(a, {L::AL, L::HL}) && in(c, {L::AL, L::HL})) return Break::none;

    if (a == L::AP && aksara(i)) return Break::none;
    if (aksara(b) && in(c, {L::VF, L::VI})) return Break::none;
    if (a == L::VI && aksara(p) && aksara_or_circle(i)) return Break::none;
    if (aksara(b) && aksara(i) && after != npos && after_next == L::VF) return Break::none;

    if (a == L::IS && in(c, {L::AL, L::HL})) return Break::none;
    if (in(a, {L::AL, L::HL, L::NU}) && c == L::OP && !east_asian(i)) return Break::none;
    if (a == L::CP && !east_asian(b) && in(c, {L::AL, L::HL, L::NU})) return Break::none;
    if (a == L::RI && c == L::RI) {
      std::size_t count = 0;
      for (std::size_t k = b; k != npos && eff_[k] == L::RI; k = previous(k)) ++count;
      return count % 2 != 0 ? Break::none : Break::allowed;
    }
    if (c == L::EM) {
      if (a == L::EB) return Break::none;
      if (pictographic(b) && gc(b) == HB_UNICODE_GENERAL_CATEGORY_UNASSIGNED) return Break::none;
    }
    return Break::allowed;
  }

  const std::vector<char32_t>& text_;
  std::size_t n_;
  std::vector<L> raw_;
  std::vector<L> eff_;
  std::vector<std::size_t> base_;
  std::vector<bool> letter_;
};

}  // namespace

std::vector<Break> line_breaks(const std::vector<char32_t>& text) {
  return Breaker(text).run();
}

}  // namespace vw::detail
