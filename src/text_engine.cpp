#include "text_engine.hpp"

#include "linebreak.hpp"
#include "unicode_data.hpp"

#include <cairo.h>
#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H
#include FT_OUTLINE_H
#include <hb-ot.h>
#include <hb.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <numbers>
#include <stdexcept>
#include <unordered_map>

namespace vw::detail {
namespace {

constexpr int hard_max_lines = 500;
constexpr std::size_t npos = std::string::npos;

char32_t decode(std::string_view text, std::size_t& index) {
  const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
  const unsigned char first = bytes[index];
  const auto continuation = [&](std::size_t at) {
    return at < text.size() && (bytes[at] & 0xC0U) == 0x80U;
  };
  if (first < 0x80U) {
    ++index;
    return first;
  }
  if ((first & 0xE0U) == 0xC0U && continuation(index + 1)) {
    const char32_t value = (first & 0x1FU) << 6U | (bytes[index + 1] & 0x3FU);
    index += 2;
    return value;
  }
  if ((first & 0xF0U) == 0xE0U && continuation(index + 1) && continuation(index + 2)) {
    const char32_t value = (first & 0x0FU) << 12U | (bytes[index + 1] & 0x3FU) << 6U |
                           (bytes[index + 2] & 0x3FU);
    index += 3;
    return value;
  }
  if ((first & 0xF8U) == 0xF0U && continuation(index + 1) && continuation(index + 2) &&
      continuation(index + 3)) {
    const char32_t value = (first & 0x07U) << 18U | (bytes[index + 1] & 0x3FU) << 12U |
                           (bytes[index + 2] & 0x3FU) << 6U | (bytes[index + 3] & 0x3FU);
    index += 4;
    return value;
  }
  ++index;
  return 0xFFFD;
}

struct Codepoint {
  std::size_t offset = 0;
  char32_t value = 0;
};

std::vector<Codepoint> codepoints(std::string_view text) {
  std::vector<Codepoint> result;
  result.reserve(text.size());
  for (std::size_t index = 0; index < text.size();) {
    const std::size_t offset = index;
    result.push_back({offset, decode(text, index)});
  }
  return result;
}

std::vector<char32_t> values_of(const std::vector<Codepoint>& points) {
  std::vector<char32_t> values(points.size());
  for (std::size_t i = 0; i < points.size(); ++i) values[i] = points[i].value;
  return values;
}

bool is_space(char32_t c) {
  return c == ' ' || c == '\t' || c == 0x3000 || c == 0x200B || c == 0xA0 ||
         (c >= 0x2000 && c <= 0x200A);
}

bool is_hard_break(char32_t c) {
  return c == 0x0B || c == 0x0C || c == 0x85 || c == 0x2028 || c == 0x2029 || c == '\n' || c == '\r';
}

bool is_mark(char32_t c) {
  const auto category = hb_unicode_general_category(hb_unicode_funcs_get_default(), c);
  return category == HB_UNICODE_GENERAL_CATEGORY_NON_SPACING_MARK ||
         category == HB_UNICODE_GENERAL_CATEGORY_SPACING_MARK ||
         category == HB_UNICODE_GENERAL_CATEGORY_ENCLOSING_MARK;
}

bool extends(char32_t c) {
  return c == 0x200D || (c >= 0xFE00 && c <= 0xFE0F) || (c >= 0xE0100 && c <= 0xE01EF) ||
         (c >= 0x1F3FB && c <= 0x1F3FF) || (c >= 0xE0020 && c <= 0xE007F) || c == 0x20E3 ||
         is_mark(c);
}

bool emoji_presentation(char32_t c) {
  return (c >= 0x1F300 && c <= 0x1FAFF) || (c >= 0x1F000 && c <= 0x1F2FF);
}

bool cluster_boundary(const std::vector<char32_t>& values, std::size_t i) {
  return i == 0 || i >= values.size() || !(extends(values[i]) || values[i - 1] == 0x200D);
}

struct FontInstance {
  FT_Face face = nullptr;
  hb_font_t* font = nullptr;
  bool scalable = true;
  bool embolden = false;
  bool transformed = false;
  FT_Matrix matrix{0x10000, 0, 0, 0x10000};

  FontInstance() = default;
  FontInstance(const FontInstance&) = delete;
  FontInstance& operator=(const FontInstance&) = delete;
  ~FontInstance() {
    if (font != nullptr) hb_font_destroy(font);
    if (face != nullptr) FT_Done_Face(face);
  }

  void set_size(float size) const {
    const int scale = static_cast<int>(std::lround(size * 64.0F));
    hb_font_set_scale(font, scale, scale);
  }

  struct Metrics {
    float ascent = 0.0F;
    float descent = 0.0F;
    float clip_ascent = 0.0F;
    float clip_descent = 0.0F;
  };

  Metrics metrics(float size) const {
    set_size(size);
    hb_position_t ascent = 0, descent = 0, clip_ascent = 0, clip_descent = 0;
    hb_ot_metrics_get_position_with_fallback(font, HB_OT_METRICS_TAG_HORIZONTAL_ASCENDER, &ascent);
    hb_ot_metrics_get_position_with_fallback(font, HB_OT_METRICS_TAG_HORIZONTAL_DESCENDER, &descent);
    hb_ot_metrics_get_position_with_fallback(
        font, HB_OT_METRICS_TAG_HORIZONTAL_CLIPPING_ASCENT, &clip_ascent);
    hb_ot_metrics_get_position_with_fallback(
        font, HB_OT_METRICS_TAG_HORIZONTAL_CLIPPING_DESCENT, &clip_descent);
    return {static_cast<float>(ascent) / 64.0F, std::abs(static_cast<float>(descent)) / 64.0F,
            static_cast<float>(clip_ascent) / 64.0F,
            std::abs(static_cast<float>(clip_descent)) / 64.0F};
  }

  float select_size(float size) const {
    if (scalable) {
      FT_Set_Char_Size(face, 0, static_cast<FT_F26Dot6>(std::lround(size * 64.0F)), 72, 72);
      return 1.0F;
    }
    if (face->num_fixed_sizes <= 0) return 1.0F;
    int best = 0;
    for (int i = 1; i < face->num_fixed_sizes; ++i) {
      const float current = static_cast<float>(face->available_sizes[best].y_ppem) / 64.0F;
      const float candidate = static_cast<float>(face->available_sizes[i].y_ppem) / 64.0F;
      const bool current_fits = current >= size;
      const bool candidate_fits = candidate >= size;
      if ((candidate_fits && (!current_fits || candidate < current)) ||
          (!candidate_fits && !current_fits && candidate > current))
        best = i;
    }
    FT_Select_Size(face, best);
    const float ppem = static_cast<float>(face->available_sizes[best].y_ppem) / 64.0F;
    return ppem > 0.0F ? size / ppem : 1.0F;
  }
};

struct Candidate {
  FcPattern* pattern = nullptr;
  FcCharSet* charset = nullptr;
  bool color = false;
  std::uint32_t instance = UINT32_MAX;
  bool failed = false;
};

struct FontList {
  std::vector<Candidate> candidates;
  FontList() = default;
  FontList(const FontList&) = delete;
  FontList& operator=(const FontList&) = delete;
  ~FontList() {
    for (auto& candidate : candidates) FcPatternDestroy(candidate.pattern);
  }
};

void apply_variations(FT_Library library, FT_Face face, const std::vector<hb_variation_t>& variations) {
  if (variations.empty() || !FT_HAS_MULTIPLE_MASTERS(face)) return;
  FT_MM_Var* master = nullptr;
  if (FT_Get_MM_Var(face, &master) != 0) return;
  std::vector<FT_Fixed> coordinates(master->num_axis);
  if (FT_Get_Var_Design_Coordinates(face, master->num_axis, coordinates.data()) != 0) {
    for (FT_UInt axis = 0; axis < master->num_axis; ++axis)
      coordinates[axis] = master->axis[axis].def;
  }
  for (const auto& variation : variations) {
    for (FT_UInt axis = 0; axis < master->num_axis; ++axis) {
      if (master->axis[axis].tag != variation.tag) continue;
      const FT_Fixed value = static_cast<FT_Fixed>(std::lround(variation.value * 65536.0F));
      coordinates[axis] = std::clamp(value, master->axis[axis].minimum, master->axis[axis].maximum);
    }
  }
  FT_Set_Var_Design_Coordinates(face, master->num_axis, coordinates.data());
  FT_Done_MM_Var(library, master);
}

struct GlyphImage {
  int left = 0;
  int top = 0;
  int width = 0;
  int height = 0;
  bool color = false;
  std::vector<std::uint8_t> data;
};

struct Rgba {
  double r = 0, g = 0, b = 0, a = 0;
};

struct PaintContext {
  cairo_t* cr = nullptr;
  Rgba foreground;
};

Rgba to_rgba(hb_color_t color) {
  return {hb_color_get_red(color) / 255.0, hb_color_get_green(color) / 255.0,
          hb_color_get_blue(color) / 255.0, hb_color_get_alpha(color) / 255.0};
}

struct Stop {
  double offset = 0;
  Rgba color;
};

std::vector<Stop> color_stops(hb_color_line_t* line, const PaintContext& context) {
  unsigned count = hb_color_line_get_color_stops(line, 0, nullptr, nullptr);
  std::vector<hb_color_stop_t> raw(count);
  hb_color_line_get_color_stops(line, 0, &count, raw.data());
  std::vector<Stop> stops;
  stops.reserve(count);
  for (unsigned i = 0; i < count; ++i) {
    Rgba color = to_rgba(raw[i].color);
    if (raw[i].is_foreground) {
      const double alpha = color.a;
      color = context.foreground;
      color.a *= alpha;
    }
    stops.push_back({raw[i].offset, color});
  }
  std::stable_sort(stops.begin(), stops.end(), [](const Stop& a, const Stop& b) { return a.offset < b.offset; });
  return stops;
}

cairo_extend_t extend_of(hb_color_line_t* line) {
  switch (hb_color_line_get_extend(line)) {
    case HB_PAINT_EXTEND_REPEAT: return CAIRO_EXTEND_REPEAT;
    case HB_PAINT_EXTEND_REFLECT: return CAIRO_EXTEND_REFLECT;
    default: return CAIRO_EXTEND_PAD;
  }
}

void add_stops(cairo_pattern_t* pattern, const std::vector<Stop>& stops, double low, double high) {
  const double span = high - low;
  for (const auto& stop : stops)
    cairo_pattern_add_color_stop_rgba(pattern, span > 0 ? (stop.offset - low) / span : 0.0, stop.color.r,
                                      stop.color.g, stop.color.b, stop.color.a);
}

void paint_pattern(cairo_t* cr, cairo_pattern_t* pattern, cairo_extend_t extend) {
  cairo_pattern_set_extend(pattern, extend);
  cairo_set_source(cr, pattern);
  cairo_paint(cr);
  cairo_pattern_destroy(pattern);
}

Rgba stop_color(const std::vector<Stop>& stops, double t) {
  if (t <= stops.front().offset) return stops.front().color;
  if (t >= stops.back().offset) return stops.back().color;
  for (std::size_t i = 1; i < stops.size(); ++i) {
    if (t > stops[i].offset) continue;
    const double span = stops[i].offset - stops[i - 1].offset;
    const double f = span > 0 ? (t - stops[i - 1].offset) / span : 1.0;
    const Rgba& a = stops[i - 1].color;
    const Rgba& b = stops[i].color;
    return {a.r + (b.r - a.r) * f, a.g + (b.g - a.g) * f, a.b + (b.b - a.b) * f, a.a + (b.a - a.a) * f};
  }
  return stops.back().color;
}

cairo_operator_t operator_of(hb_paint_composite_mode_t mode) {
  switch (mode) {
    case HB_PAINT_COMPOSITE_MODE_CLEAR: return CAIRO_OPERATOR_CLEAR;
    case HB_PAINT_COMPOSITE_MODE_SRC: return CAIRO_OPERATOR_SOURCE;
    case HB_PAINT_COMPOSITE_MODE_DEST: return CAIRO_OPERATOR_DEST;
    case HB_PAINT_COMPOSITE_MODE_SRC_OVER: return CAIRO_OPERATOR_OVER;
    case HB_PAINT_COMPOSITE_MODE_DEST_OVER: return CAIRO_OPERATOR_DEST_OVER;
    case HB_PAINT_COMPOSITE_MODE_SRC_IN: return CAIRO_OPERATOR_IN;
    case HB_PAINT_COMPOSITE_MODE_DEST_IN: return CAIRO_OPERATOR_DEST_IN;
    case HB_PAINT_COMPOSITE_MODE_SRC_OUT: return CAIRO_OPERATOR_OUT;
    case HB_PAINT_COMPOSITE_MODE_DEST_OUT: return CAIRO_OPERATOR_DEST_OUT;
    case HB_PAINT_COMPOSITE_MODE_SRC_ATOP: return CAIRO_OPERATOR_ATOP;
    case HB_PAINT_COMPOSITE_MODE_DEST_ATOP: return CAIRO_OPERATOR_DEST_ATOP;
    case HB_PAINT_COMPOSITE_MODE_XOR: return CAIRO_OPERATOR_XOR;
    case HB_PAINT_COMPOSITE_MODE_PLUS: return CAIRO_OPERATOR_ADD;
    case HB_PAINT_COMPOSITE_MODE_SCREEN: return CAIRO_OPERATOR_SCREEN;
    case HB_PAINT_COMPOSITE_MODE_OVERLAY: return CAIRO_OPERATOR_OVERLAY;
    case HB_PAINT_COMPOSITE_MODE_DARKEN: return CAIRO_OPERATOR_DARKEN;
    case HB_PAINT_COMPOSITE_MODE_LIGHTEN: return CAIRO_OPERATOR_LIGHTEN;
    case HB_PAINT_COMPOSITE_MODE_COLOR_DODGE: return CAIRO_OPERATOR_COLOR_DODGE;
    case HB_PAINT_COMPOSITE_MODE_COLOR_BURN: return CAIRO_OPERATOR_COLOR_BURN;
    case HB_PAINT_COMPOSITE_MODE_HARD_LIGHT: return CAIRO_OPERATOR_HARD_LIGHT;
    case HB_PAINT_COMPOSITE_MODE_SOFT_LIGHT: return CAIRO_OPERATOR_SOFT_LIGHT;
    case HB_PAINT_COMPOSITE_MODE_DIFFERENCE: return CAIRO_OPERATOR_DIFFERENCE;
    case HB_PAINT_COMPOSITE_MODE_EXCLUSION: return CAIRO_OPERATOR_EXCLUSION;
    case HB_PAINT_COMPOSITE_MODE_MULTIPLY: return CAIRO_OPERATOR_MULTIPLY;
    case HB_PAINT_COMPOSITE_MODE_HSL_HUE: return CAIRO_OPERATOR_HSL_HUE;
    case HB_PAINT_COMPOSITE_MODE_HSL_SATURATION: return CAIRO_OPERATOR_HSL_SATURATION;
    case HB_PAINT_COMPOSITE_MODE_HSL_COLOR: return CAIRO_OPERATOR_HSL_COLOR;
    case HB_PAINT_COMPOSITE_MODE_HSL_LUMINOSITY: return CAIRO_OPERATOR_HSL_LUMINOSITY;
    default: return CAIRO_OPERATOR_OVER;
  }
}

hb_draw_funcs_t* cairo_draw_funcs() {
  static hb_draw_funcs_t* funcs = [] {
    hb_draw_funcs_t* f = hb_draw_funcs_create();
    hb_draw_funcs_set_move_to_func(
        f, [](hb_draw_funcs_t*, void* data, hb_draw_state_t*, float x, float y, void*) {
          cairo_move_to(static_cast<cairo_t*>(data), x, y);
        }, nullptr, nullptr);
    hb_draw_funcs_set_line_to_func(
        f, [](hb_draw_funcs_t*, void* data, hb_draw_state_t*, float x, float y, void*) {
          cairo_line_to(static_cast<cairo_t*>(data), x, y);
        }, nullptr, nullptr);
    hb_draw_funcs_set_quadratic_to_func(
        f, [](hb_draw_funcs_t*, void* data, hb_draw_state_t* st, float cx, float cy, float x, float y, void*) {
          const double x0 = st->current_x, y0 = st->current_y;
          cairo_curve_to(static_cast<cairo_t*>(data), x0 + 2.0 / 3.0 * (cx - x0), y0 + 2.0 / 3.0 * (cy - y0),
                         x + 2.0 / 3.0 * (cx - x), y + 2.0 / 3.0 * (cy - y), x, y);
        }, nullptr, nullptr);
    hb_draw_funcs_set_cubic_to_func(
        f, [](hb_draw_funcs_t*, void* data, hb_draw_state_t*, float c1x, float c1y, float c2x, float c2y,
              float x, float y, void*) {
          cairo_curve_to(static_cast<cairo_t*>(data), c1x, c1y, c2x, c2y, x, y);
        }, nullptr, nullptr);
    hb_draw_funcs_set_close_path_func(
        f, [](hb_draw_funcs_t*, void* data, hb_draw_state_t*, void*) {
          cairo_close_path(static_cast<cairo_t*>(data));
        }, nullptr, nullptr);
    hb_draw_funcs_make_immutable(f);
    return f;
  }();
  return funcs;
}

void sweep(PaintContext& context, hb_color_line_t* line, double cx, double cy, double start, double end) {
  cairo_t* cr = context.cr;
  auto stops = color_stops(line, context);
  if (stops.empty()) return;
  const cairo_extend_t extend = extend_of(line);
  const double low = stops.front().offset;
  const double high = stops.back().offset;
  const double a0 = start + low * (end - start);
  const double a1 = start + high * (end - start);
  for (auto& stop : stops) stop.offset = high > low ? (stop.offset - low) / (high - low) : 0.0;
  const auto color_at = [&](double angle) {
    if (a1 == a0) return angle < a0 ? stops.front().color : stops.back().color;
    double t = (angle - a0) / (a1 - a0);
    if (extend == CAIRO_EXTEND_REPEAT) t -= std::floor(t);
    else if (extend == CAIRO_EXTEND_REFLECT) {
      t = std::fmod(std::abs(t), 2.0);
      if (t > 1.0) t = 2.0 - t;
    }
    return stop_color(stops, std::clamp(t, 0.0, 1.0));
  };
  double x1 = 0, y1 = 0, x2 = 0, y2 = 0;
  cairo_clip_extents(cr, &x1, &y1, &x2, &y2);
  double radius = 1.0;
  for (const double x : {x1, x2})
    for (const double y : {y1, y2}) radius = std::max(radius, std::hypot(x - cx, y - cy));
  radius *= 1.5;
  std::vector<double> angles;
  constexpr int steps = 128;
  for (int i = 0; i <= steps; ++i) angles.push_back(2.0 * std::numbers::pi * i / steps);
  for (const auto& stop : stops) {
    const double angle = a0 + stop.offset * (a1 - a0);
    if (angle > 0 && angle < 2.0 * std::numbers::pi) angles.push_back(angle);
  }
  std::sort(angles.begin(), angles.end());
  cairo_pattern_t* mesh = cairo_pattern_create_mesh();
  for (std::size_t i = 0; i + 1 < angles.size(); ++i) {
    const double a = angles[i], b = angles[i + 1];
    if (b - a < 1e-9) continue;
    const double k = 4.0 / 3.0 * std::tan((b - a) / 4.0) * radius;
    const double px = cx + radius * std::cos(a), py = cy + radius * std::sin(a);
    const double qx = cx + radius * std::cos(b), qy = cy + radius * std::sin(b);
    const Rgba ca = color_at(a), cb = color_at(b);
    cairo_mesh_pattern_begin_patch(mesh);
    cairo_mesh_pattern_move_to(mesh, cx, cy);
    cairo_mesh_pattern_line_to(mesh, px, py);
    cairo_mesh_pattern_curve_to(mesh, px - k * std::sin(a), py + k * std::cos(a), qx + k * std::sin(b),
                                qy - k * std::cos(b), qx, qy);
    cairo_mesh_pattern_line_to(mesh, cx, cy);
    cairo_mesh_pattern_set_corner_color_rgba(mesh, 0, ca.r, ca.g, ca.b, ca.a);
    cairo_mesh_pattern_set_corner_color_rgba(mesh, 1, ca.r, ca.g, ca.b, ca.a);
    cairo_mesh_pattern_set_corner_color_rgba(mesh, 2, cb.r, cb.g, cb.b, cb.a);
    cairo_mesh_pattern_set_corner_color_rgba(mesh, 3, cb.r, cb.g, cb.b, cb.a);
    cairo_mesh_pattern_end_patch(mesh);
  }
  cairo_set_source(cr, mesh);
  cairo_paint(cr);
  cairo_pattern_destroy(mesh);
}

hb_paint_funcs_t* cairo_paint_funcs() {
  static hb_paint_funcs_t* funcs = [] {
    hb_paint_funcs_t* f = hb_paint_funcs_create();
    hb_paint_funcs_set_push_transform_func(
        f, [](hb_paint_funcs_t*, void* data, float xx, float yx, float xy, float yy, float dx, float dy, void*) {
          cairo_t* c = static_cast<PaintContext*>(data)->cr;
          cairo_save(c);
          const cairo_matrix_t m{xx, yx, xy, yy, dx, dy};
          cairo_transform(c, &m);
        }, nullptr, nullptr);
    hb_paint_funcs_set_pop_transform_func(
        f, [](hb_paint_funcs_t*, void* data, void*) { cairo_restore(static_cast<PaintContext*>(data)->cr); },
        nullptr, nullptr);
    hb_paint_funcs_set_push_clip_glyph_func(
        f, [](hb_paint_funcs_t*, void* data, hb_codepoint_t glyph, hb_font_t* font, void*) {
          cairo_t* c = static_cast<PaintContext*>(data)->cr;
          cairo_save(c);
          cairo_new_path(c);
          hb_font_draw_glyph(font, glyph, cairo_draw_funcs(), c);
          cairo_close_path(c);
          cairo_clip(c);
        }, nullptr, nullptr);
    hb_paint_funcs_set_push_clip_rectangle_func(
        f, [](hb_paint_funcs_t*, void* data, float x0, float y0, float x1, float y1, void*) {
          cairo_t* c = static_cast<PaintContext*>(data)->cr;
          cairo_save(c);
          cairo_rectangle(c, x0, y0, x1 - x0, y1 - y0);
          cairo_clip(c);
        }, nullptr, nullptr);
    hb_paint_funcs_set_pop_clip_func(
        f, [](hb_paint_funcs_t*, void* data, void*) { cairo_restore(static_cast<PaintContext*>(data)->cr); },
        nullptr, nullptr);
    hb_paint_funcs_set_color_func(
        f, [](hb_paint_funcs_t*, void* data, hb_bool_t foreground, hb_color_t color, void*) {
          auto* context = static_cast<PaintContext*>(data);
          Rgba rgba = to_rgba(color);
          if (foreground) {
            const double alpha = rgba.a;
            rgba = context->foreground;
            rgba.a *= alpha;
          }
          cairo_set_source_rgba(context->cr, rgba.r, rgba.g, rgba.b, rgba.a);
          cairo_paint(context->cr);
        }, nullptr, nullptr);
    hb_paint_funcs_set_image_func(
        f, [](hb_paint_funcs_t*, void*, hb_blob_t*, unsigned, unsigned, hb_tag_t, float, hb_glyph_extents_t*,
              void*) -> hb_bool_t { return false; }, nullptr, nullptr);
    hb_paint_funcs_set_linear_gradient_func(
        f, [](hb_paint_funcs_t*, void* data, hb_color_line_t* line, float x0, float y0, float x1, float y1,
              float x2, float y2, void*) {
          auto* context = static_cast<PaintContext*>(data);
          const auto stops = color_stops(line, *context);
          if (stops.empty()) return;
          const double qx = x2 - x0, qy = y2 - y0;
          const double s = qx * qx + qy * qy;
          double ex = x1, ey = y1;
          if (s > 1e-9) {
            const double k = ((x1 - x0) * qx + (y1 - y0) * qy) / s;
            ex = x1 - k * qx;
            ey = y1 - k * qy;
          }
          const double low = stops.front().offset, high = stops.back().offset;
          cairo_pattern_t* pattern = cairo_pattern_create_linear(
              x0 + low * (ex - x0), y0 + low * (ey - y0), x0 + high * (ex - x0), y0 + high * (ey - y0));
          add_stops(pattern, stops, low, high);
          paint_pattern(context->cr, pattern, extend_of(line));
        }, nullptr, nullptr);
    hb_paint_funcs_set_radial_gradient_func(
        f, [](hb_paint_funcs_t*, void* data, hb_color_line_t* line, float x0, float y0, float r0, float x1,
              float y1, float r1, void*) {
          auto* context = static_cast<PaintContext*>(data);
          const auto stops = color_stops(line, *context);
          if (stops.empty()) return;
          const double low = stops.front().offset, high = stops.back().offset;
          const auto lerp = [](double a, double b, double t) { return a + (b - a) * t; };
          cairo_pattern_t* pattern = cairo_pattern_create_radial(
              lerp(x0, x1, low), lerp(y0, y1, low), std::max(0.0, lerp(r0, r1, low)), lerp(x0, x1, high),
              lerp(y0, y1, high), std::max(0.0, lerp(r0, r1, high)));
          add_stops(pattern, stops, low, high);
          paint_pattern(context->cr, pattern, extend_of(line));
        }, nullptr, nullptr);
    hb_paint_funcs_set_sweep_gradient_func(
        f, [](hb_paint_funcs_t*, void* data, hb_color_line_t* line, float cx, float cy, float start, float end,
              void*) { sweep(*static_cast<PaintContext*>(data), line, cx, cy, start, end); },
        nullptr, nullptr);
    hb_paint_funcs_set_push_group_func(
        f, [](hb_paint_funcs_t*, void* data, void*) { cairo_push_group(static_cast<PaintContext*>(data)->cr); },
        nullptr, nullptr);
    hb_paint_funcs_set_pop_group_func(
        f, [](hb_paint_funcs_t*, void* data, hb_paint_composite_mode_t mode, void*) {
          cairo_t* c = static_cast<PaintContext*>(data)->cr;
          cairo_pop_group_to_source(c);
          cairo_save(c);
          cairo_set_operator(c, operator_of(mode));
          cairo_paint(c);
          cairo_restore(c);
        }, nullptr, nullptr);
    hb_paint_funcs_set_custom_palette_color_func(
        f, [](hb_paint_funcs_t*, void*, unsigned, hb_color_t*, void*) -> hb_bool_t { return false; },
        nullptr, nullptr);
    hb_paint_funcs_make_immutable(f);
    return f;
  }();
  return funcs;
}

struct ShapedRun {
  std::vector<ShapedGlyph> glyphs;
  std::uint32_t instance = 0;
  std::uint8_t level = 0;
  float width = 0.0F;
};

class Engine {
 public:
  Engine() {
    if (!FcInit()) throw std::runtime_error("fontconfig initialization failed");
    if (FT_Init_FreeType(&library_) != 0) throw std::runtime_error("FreeType initialization failed");
    buffer_ = hb_buffer_create();
  }
  ~Engine() {
    lists_.clear();
    instances_.clear();
    hb_buffer_destroy(buffer_);
    FT_Done_FreeType(library_);
  }
  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;

  std::mutex mutex;

  TextLayout layout(std::string_view text, const FontSpec& spec, const LayoutOptions& options) {
    requested_weight_ = spec.weight;
    FontList& fonts = font_list(spec);
    const float size = std::max(1.0F, spec.size);
    TextLayout result;
    result.size = size;

    std::size_t begin = 0;
    for (std::size_t index = 0; index <= text.size();) {
      if (index == text.size()) {
        layout_paragraph(result, text.substr(begin), begin, fonts, size, options);
        break;
      }
      const std::size_t start = index;
      const char32_t c = decode(text, index);
      if (unicode::bidi_class(c) != unicode::BidiClass::B) continue;
      layout_paragraph(result, text.substr(begin, start - begin), begin, fonts, size, options);
      if (static_cast<int>(result.lines.size()) >= hard_max_lines) break;
      if (c == '\r' && index < text.size() && text[index] == '\n') ++index;
      begin = index;
    }

    float top = 0.0F;
    for (auto& line : result.lines) {
      line.baseline = top + line.ascent;
      top += line.ascent + line.descent;
      result.width = std::max(result.width, line.width);
    }
    result.height = top;
    for (auto& line : result.lines) {
      const float room = result.width - line.width;
      if (options.align == TextAlign::center) line.x = room / 2.0F;
      else line.x = (options.align == TextAlign::end) != line.rtl ? room : 0.0F;
    }
    if (result.lines.size() == 1) clipping(result, fonts, size);
    return result;
  }

  TextRaster rasterize(const TextLayout& layout, bool alpha_mask, const std::array<float, 4>& color,
                       int quarter_x, int quarter_y, bool padded) {
    struct Placed {
      int x = 0;
      int y = 0;
      GlyphImage image;
    };
    const auto place = [&](float shift_x, float shift_y) {
      std::vector<Placed> placed;
      for (const auto& line : layout.lines) {
        const float line_left = std::floor(line.x);
        const float baseline = std::floor(line.baseline);
        for (const auto& glyph : line.glyphs) {
          const float pen_x = line_left + glyph.x + shift_x;
          const float pen_y = baseline + glyph.y + shift_y;
          const float whole_x = std::floor(pen_x);
          const float whole_y = std::floor(pen_y);
          const int phase_x = static_cast<int>(std::lround((pen_x - whole_x) * 4.0F)) * 16;
          const int phase_y = static_cast<int>(std::lround((pen_y - whole_y) * 4.0F)) * 16;
          GlyphImage image = render(glyph.font, glyph.index, layout.size, phase_x, phase_y, !alpha_mask, color);
          if (image.width == 0 || image.height == 0) continue;
          placed.push_back({static_cast<int>(whole_x) + image.left,
                            static_cast<int>(whole_y) - image.top, std::move(image)});
        }
      }
      return placed;
    };

    std::vector<Placed> unshifted = place(0.0F, 0.0F);
    const int logical_width = static_cast<int>(std::ceil(layout.width));
    const int logical_height = static_cast<int>(std::ceil(layout.height));
    int ink_left = 0, ink_top = 0, ink_right = logical_width, ink_bottom = logical_height;
    for (const auto& glyph : unshifted) {
      ink_left = std::min(ink_left, glyph.x);
      ink_top = std::min(ink_top, glyph.y);
      ink_right = std::max(ink_right, glyph.x + glyph.image.width);
      ink_bottom = std::max(ink_bottom, glyph.y + glyph.image.height);
    }
    TextRaster raster;
    raster.alpha_mask = alpha_mask;
    raster.extra_left = -ink_left;
    raster.extra_top = -ink_top;
    const int pad = padded ? 1 : 0;
    raster.width = std::max(1, ink_right - ink_left) + pad;
    raster.height = std::max(1, ink_bottom - ink_top) + pad;
    const std::size_t channels = alpha_mask ? 1U : 4U;
    raster.data.assign(static_cast<std::size_t>(raster.width) * raster.height * channels, 0);

    std::vector<Placed> shifted;
    const std::vector<Placed>* drawn = &unshifted;
    if (quarter_x != 0 || quarter_y != 0) {
      shifted = place(static_cast<float>(quarter_x) * 0.25F, static_cast<float>(quarter_y) * 0.25F);
      drawn = &shifted;
    }
    const float red = std::clamp(color[0], 0.0F, 1.0F);
    const float green = std::clamp(color[1], 0.0F, 1.0F);
    const float blue = std::clamp(color[2], 0.0F, 1.0F);
    for (const auto& glyph : *drawn) {
      const GlyphImage& image = glyph.image;
      for (int row = 0; row < image.height; ++row) {
        const int y = glyph.y + row + raster.extra_top;
        if (y < 0 || y >= raster.height) continue;
        for (int column = 0; column < image.width; ++column) {
          const int x = glyph.x + column + raster.extra_left;
          if (x < 0 || x >= raster.width) continue;
          const std::size_t source = static_cast<std::size_t>(row) * image.width + column;
          std::uint8_t* target = raster.data.data() +
              (static_cast<std::size_t>(y) * raster.width + x) * channels;
          float r = 0, g = 0, b = 0, a = 0;
          if (image.color) {
            const std::uint8_t* pixel = image.data.data() + source * 4;
            b = pixel[0] / 255.0F;
            g = pixel[1] / 255.0F;
            r = pixel[2] / 255.0F;
            a = pixel[3] / 255.0F;
          } else {
            a = image.data[source] / 255.0F;
            r = red * a;
            g = green * a;
            b = blue * a;
          }
          if (a <= 0.0F) continue;
          const auto over = [&](std::uint8_t& out, float in) {
            out = static_cast<std::uint8_t>(std::lround(
                std::clamp(in * 255.0F + out * (1.0F - a), 0.0F, 255.0F)));
          };
          if (alpha_mask) over(target[0], a);
          else {
            over(target[0], r);
            over(target[1], g);
            over(target[2], b);
            over(target[3], a);
          }
        }
      }
    }
    return raster;
  }

  void outline(const TextLayout& layout, double x, double y, OutlineSink& sink) {
    struct Context {
      OutlineSink* sink;
      double x, y;
      double last_x = 0, last_y = 0;
      bool open = false;
    };
    static const FT_Outline_Funcs functions = {
        [](const FT_Vector* to, void* user) -> int {
          auto* c = static_cast<Context*>(user);
          if (c->open) c->sink->close();
          c->last_x = c->x + to->x / 64.0;
          c->last_y = c->y - to->y / 64.0;
          c->sink->move_to(c->last_x, c->last_y);
          c->open = true;
          return 0;
        },
        [](const FT_Vector* to, void* user) -> int {
          auto* c = static_cast<Context*>(user);
          c->last_x = c->x + to->x / 64.0;
          c->last_y = c->y - to->y / 64.0;
          c->sink->line_to(c->last_x, c->last_y);
          return 0;
        },
        [](const FT_Vector* control, const FT_Vector* to, void* user) -> int {
          auto* c = static_cast<Context*>(user);
          const double cx = c->x + control->x / 64.0, cy = c->y - control->y / 64.0;
          const double tx = c->x + to->x / 64.0, ty = c->y - to->y / 64.0;
          c->sink->cubic_to(c->last_x + (cx - c->last_x) * 2.0 / 3.0,
                            c->last_y + (cy - c->last_y) * 2.0 / 3.0,
                            tx + (cx - tx) * 2.0 / 3.0, ty + (cy - ty) * 2.0 / 3.0, tx, ty);
          c->last_x = tx;
          c->last_y = ty;
          return 0;
        },
        [](const FT_Vector* first, const FT_Vector* second, const FT_Vector* to,
           void* user) -> int {
          auto* c = static_cast<Context*>(user);
          c->last_x = c->x + to->x / 64.0;
          c->last_y = c->y - to->y / 64.0;
          c->sink->cubic_to(c->x + first->x / 64.0, c->y - first->y / 64.0,
                            c->x + second->x / 64.0, c->y - second->y / 64.0, c->last_x,
                            c->last_y);
          return 0;
        },
        0, 0};
    for (const auto& line : layout.lines) {
      for (const auto& glyph : line.glyphs) {
        FontInstance& font = *instances_[glyph.font];
        if (!font.scalable) continue;
        font.select_size(layout.size);
        FT_Set_Transform(font.face, nullptr, nullptr);
        if (FT_Load_Glyph(font.face, glyph.index, FT_LOAD_NO_BITMAP | FT_LOAD_NO_HINTING) != 0)
          continue;
        FT_GlyphSlot slot = font.face->glyph;
        if (slot->format != FT_GLYPH_FORMAT_OUTLINE) continue;
        if (font.transformed) FT_Outline_Transform(&slot->outline, &font.matrix);
        if (font.embolden) embolden(font, slot);
        Context context{&sink, x + line.x + glyph.x, y + line.baseline + glyph.y};
        FT_Outline_Decompose(&slot->outline, &functions, &context);
        if (context.open) sink.close();
      }
    }
  }

 private:
  FontList& font_list(const FontSpec& spec) {
    std::string key(spec.family);
    key += '\x1f';
    key += std::to_string(spec.weight);
    key += spec.italic ? 'i' : 'r';
    if (const auto found = lists_.find(key); found != lists_.end()) return *found->second;

    FcPattern* pattern = FcPatternCreate();
    std::string_view families = spec.family.empty() ? std::string_view("sans-serif") : spec.family;
    while (!families.empty()) {
      const std::size_t comma = families.find(',');
      std::string_view family = families.substr(0, comma);
      families = comma == std::string_view::npos ? std::string_view{} : families.substr(comma + 1);
      while (!family.empty() && (family.front() == ' ' || family.front() == '\t')) family.remove_prefix(1);
      while (!family.empty() && (family.back() == ' ' || family.back() == '\t')) family.remove_suffix(1);
      if (family.size() > 1 && (family.front() == '"' || family.front() == '\'') &&
          family.back() == family.front())
        family = family.substr(1, family.size() - 2);
      if (family.empty()) continue;
      const std::string name(family);
      FcPatternAddString(pattern, FC_FAMILY, reinterpret_cast<const FcChar8*>(name.c_str()));
    }
    FcPatternAddInteger(pattern, FC_WEIGHT, spec.weight);
    FcPatternAddInteger(pattern, FC_SLANT, spec.italic ? FC_SLANT_ITALIC : FC_SLANT_ROMAN);
    FcConfigSubstitute(nullptr, pattern, FcMatchPattern);
    FcDefaultSubstitute(pattern);
    FcResult result = FcResultMatch;
    FcFontSet* set = FcFontSort(nullptr, pattern, FcTrue, nullptr, &result);

    auto list = std::make_unique<FontList>();
    if (set != nullptr) {
      for (int i = 0; i < set->nfont; ++i) {
        FcPattern* prepared = FcFontRenderPrepare(nullptr, pattern, set->fonts[i]);
        if (prepared == nullptr) continue;
        Candidate candidate;
        candidate.pattern = prepared;
        FcPatternGetCharSet(prepared, FC_CHARSET, 0, &candidate.charset);
        FcBool color = FcFalse;
        FcPatternGetBool(prepared, FC_COLOR, 0, &color);
        candidate.color = color == FcTrue;
        list->candidates.push_back(candidate);
      }
      FcFontSetDestroy(set);
    }
    FcPatternDestroy(pattern);
    if (list->candidates.empty()) throw std::runtime_error("fontconfig found no fonts");
    FontList& stored = *list;
    lists_.emplace(std::move(key), std::move(list));
    return stored;
  }

  bool covers(const Candidate& candidate, char32_t c) const {
    return !candidate.failed && candidate.charset != nullptr &&
           FcCharSetHasChar(candidate.charset, static_cast<FcChar32>(c));
  }

  std::uint32_t instance(Candidate& candidate) {
    if (candidate.instance != UINT32_MAX || candidate.failed) return candidate.instance;
    FcChar8* file = nullptr;
    int index = 0;
    FcPatternGetString(candidate.pattern, FC_FILE, 0, &file);
    FcPatternGetInteger(candidate.pattern, FC_INDEX, 0, &index);
    auto font = std::make_unique<FontInstance>();
    if (file == nullptr ||
        FT_New_Face(library_, reinterpret_cast<const char*>(file), index, &font->face) != 0) {
      candidate.failed = true;
      font->face = nullptr;
      return UINT32_MAX;
    }
    font->scalable = FT_IS_SCALABLE(font->face);

    std::vector<hb_variation_t> variations;
    FcBool variable = FcFalse;
    FcPatternGetBool(candidate.pattern, FC_VARIABLE, 0, &variable);
    if (variable == FcTrue)
      variations.push_back({HB_TAG('w', 'g', 'h', 't'),
                            static_cast<float>(FcWeightToOpenTypeDouble(requested_weight_))});
    FcChar8* settings = nullptr;
    if (FcPatternGetString(candidate.pattern, FC_FONT_VARIATIONS, 0, &settings) == FcResultMatch &&
        settings != nullptr) {
      std::string_view rest(reinterpret_cast<const char*>(settings));
      while (!rest.empty()) {
        const std::size_t comma = rest.find(',');
        const std::string_view item = rest.substr(0, comma);
        hb_variation_t variation;
        if (hb_variation_from_string(item.data(), static_cast<int>(item.size()), &variation))
          variations.push_back(variation);
        rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
      }
    }
    apply_variations(library_, font->face, variations);

    FcBool embolden = FcFalse;
    FcPatternGetBool(candidate.pattern, FC_EMBOLDEN, 0, &embolden);
    font->embolden = embolden == FcTrue;
    FcMatrix* matrix = nullptr;
    if (FcPatternGetMatrix(candidate.pattern, FC_MATRIX, 0, &matrix) == FcResultMatch &&
        matrix != nullptr) {
      font->matrix = {static_cast<FT_Fixed>(std::lround(matrix->xx * 65536.0)),
                      static_cast<FT_Fixed>(std::lround(matrix->xy * 65536.0)),
                      static_cast<FT_Fixed>(std::lround(matrix->yx * 65536.0)),
                      static_cast<FT_Fixed>(std::lround(matrix->yy * 65536.0))};
      font->transformed = font->matrix.xx != 0x10000 || font->matrix.xy != 0 ||
                          font->matrix.yx != 0 || font->matrix.yy != 0x10000;
    }

    hb_blob_t* blob = hb_blob_create_from_file(reinterpret_cast<const char*>(file));
    hb_face_t* face = hb_face_create(blob, static_cast<unsigned>(index) & 0xFFFFU);
    hb_blob_destroy(blob);
    font->font = hb_font_create(face);
    hb_face_destroy(face);
    if ((index >> 16) > 0)
      hb_font_set_var_named_instance(font->font, static_cast<unsigned>((index >> 16) - 1));
    if (!variations.empty())
      hb_font_set_variations(font->font, variations.data(), static_cast<unsigned>(variations.size()));

    instances_.push_back(std::move(font));
    candidate.instance = static_cast<std::uint32_t>(instances_.size() - 1);
    return candidate.instance;
  }

  std::size_t usable(FontList& fonts) {
    for (std::size_t i = 0; i < fonts.candidates.size(); ++i)
      if (instance(fonts.candidates[i]) != UINT32_MAX) return i;
    throw std::runtime_error("no usable font");
  }

  std::uint32_t primary(FontList& fonts) { return fonts.candidates[usable(fonts)].instance; }

  std::size_t choose(FontList& fonts, char32_t c, bool want_color, std::size_t previous) {
    auto& candidates = fonts.candidates;
    if (previous != npos && covers(candidates[previous], c) &&
        (is_space(c) || hb_unicode_script(hb_unicode_funcs_get_default(), c) == HB_SCRIPT_COMMON) &&
        (!want_color || candidates[previous].color))
      return previous;
    if (want_color) {
      for (std::size_t i = 0; i < candidates.size(); ++i)
        if (candidates[i].color && covers(candidates[i], c)) return i;
    }
    for (std::size_t i = 0; i < candidates.size(); ++i)
      if (covers(candidates[i], c)) return i;
    return usable(fonts);
  }

  struct Run {
    std::size_t begin = 0;
    std::size_t end = 0;
    std::size_t candidate = 0;
    hb_script_t script = HB_SCRIPT_COMMON;
    std::uint8_t level = 0;
  };

  std::vector<Run> itemize(std::string_view text, const std::vector<Codepoint>& points,
                           const std::vector<std::uint8_t>& levels, FontList& fonts) {
    std::vector<Run> runs;
    hb_unicode_funcs_t* unicode = hb_unicode_funcs_get_default();
    for (std::size_t i = 0; i < points.size(); ++i) {
      const char32_t c = points[i].value;
      const std::size_t end = i + 1 < points.size() ? points[i + 1].offset : text.size();
      if (!runs.empty() && (extends(c) || points[i - 1].value == 0x200D)) {
        runs.back().end = end;
        continue;
      }
      const bool emoji_selector = i + 1 < points.size() && points[i + 1].value == 0xFE0F;
      const bool text_selector = i + 1 < points.size() && points[i + 1].value == 0xFE0E;
      const bool want_color = !text_selector && (emoji_selector || emoji_presentation(c));
      const hb_script_t script = hb_unicode_script(unicode, c);
      const bool neutral = script == HB_SCRIPT_COMMON || script == HB_SCRIPT_INHERITED ||
                           script == HB_SCRIPT_UNKNOWN;
      const std::size_t previous = runs.empty() ? npos : runs.back().candidate;
      std::size_t candidate = choose(fonts, c, want_color, previous);
      while (instance(fonts.candidates[candidate]) == UINT32_MAX)
        candidate = choose(fonts, c, want_color, previous);
      const std::uint8_t level = levels[i];
      if (!runs.empty() && runs.back().candidate == candidate && runs.back().level == level &&
          (neutral || runs.back().script == script || runs.back().script == HB_SCRIPT_COMMON)) {
        if (runs.back().script == HB_SCRIPT_COMMON && !neutral) runs.back().script = script;
        runs.back().end = end;
        continue;
      }
      runs.push_back({points[i].offset, end, candidate, neutral ? HB_SCRIPT_COMMON : script, level});
    }
    return runs;
  }

  std::vector<ShapedRun> shape(std::string_view text, const std::vector<Codepoint>& points,
                               const std::vector<std::uint8_t>& levels, FontList& fonts, float size) {
    std::vector<ShapedRun> result;
    for (const Run& run : itemize(text, points, levels, fonts)) {
      ShapedRun shaped;
      shaped.instance = fonts.candidates[run.candidate].instance;
      shaped.level = run.level;
      const FontInstance& font = *instances_[shaped.instance];
      font.set_size(size);
      const bool rtl = run.level % 2 != 0;
      hb_buffer_clear_contents(buffer_);
      hb_buffer_add_utf8(buffer_, text.data(), static_cast<int>(text.size()),
                         static_cast<unsigned>(run.begin), static_cast<int>(run.end - run.begin));
      hb_buffer_set_direction(buffer_, rtl ? HB_DIRECTION_RTL : HB_DIRECTION_LTR);
      if (run.script != HB_SCRIPT_COMMON) hb_buffer_set_script(buffer_, run.script);
      hb_buffer_guess_segment_properties(buffer_);
      hb_shape(font.font, buffer_, nullptr, 0);
      unsigned count = 0;
      const hb_glyph_info_t* infos = hb_buffer_get_glyph_infos(buffer_, &count);
      const hb_glyph_position_t* positions = hb_buffer_get_glyph_positions(buffer_, &count);
      float pen = 0.0F;
      for (unsigned i = 0; i < count; ++i) {
        ShapedGlyph glyph;
        glyph.font = shaped.instance;
        glyph.index = infos[i].codepoint;
        glyph.cluster = infos[i].cluster;
        glyph.x = pen + static_cast<float>(positions[i].x_offset) / 64.0F;
        glyph.y = -static_cast<float>(positions[i].y_offset) / 64.0F;
        glyph.advance = static_cast<float>(positions[i].x_advance) / 64.0F;
        glyph.rtl = rtl;
        pen += glyph.advance;
        shaped.glyphs.push_back(glyph);
      }
      shaped.width = pen;
      result.push_back(std::move(shaped));
    }
    return result;
  }

  static std::vector<float> prefix_widths(const std::vector<ShapedRun>& runs, std::size_t size) {
    std::vector<float> advances(size + 1, 0.0F);
    for (const auto& run : runs)
      for (const auto& glyph : run.glyphs)
        advances[std::min<std::size_t>(glyph.cluster, size)] += glyph.advance;
    std::vector<float> widths(size + 1, 0.0F);
    for (std::size_t i = 0; i < size; ++i) widths[i + 1] = widths[i] + advances[i];
    return widths;
  }

  static std::vector<std::uint8_t> resolve_levels(const std::vector<char32_t>& values, std::uint8_t level) {
    const auto paragraph = bidi::resolve(values, level % 2 != 0 ? bidi::Direction::rtl : bidi::Direction::ltr);
    return bidi::line_levels(values, paragraph, 0, values.size());
  }

  TextLine make_line(std::string text, std::size_t source, const std::vector<std::uint8_t>& levels,
                     std::uint8_t paragraph_level, FontList& fonts, float size) {
    TextLine line;
    const auto points = codepoints(text);
    auto runs = shape(text, points, levels, fonts, size);
    std::vector<std::uint8_t> run_levels;
    for (const auto& run : runs) run_levels.push_back(run.level);
    float pen = 0.0F;
    std::vector<std::uint32_t> used;
    for (const std::size_t index : bidi::visual_order(run_levels)) {
      for (auto glyph : runs[index].glyphs) {
        glyph.x += pen;
        line.glyphs.push_back(glyph);
      }
      pen += runs[index].width;
      if (std::find(used.begin(), used.end(), runs[index].instance) == used.end())
        used.push_back(runs[index].instance);
    }
    if (used.empty()) used.push_back(primary(fonts));
    for (const std::uint32_t id : used) {
      const auto metrics = instances_[id]->metrics(size);
      line.ascent = std::max(line.ascent, metrics.ascent);
      line.descent = std::max(line.descent, metrics.descent);
    }
    line.text = std::move(text);
    line.source = source;
    line.width = pen;
    line.rtl = paragraph_level % 2 != 0;
    return line;
  }

  void clipping(TextLayout& layout, FontList& fonts, float size) {
    std::vector<std::uint32_t> used;
    for (const auto& glyph : layout.lines.front().glyphs)
      if (std::find(used.begin(), used.end(), glyph.font) == used.end()) used.push_back(glyph.font);
    if (used.empty()) used.push_back(primary(fonts));
    bool valid = false;
    float top = 0.0F, bottom = 0.0F;
    for (const std::uint32_t id : used) {
      const auto metrics = instances_[id]->metrics(size);
      const float current_top = -metrics.clip_ascent;
      const float current_bottom = metrics.clip_descent;
      if (!std::isfinite(current_top) || !std::isfinite(current_bottom) || current_bottom <= current_top)
        continue;
      top = valid ? std::min(top, current_top) : current_top;
      bottom = valid ? std::max(bottom, current_bottom) : current_bottom;
      valid = true;
    }
    layout.clip_top = top;
    layout.clip_bottom = bottom;
    layout.clip_valid = valid;
  }

  std::string ellipsize(std::string_view text, float max_width, TextEllipsize mode, std::uint8_t level,
                        FontList& fonts, float size) {
    const auto points = codepoints(text);
    const auto values = values_of(points);
    const auto runs = shape(text, points, resolve_levels(values, level), fonts, size);
    float total = 0.0F;
    for (const auto& run : runs) total += run.width;
    if (total <= max_width || mode == TextEllipsize::none) return std::string(text);
    static constexpr std::string_view ellipsis = "\xE2\x80\xA6";
    float ellipsis_width = 0.0F;
    {
      const auto ellipsis_points = codepoints(ellipsis);
      for (const auto& run : shape(ellipsis, ellipsis_points, {level}, fonts, size)) ellipsis_width += run.width;
    }
    const float room = max_width - ellipsis_width;
    if (room <= 0.0F) return std::string(ellipsis);
    const auto widths = prefix_widths(runs, text.size());
    std::vector<std::size_t> boundaries;
    for (std::size_t i = 0; i < points.size(); ++i)
      if (cluster_boundary(values, i)) boundaries.push_back(points[i].offset);
    boundaries.push_back(text.size());

    const auto prefix_end = [&](float budget) {
      std::size_t best = 0;
      for (const std::size_t b : boundaries)
        if (widths[b] <= budget) best = b;
      return best;
    };
    const auto suffix_start = [&](float budget, std::size_t from) {
      for (const std::size_t b : boundaries)
        if (b >= from && total - widths[b] <= budget) return b;
      return text.size();
    };
    const auto trim_start = [&](std::size_t begin) {
      while (begin < text.size()) {
        std::size_t probe = begin;
        if (!is_space(decode(text, probe))) break;
        begin = probe;
      }
      return begin;
    };
    const auto trim_end = [&](std::size_t end) {
      while (end > 0) {
        std::size_t start = end - 1;
        while (start > 0 && (static_cast<unsigned char>(text[start]) & 0xC0U) == 0x80U) --start;
        std::size_t probe = start;
        if (!is_space(decode(text, probe))) break;
        end = start;
      }
      return end;
    };
    std::string result;
    if (mode == TextEllipsize::end) {
      result.assign(text.substr(0, trim_end(prefix_end(room))));
      result += ellipsis;
    } else if (mode == TextEllipsize::start) {
      result.assign(ellipsis);
      result += text.substr(trim_start(suffix_start(room, 0)));
    } else {
      const std::size_t left = prefix_end(room / 2.0F);
      const std::size_t right = suffix_start(room - widths[left], left);
      result.assign(text.substr(0, trim_end(left)));
      result += ellipsis;
      result += text.substr(trim_start(right));
    }
    return result;
  }

  void layout_paragraph(TextLayout& layout, std::string_view paragraph, std::size_t source, FontList& fonts,
                        float size, const LayoutOptions& options) {
    if (static_cast<int>(layout.lines.size()) >= hard_max_lines) return;
    const auto points = codepoints(paragraph);
    const auto values = values_of(points);
    const auto bidi = bidi::resolve(values, options.direction);
    const std::size_t n = values.size();
    if (n == 0) {
      layout.lines.push_back(make_line({}, source, {}, bidi.level, fonts, size));
      return;
    }
    const auto breaks = line_breaks(values);
    const bool wrap = options.max_width > 0.0F;
    std::vector<float> width_at(n + 1, 0.0F);
    if (wrap) {
      const auto runs = shape(paragraph, points, bidi.levels, fonts, size);
      const auto bytes = prefix_widths(runs, paragraph.size());
      for (std::size_t i = 0; i < n; ++i) width_at[i] = bytes[points[i].offset];
      width_at[n] = bytes[paragraph.size()];
    }
    const auto content_end = [&](std::size_t begin, std::size_t end, bool spaces) {
      while (end > begin && (is_hard_break(values[end - 1]) || (spaces && is_space(values[end - 1])))) --end;
      return end;
    };

    struct Range {
      std::size_t begin;
      std::size_t end;
      bool wrapped;
    };
    std::vector<Range> ranges;
    for (std::size_t start = 0; start < n;) {
      std::size_t hard = start + 1;
      while (hard < n && breaks[hard] != Break::mandatory) ++hard;
      std::size_t end = hard;
      if (wrap) {
        std::size_t last_allowed = npos;
        std::size_t last_cluster = npos;
        for (std::size_t j = start + 1; j <= hard; ++j) {
          const float width = width_at[content_end(start, j, true)] - width_at[start];
          if (width > options.max_width && j > start + 1) {
            if (last_allowed != npos) end = last_allowed;
            else if (last_cluster != npos) end = last_cluster;
            else end = j;
            break;
          }
          if (j == hard) break;
          if (breaks[j] == Break::allowed) last_allowed = j;
          if (cluster_boundary(values, j)) last_cluster = j;
        }
      }
      ranges.push_back({start, end, end != hard});
      start = end;
    }

    const bool limited = wrap && options.ellipsize != TextEllipsize::none;
    const int budget = options.max_lines > 0 ? std::min(options.max_lines, hard_max_lines) : hard_max_lines;
    const bool truncated = limited && static_cast<int>(ranges.size()) > budget;
    const std::size_t kept = truncated ? static_cast<std::size_t>(budget) : ranges.size();
    const auto offset = [&](std::size_t index) { return index < n ? points[index].offset : paragraph.size(); };
    for (std::size_t i = 0; i < kept; ++i) {
      if (static_cast<int>(layout.lines.size()) >= hard_max_lines) return;
      const Range& range = ranges[i];
      if (truncated && i + 1 == kept) {
        const std::string text = ellipsize(paragraph.substr(offset(range.begin)), options.max_width,
                                           options.ellipsize, bidi.level, fonts, size);
        const auto text_values = values_of(codepoints(text));
        layout.lines.push_back(
            make_line(text, npos, resolve_levels(text_values, bidi.level), bidi.level, fonts, size));
        continue;
      }
      const std::size_t end = content_end(range.begin, range.end, range.wrapped);
      const std::size_t begin_byte = offset(range.begin);
      layout.lines.push_back(make_line(std::string(paragraph.substr(begin_byte, offset(end) - begin_byte)),
                                       source + begin_byte, bidi::line_levels(values, bidi, range.begin, end),
                                       bidi.level, fonts, size));
    }
  }

  void embolden(const FontInstance& font, FT_GlyphSlot slot) const {
    const FT_Pos strength = FT_MulFix(font.face->units_per_EM, font.face->size->metrics.y_scale) / 24;
    FT_Outline_EmboldenXY(&slot->outline, strength, strength);
  }

  GlyphImage paint_color(const FontInstance& font, std::uint32_t index, float size, int phase_x, int phase_y,
                         const std::array<float, 4>& color) {
    GlyphImage image;
    font.set_size(size);
    hb_glyph_extents_t extents{};
    if (!hb_font_get_glyph_extents(font.font, index, &extents)) return image;
    const double fx = phase_x / 64.0, fy = phase_y / 64.0;
    const int left = static_cast<int>(std::floor(extents.x_bearing / 64.0 + fx)) - 1;
    const int right = static_cast<int>(std::ceil((extents.x_bearing + extents.width) / 64.0 + fx)) + 1;
    const int top = static_cast<int>(std::floor(-extents.y_bearing / 64.0 + fy)) - 1;
    const int bottom = static_cast<int>(std::ceil(-(extents.y_bearing + extents.height) / 64.0 + fy)) + 1;
    const int width = right - left, height = bottom - top;
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096) return image;
    cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    cairo_t* cr = cairo_create(surface);
    cairo_translate(cr, -left + fx, -top + fy);
    cairo_scale(cr, 1.0 / 64.0, -1.0 / 64.0);
    PaintContext context{cr, {color[0], color[1], color[2], 1.0}};
    hb_font_paint_glyph(font.font, index, cairo_paint_funcs(), &context, 0,
                        HB_COLOR(static_cast<std::uint8_t>(std::lround(std::clamp(color[2], 0.0F, 1.0F) * 255)),
                                 static_cast<std::uint8_t>(std::lround(std::clamp(color[1], 0.0F, 1.0F) * 255)),
                                 static_cast<std::uint8_t>(std::lround(std::clamp(color[0], 0.0F, 1.0F) * 255)),
                                 255));
    cairo_destroy(cr);
    cairo_surface_flush(surface);
    const unsigned char* data = cairo_image_surface_get_data(surface);
    const int stride = cairo_image_surface_get_stride(surface);
    image.left = left;
    image.top = -top;
    image.width = width;
    image.height = height;
    image.color = true;
    image.data.resize(static_cast<std::size_t>(width) * height * 4);
    for (int row = 0; row < height; ++row)
      std::memcpy(image.data.data() + static_cast<std::size_t>(row) * width * 4,
                  data + static_cast<std::ptrdiff_t>(row) * stride, static_cast<std::size_t>(width) * 4);
    cairo_surface_destroy(surface);
    return image;
  }

  static void to_coverage(GlyphImage& image) {
    if (!image.color) return;
    const std::size_t count = static_cast<std::size_t>(image.width) * image.height;
    for (std::size_t i = 0; i < count; ++i) image.data[i] = image.data[i * 4 + 3];
    image.data.resize(count);
    image.color = false;
  }

  GlyphImage render(std::uint32_t id, std::uint32_t index, float size, int phase_x, int phase_y, bool color,
                    const std::array<float, 4>& foreground) {
    const FontInstance& font = *instances_[id];
    if (hb_ot_color_glyph_has_paint(hb_font_get_face(font.font), index)) {
      GlyphImage image = paint_color(font, index, size, phase_x, phase_y, foreground);
      if (!color) to_coverage(image);
      return image;
    }
    GlyphImage image;
    const float scale = font.select_size(size);
    FT_Vector delta{phase_x, -phase_y};
    FT_Set_Transform(font.face, font.transformed ? const_cast<FT_Matrix*>(&font.matrix) : nullptr, &delta);
    FT_Int32 flags = FT_LOAD_DEFAULT;
    if (font.scalable) flags |= FT_LOAD_TARGET_LIGHT | FT_LOAD_NO_BITMAP;
    if (color || !font.scalable) flags |= FT_LOAD_COLOR;
    if (FT_Load_Glyph(font.face, index, flags) != 0) return image;
    FT_GlyphSlot slot = font.face->glyph;
    if (slot->format == FT_GLYPH_FORMAT_OUTLINE && font.embolden) embolden(font, slot);
    if (slot->format != FT_GLYPH_FORMAT_BITMAP && FT_Render_Glyph(slot, FT_RENDER_MODE_NORMAL) != 0)
      return image;
    const FT_Bitmap& bitmap = slot->bitmap;
    const int width = static_cast<int>(bitmap.width);
    const int height = static_cast<int>(bitmap.rows);
    if (width == 0 || height == 0) return image;

    const bool bgra = bitmap.pixel_mode == FT_PIXEL_MODE_BGRA;
    const int channels = bgra ? 4 : 1;
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * channels);
    for (int row = 0; row < height; ++row) {
      const unsigned char* line = bitmap.buffer + static_cast<std::ptrdiff_t>(row) * bitmap.pitch;
      for (int column = 0; column < width; ++column) {
        std::uint8_t* out = pixels.data() + (static_cast<std::size_t>(row) * width + column) * channels;
        switch (bitmap.pixel_mode) {
          case FT_PIXEL_MODE_BGRA: std::memcpy(out, line + column * 4, 4); break;
          case FT_PIXEL_MODE_MONO: out[0] = (line[column / 8] & (0x80U >> (column % 8))) != 0 ? 255 : 0; break;
          case FT_PIXEL_MODE_GRAY:
            out[0] = bitmap.num_grays == 256
                ? line[column]
                : static_cast<std::uint8_t>(line[column] * 255 / std::max(1, bitmap.num_grays - 1));
            break;
          default: out[0] = 0; break;
        }
      }
    }
    if (bgra && !color) {
      for (std::size_t i = 0; i < static_cast<std::size_t>(width) * height; ++i) pixels[i] = pixels[i * 4 + 3];
      pixels.resize(static_cast<std::size_t>(width) * height);
    }
    const bool keep_color = bgra && color;
    const int out_channels = keep_color ? 4 : 1;

    if (scale == 1.0F) {
      image.left = slot->bitmap_left;
      image.top = slot->bitmap_top;
      image.width = width;
      image.height = height;
      image.color = keep_color;
      image.data = std::move(pixels);
      return image;
    }
    const float left = static_cast<float>(slot->bitmap_left) * scale;
    const float top = static_cast<float>(slot->bitmap_top) * scale;
    image.left = static_cast<int>(std::floor(left));
    image.top = static_cast<int>(std::ceil(top));
    const float offset_x = left - static_cast<float>(image.left);
    const float offset_y = static_cast<float>(image.top) - top;
    image.width = static_cast<int>(std::ceil(offset_x + width * scale));
    image.height = static_cast<int>(std::ceil(offset_y + height * scale));
    image.color = keep_color;
    image.data.assign(static_cast<std::size_t>(image.width) * image.height * out_channels, 0);
    const float inverse = 1.0F / scale;
    const float footprint = inverse * inverse;
    for (int y = 0; y < image.height; ++y) {
      const float source_y0 = (static_cast<float>(y) - offset_y) * inverse;
      const float source_y1 = source_y0 + inverse;
      for (int x = 0; x < image.width; ++x) {
        const float source_x0 = (static_cast<float>(x) - offset_x) * inverse;
        const float source_x1 = source_x0 + inverse;
        std::array<float, 4> sum{};
        for (int sy = std::max(0, static_cast<int>(std::floor(source_y0)));
             sy < std::min(height, static_cast<int>(std::ceil(source_y1))); ++sy) {
          const float wy = std::min(source_y1, sy + 1.0F) - std::max(source_y0, static_cast<float>(sy));
          if (wy <= 0.0F) continue;
          for (int sx = std::max(0, static_cast<int>(std::floor(source_x0)));
               sx < std::min(width, static_cast<int>(std::ceil(source_x1))); ++sx) {
            const float wx = std::min(source_x1, sx + 1.0F) - std::max(source_x0, static_cast<float>(sx));
            if (wx <= 0.0F) continue;
            const std::uint8_t* in = pixels.data() + (static_cast<std::size_t>(sy) * width + sx) * out_channels;
            for (int c = 0; c < out_channels; ++c) sum[c] += in[c] * wx * wy;
          }
        }
        std::uint8_t* out = image.data.data() + (static_cast<std::size_t>(y) * image.width + x) * out_channels;
        for (int c = 0; c < out_channels; ++c)
          out[c] = static_cast<std::uint8_t>(std::lround(std::clamp(sum[c] / footprint, 0.0F, 255.0F)));
      }
    }
    return image;
  }

  FT_Library library_ = nullptr;
  hb_buffer_t* buffer_ = nullptr;
  int requested_weight_ = FC_WEIGHT_REGULAR;
  std::unordered_map<std::string, std::unique_ptr<FontList>> lists_;
  std::vector<std::unique_ptr<FontInstance>> instances_;
};

Engine& engine() {
  static Engine instance;
  return instance;
}

}  // namespace

TextLayout layout_text(std::string_view text, const FontSpec& font, const LayoutOptions& options) {
  Engine& e = engine();
  std::lock_guard lock(e.mutex);
  return e.layout(text, font, options);
}

TextRaster rasterize_layout(const TextLayout& layout, bool alpha_mask, const std::array<float, 4>& color,
                            int quarter_x, int quarter_y, bool padded) {
  Engine& e = engine();
  std::lock_guard lock(e.mutex);
  return e.rasterize(layout, alpha_mask, color, quarter_x, quarter_y, padded);
}

void outline_layout(const TextLayout& layout, double x, double y, OutlineSink& sink) {
  Engine& e = engine();
  std::lock_guard lock(e.mutex);
  e.outline(layout, x, y, sink);
}

std::vector<std::pair<std::size_t, float>> caret_positions(const TextLayout& layout, std::string_view text) {
  std::vector<float> at(text.size() + 1, std::numeric_limits<float>::quiet_NaN());
  for (const auto& line : layout.lines) {
    if (line.source == npos) continue;
    struct Span {
      std::uint32_t cluster = 0;
      float low = std::numeric_limits<float>::max();
      float high = std::numeric_limits<float>::lowest();
      bool rtl = false;
    };
    std::vector<Span> spans;
    for (const auto& glyph : line.glyphs) {
      auto found = std::find_if(spans.begin(), spans.end(),
                                [&](const Span& span) { return span.cluster == glyph.cluster; });
      if (found == spans.end()) {
        spans.push_back({glyph.cluster});
        found = spans.end() - 1;
      }
      found->low = std::min(found->low, glyph.x);
      found->high = std::max(found->high, glyph.x + glyph.advance);
      found->rtl = glyph.rtl;
    }
    std::sort(spans.begin(), spans.end(), [](const Span& a, const Span& b) { return a.cluster < b.cluster; });
    const auto points = codepoints(line.text);
    for (const auto& point : points) {
      auto next = std::upper_bound(spans.begin(), spans.end(), point.offset,
                                   [](std::size_t value, const Span& span) { return value < span.cluster; });
      if (next == spans.begin()) {
        at[line.source + point.offset] = line.x + (line.rtl ? line.width : 0.0F);
        continue;
      }
      const Span& span = *(next - 1);
      const std::size_t stop = next == spans.end() ? line.text.size() : next->cluster;
      std::size_t inside = 0, count = 0;
      for (const auto& other : points) {
        if (other.offset < span.cluster || other.offset >= stop) continue;
        if (other.offset < point.offset) ++inside;
        ++count;
      }
      const float fraction = count == 0 ? 0.0F : static_cast<float>(inside) / static_cast<float>(count);
      const float x = span.rtl ? span.high - (span.high - span.low) * fraction
                               : span.low + (span.high - span.low) * fraction;
      at[line.source + point.offset] = line.x + x;
    }
    const std::size_t end = line.source + line.text.size();
    if (end <= text.size()) {
      float edge = line.rtl ? 0.0F : line.width;
      if (!spans.empty()) edge = spans.back().rtl ? spans.back().low : spans.back().high;
      at[end] = line.x + edge;
    }
  }
  std::vector<std::pair<std::size_t, float>> result;
  float last = 0.0F;
  for (std::size_t offset = 0;; ++offset) {
    const bool boundary = offset == text.size() || (static_cast<unsigned char>(text[offset]) & 0xC0U) != 0x80U;
    if (boundary) {
      if (!std::isnan(at[offset])) last = at[offset];
      result.emplace_back(offset, last);
    }
    if (offset == text.size()) break;
  }
  return result;
}

bool contains_color_glyph(std::string_view text) {
  for (std::size_t index = 0; index < text.size();) {
    const std::size_t before = index;
    const char32_t c = decode(text, index);
    if (c == 0xFFFD && index - before == 1 && static_cast<unsigned char>(text[before]) >= 0x80U) return true;
    if ((c >= 0x2600 && c <= 0x27BF) || (c >= 0x1F000 && c <= 0x1FFFF)) return true;
  }
  return false;
}

}  // namespace vw::detail
