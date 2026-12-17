#include "render/cpu_renderer.hpp"
#include "core/kitty_placeholder.hpp"
#include "util/xsimd_compat.hpp"
#include <utf8proc.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <iterator>
#include <limits>

namespace gritty::render {

namespace {

inline TargetView make_target_view(pixman_image_t* target) noexcept {
    if (!target || pixman_image_get_format(target) != PIXMAN_a8r8g8b8)
        return {};
    auto* data = static_cast<uint32_t*>(pixman_image_get_data(target));
    const int width = pixman_image_get_width(target);
    const int height = pixman_image_get_height(target);
    const int stride_px = pixman_image_get_stride(target) / 4;
    return TargetView{data, width, height, stride_px,
        data != nullptr && width > 0 && height > 0 && stride_px > 0};
}

template <typename T>
inline T mul255(const T& x, const T& y) noexcept {
    const T product = x * y + T(128);
    return (product + (product >> 8)) >> 8;
}

// Fills an opaque a8r8g8b8 rectangle directly, bypassing Pixman's rectangle
// setup for the many one-cell underline/strike spans in dense color runs.
bool fill_rect_argb(const TargetView& view, uint32_t argb,
    int x, int y, int width, int height) noexcept {
    if (!view.valid || (argb >> 24) != 0xff) return false;
    if (width <= 0 || height <= 0) return true;
    const int x0 = std::max(0, x);
    const int y0 = std::max(0, y);
    const int x1 = std::min(view.width, x + width);
    const int y1 = std::min(view.height, y + height);
    if (x1 <= x0 || y1 <= y0) return true;
    for (int row = y0; row < y1; ++row) {
        std::fill_n(view.data + static_cast<size_t>(row) * view.stride_px + x0,
            static_cast<size_t>(x1 - x0), argb);
    }
    return true;
}

void* atlas_key_ptr(uint64_t key) noexcept {
    return reinterpret_cast<void*>(static_cast<uintptr_t>(key));
}

} // namespace

bool blend_a8_opaque_over_view(
    const TargetView& view,
    uint32_t fg_argb,
    const uint8_t* mask_data,
    int mask_stride,
    int mask_w,
    int mask_h,
    int dst_x,
    int dst_y,
    int width,
    int height,
    int clip_x0,
    int clip_y0,
    int clip_x1,
    int clip_y1
) noexcept {
    if (!view.valid || !mask_data || (fg_argb >> 24) != 0xff) return false;
    if (width <= 0 || height <= 0) return true;
    const int64_t x0 = std::max<int64_t>({
        static_cast<int64_t>(dst_x), 0, clip_x0
    });
    const int64_t y0 = std::max<int64_t>({
        static_cast<int64_t>(dst_y), 0, clip_y0
    });
    const int64_t x1 = std::min<int64_t>({
        static_cast<int64_t>(dst_x) + width, view.width, clip_x1,
        static_cast<int64_t>(dst_x) + mask_w
    });
    const int64_t y1 = std::min<int64_t>({
        static_cast<int64_t>(dst_y) + height, view.height, clip_y1,
        static_cast<int64_t>(dst_y) + mask_h
    });
    if (x1 <= x0 || y1 <= y0) return true;
    if (mask_stride <= 0) return false;

    const uint32_t src_r = (fg_argb >> 16) & 0xff;
    const uint32_t src_g = (fg_argb >> 8) & 0xff;
    const uint32_t src_b = fg_argb & 0xff;
    using B32 = xsimd::batch<uint32_t>;
    constexpr size_t N = B32::size;

    for (int y = static_cast<int>(y0); y < static_cast<int>(y1); ++y) {
        uint32_t* row = view.data + static_cast<size_t>(y) * view.stride_px;
        const uint8_t* mask_row = mask_data +
            static_cast<size_t>(y - dst_y) * mask_stride + (x0 - dst_x);
        int x = static_cast<int>(x0);
        if constexpr (N >= 2) {
            const B32 v_src_r(src_r), v_src_g(src_g), v_src_b(src_b);
            const B32 v_full(255), v_zero(0);
            for (; x + static_cast<int>(N) <= static_cast<int>(x1); x += static_cast<int>(N)) {
                const B32 m = xsimd::load_as<uint32_t>(
                    mask_row + (x - static_cast<int>(x0)), xsimd::unaligned_mode{});
                if (xsimd::all(m == v_zero)) continue;
                if (xsimd::all(m == v_full)) {
                    B32(fg_argb).store_unaligned(row + x);
                    continue;
                }
                const B32 dst = B32::load_unaligned(row + x);
                const B32 inv = v_full - m;
                const B32 dst_a = (dst >> 24) & v_full;
                const B32 dst_r = (dst >> 16) & v_full;
                const B32 dst_g = (dst >> 8) & v_full;
                const B32 dst_b = dst & v_full;
                const B32 out_a = m + mul255(dst_a, inv);
                const B32 out_r = mul255(v_src_r, m) + mul255(dst_r, inv);
                const B32 out_g = mul255(v_src_g, m) + mul255(dst_g, inv);
                const B32 out_b = mul255(v_src_b, m) + mul255(dst_b, inv);
                (out_a << 24 | out_r << 16 | out_g << 8 | out_b).store_unaligned(row + x);
            }
        }
        for (; x < static_cast<int>(x1); ++x) {
            const uint32_t m = mask_row[x - static_cast<int>(x0)];
            if (m == 0) continue;
            uint32_t& dst = row[x];
            if (m == 255) {
                dst = fg_argb;
                continue;
            }
            const uint32_t inv = 255 - m;
            const uint32_t dst_a = dst >> 24;
            const uint32_t dst_r = (dst >> 16) & 255;
            const uint32_t dst_g = (dst >> 8) & 255;
            const uint32_t dst_b = dst & 255;
            const uint32_t out_a = m + mul255(dst_a, inv);
            const uint32_t out_r = mul255(src_r, m) + mul255(dst_r, inv);
            const uint32_t out_g = mul255(src_g, m) + mul255(dst_g, inv);
            const uint32_t out_b = mul255(src_b, m) + mul255(dst_b, inv);
            dst = (out_a << 24) | (out_r << 16) | (out_g << 8) | out_b;
        }
    }
    return true;
}

bool blend_a8_opaque_over_solid_bg(
    const TargetView& view,
    uint32_t fg_argb,
    uint32_t bg_argb,
    const uint8_t* mask_data,
    int mask_stride,
    int mask_w,
    int mask_h,
    int dst_x,
    int dst_y
) noexcept {
    if (!view.valid || !mask_data || (fg_argb >> 24) != 0xff ||
        (bg_argb >> 24) != 0xff || mask_w <= 0 || mask_h <= 0 || mask_stride <= 0) {
        return false;
    }
    const int x0 = std::max(0, dst_x);
    const int y0 = std::max(0, dst_y);
    const int x1 = std::min(view.width, dst_x + mask_w);
    const int y1 = std::min(view.height, dst_y + mask_h);
    if (x1 <= x0 || y1 <= y0) return true;

    const uint32_t src_r = (fg_argb >> 16) & 0xff;
    const uint32_t src_g = (fg_argb >> 8) & 0xff;
    const uint32_t src_b = fg_argb & 0xff;
    const uint32_t bg_r = (bg_argb >> 16) & 0xff;
    const uint32_t bg_g = (bg_argb >> 8) & 0xff;
    const uint32_t bg_b = bg_argb & 0xff;
    using B32 = xsimd::batch<uint32_t>;
    constexpr size_t N = B32::size;

    for (int y = y0; y < y1; ++y) {
        uint32_t* row = view.data + static_cast<size_t>(y) * view.stride_px;
        const uint8_t* mask_row = mask_data +
            static_cast<size_t>(y - dst_y) * mask_stride + (x0 - dst_x);
        int x = x0;
        if constexpr (N >= 2) {
            const B32 v_src_r(src_r), v_src_g(src_g), v_src_b(src_b);
            const B32 v_bg_r(bg_r), v_bg_g(bg_g), v_bg_b(bg_b);
            const B32 v_full(255), v_zero(0), v_alpha(0xff000000u);
            for (; x + static_cast<int>(N) <= x1; x += static_cast<int>(N)) {
                const B32 m = xsimd::load_as<uint32_t>(
                    mask_row + (x - x0), xsimd::unaligned_mode{});
                if (xsimd::all(m == v_zero)) continue;
                if (xsimd::all(m == v_full)) {
                    B32(fg_argb).store_unaligned(row + x);
                    continue;
                }
                const B32 inv = v_full - m;
                const B32 out_r = mul255(v_src_r, m) + mul255(v_bg_r, inv);
                const B32 out_g = mul255(v_src_g, m) + mul255(v_bg_g, inv);
                const B32 out_b = mul255(v_src_b, m) + mul255(v_bg_b, inv);
                (v_alpha | out_r << 16 | out_g << 8 | out_b).store_unaligned(row + x);
            }
        }
        for (; x < x1; ++x) {
            const uint32_t m = mask_row[x - x0];
            if (m == 0) continue;
            uint32_t& dst = row[x];
            if (m == 255) {
                dst = fg_argb;
                continue;
            }
            const uint32_t inv = 255 - m;
            const uint32_t out_r = mul255(src_r, m) + mul255(bg_r, inv);
            const uint32_t out_g = mul255(src_g, m) + mul255(bg_g, inv);
            const uint32_t out_b = mul255(src_b, m) + mul255(bg_b, inv);
            dst = 0xff000000u | (out_r << 16) | (out_g << 8) | out_b;
        }
    }
    return true;
}

bool blend_a8_opaque_over(
    pixman_image_t* target,
    uint32_t fg_argb,
    pixman_image_t* mask,
    int dst_x,
    int dst_y,
    int width,
    int height,
    int clip_x0,
    int clip_y0,
    int clip_x1,
    int clip_y1
) noexcept {
    if (!target || !mask || (fg_argb >> 24) != 0xff) return false;
    if (pixman_image_get_format(target) != PIXMAN_a8r8g8b8 ||
        pixman_image_get_format(mask) != PIXMAN_a8) {
        return false;
    }
    const TargetView view = make_target_view(target);
    const auto* mask_data = reinterpret_cast<const uint8_t*>(pixman_image_get_data(mask));
    if (!view.valid || !mask_data || width <= 0 || height <= 0) return true;
    return blend_a8_opaque_over_view(
        view, fg_argb, mask_data, pixman_image_get_stride(mask),
        pixman_image_get_width(mask), pixman_image_get_height(mask),
        dst_x, dst_y, width, height, clip_x0, clip_y0, clip_x1, clip_y1);
}

namespace {
uint32_t next_atlas_generation() noexcept {
    static std::atomic<uint32_t> generation{1};
    return generation.fetch_add(1, std::memory_order_relaxed);
}

void composite_cached_glyph(pixman_image_t* target, pixman_image_t* solid,
                            const CachedGlyph& glyph, int x, int y) noexcept {
    if (glyph.is_color) {
        // Colour emoji pages carry their own premultiplied pixels; the SGR
        // foreground is deliberately ignored, as in foot's colour glyph path.
        pixman_image_composite32(PIXMAN_OP_OVER, glyph.mask.get(), nullptr, target,
            0, 0, 0, 0, x, y, glyph.width, glyph.height);
    } else {
        pixman_image_composite32(PIXMAN_OP_OVER, solid, glyph.mask.get(), target,
            0, 0, 0, 0, x, y, glyph.width, glyph.height);
    }
}

[[nodiscard]] bool glyph_fits_cell(
    const CachedGlyph& glyph,
    int span_w,
    int cell_h,
    const FontMetrics& metrics
) noexcept {
    const int top = metrics.ascent - glyph.bearing_y;
    return glyph.bearing_x >= 0 &&
           glyph.bearing_x + glyph.width <= span_w &&
           top >= 0 &&
           top + glyph.height <= cell_h;
}

bool blend_glyph_direct(
    const TargetView& view,
    uint32_t fg_argb,
    const CachedGlyph& glyph,
    int x,
    int y,
    int clip_x,
    int clip_y,
    int clip_w,
    int clip_h
) noexcept {
    if (clip_w <= 0 || clip_h <= 0 || glyph.is_color || glyph.is_subpixel || !glyph.mask_bits)
        return false;
    return blend_a8_opaque_over_view(
        view, fg_argb, glyph.mask_bits, glyph.mask_stride,
        glyph.width, glyph.height, x, y, glyph.width, glyph.height,
        clip_x, clip_y, clip_x + clip_w, clip_y + clip_h);
}

void composite_clipped_glyph(
    pixman_image_t* target,
    pixman_image_t* solid,
    const CachedGlyph& glyph,
    int x,
    int y,
    int clip_x,
    int clip_y,
    int clip_w,
    int clip_h
) noexcept {
    if (clip_w <= 0 || clip_h <= 0) return;
    if (x >= clip_x && x + glyph.width <= clip_x + clip_w &&
        y >= clip_y && y + glyph.height <= clip_y + clip_h) {
        composite_cached_glyph(target, solid, glyph, x, y);
        return;
    }
    pixman_region32_t clip;
    pixman_region32_init_rect(&clip, clip_x, clip_y,
        static_cast<unsigned>(clip_w), static_cast<unsigned>(clip_h));
    pixman_image_set_clip_region32(target, &clip);
    composite_cached_glyph(target, solid, glyph, x, y);
    pixman_image_set_clip_region32(target, nullptr);
    pixman_region32_fini(&clip);
}

struct OverlayGlyph {
    char32_t cp{0};
    int width{0};
    int col_offset{0};
    bool selected{false};
};

int decode_overlay_glyphs(
    std::string_view utf8,
    int max_cols,
    size_t sel_start,
    size_t sel_end,
    std::vector<OverlayGlyph>& out,
    int* caret_rel_col = nullptr
) {
    out.clear();
    out.reserve(utf8.size());
    int total_cols = 0;
    int caret_col = 0;
    size_t offset = 0;
    const auto* bytes = reinterpret_cast<const uint8_t*>(utf8.data());
    while (offset < utf8.size() && total_cols < max_cols) {
        utf8proc_int32_t cp = 0;
        const utf8proc_ssize_t n = utf8proc_iterate(
            bytes + offset, static_cast<utf8proc_ssize_t>(utf8.size() - offset), &cp);
        if (n <= 0) {
            ++offset;
            continue;
        }
        const size_t char_start = offset;
        offset += static_cast<size_t>(n);
        if (caret_rel_col && char_start < sel_start) caret_col = total_cols;
        const int w = utf8proc_charwidth(cp);
        if (w <= 0) continue;
        const int span = std::min(w, max_cols - total_cols);
        const bool selected = char_start >= sel_start && char_start < sel_end;
        out.push_back({static_cast<char32_t>(cp), span, total_cols, selected});
        total_cols += span;
        if (caret_rel_col && offset <= sel_start) caret_col = total_cols;
    }
    if (caret_rel_col) *caret_rel_col = caret_col;
    return total_cols;
}
} // namespace

CpuRenderer::CpuRenderer(FontEngine& font_engine, RenderConfig config)
    : font_engine_(font_engine), config_(config), atlas_generation_(next_atlas_generation()) {}

pixman_color_t CpuRenderer::to_pixman_color(uint32_t argb) noexcept {
    uint8_t a = (argb >> 24) & 0xFF;
    uint8_t r = (argb >> 16) & 0xFF;
    uint8_t g = (argb >> 8) & 0xFF;
    uint8_t b = argb & 0xFF;

    // Expand the 8-bit premultiplied components back to Pixman's 16-bit color
    // space. This makes both solid fills and 1x1 pixel sources round-trip to
    // the same premultiplied ARGB bytes on an a8r8g8b8 target.
    const auto premultiply = [a](uint8_t c) noexcept -> uint16_t {
        return static_cast<uint16_t>((static_cast<uint32_t>((c * a + 127u) / 255u) * 257u));
    };
    return pixman_color_t{
        .red = premultiply(r),
        .green = premultiply(g),
        .blue = premultiply(b),
        .alpha = static_cast<uint16_t>(a * 257u)
    };
}

uint32_t CpuRenderer::resolve_color(const core::Color& c, const core::TerminalEngine& engine, bool is_bg) const noexcept {
    if (c.is_default()) {
        return is_bg ? config_.default_bg : config_.default_fg;
    }
    if (c.is_indexed()) {
        uint32_t rgb = engine.palette_color(c.index());
        return 0xFF000000 | rgb;
    }
    if (c.is_rgb()) {
        return 0xFF000000 | (static_cast<uint32_t>(c.r()) << 16) | (static_cast<uint32_t>(c.g()) << 8) | c.b();
    }
    return is_bg ? config_.default_bg : config_.default_fg;
}

void CpuRenderer::render(
    core::TerminalEngine& engine,
    pixman_image_t* target,
    util::PixmanRegion* damage_out,
    bool full_redraw,
    pixman_image_t* scroll_source
) {
    if (!target || engine.synchronized_updates()) return;
    if (damage_out) damage_out->clear();
    full_redraw |= config_changed_;
    config_changed_ = false;
    // LCD masks assume a known opaque backdrop. Keep the user's requested AA
    // mode, but use grayscale while the window can expose the desktop behind it.
    font_engine_.set_subpixel_allowed((config_.default_bg >> 24) == 255);

    auto& grid = engine.grid();
    const auto& metrics = font_engine_.metrics();
    int cell_w = metrics.cell_width;
    int cell_h = metrics.cell_height;
    const int target_w = pixman_image_get_width(target);
    const int target_h = pixman_image_get_height(target);
    const TargetView view = make_target_view(target);

    // Move already-rendered rows before drawing this frame's damage. A pending
    // shift only describes whole-width row motion, so every moved pixel keeps
    // its exact position relative to the new grid; rows cleared by the scroll
    // already carry full damage and are repainted below.
    if (full_redraw) grid.clear_pending_scroll();
    else apply_pending_scrolls(engine, grid, target, cell_w, cell_h, damage_out, scroll_source);

    // Restore the cells underneath both the old and new cursor, even if
    // terminal content did not change (cursor motion/visibility-only updates).
    auto damage_cursor = [&](int col, int row) {
        if (col < 0 || col >= grid.cols() || row < 0 || row >= grid.rows()) return;
        auto& r = grid.row(row);
        if (r.cell_at(col).attrs.width == 0 && col > 0) --col;
        r.mark_dirty(col);
        if (r.cell_at(col).attrs.width == 2 && col + 1 < grid.cols())
            r.mark_dirty(col + 1);
    };
    damage_cursor(previous_cursor_col_, previous_cursor_row_);
    if (previous_preedit_row_ >= 0 && previous_preedit_row_ < grid.rows() && grid.cols() > 0) {
        const int p_start = std::clamp(previous_preedit_start_col_, 0, grid.cols() - 1);
        const int p_end = std::clamp(previous_preedit_end_col_, p_start, grid.cols() - 1);
        auto& prow = grid.row(previous_preedit_row_);
        prow.mark_dirty_range(p_start, p_end);
        if (p_start > 0 && prow.cell_at(p_start).attrs.width == 0)
            prow.mark_dirty(p_start - 1);
        if (p_end + 1 < grid.cols() && prow.cell_at(p_end).attrs.width == 2)
            prow.mark_dirty(p_end + 1);
    }
    if (previous_banner_row_ >= 0 && previous_banner_row_ < grid.rows() && grid.cols() > 0) {
        const int b_start = std::clamp(previous_banner_start_col_, 0, grid.cols() - 1);
        const int b_end = std::clamp(previous_banner_end_col_, b_start, grid.cols() - 1);
        auto& brow = grid.row(previous_banner_row_);
        brow.mark_dirty_range(b_start, b_end);
        if (b_start > 0 && brow.cell_at(b_start).attrs.width == 0)
            brow.mark_dirty(b_start - 1);
        if (b_end + 1 < grid.cols() && brow.cell_at(b_end).attrs.width == 2)
            brow.mark_dirty(b_end + 1);
    }
    const bool has_preedit = !preedit_text_.empty();
    const bool draw_cursor = !has_preedit && config_.render_cursor && engine.cursor_visible();
    if (draw_cursor) damage_cursor(engine.cursor_col(), engine.cursor_row());

    if (full_redraw) {
        ++stats_.full_redraws;
        if (grid.rows() <= 0 || grid.cols() <= 0 || cell_w <= 0 || cell_h <= 0) {
            const auto bg = to_pixman_color(config_.default_bg);
            const pixman_rectangle16_t rect{0, 0,
                static_cast<uint16_t>(target_w), static_cast<uint16_t>(target_h)};
            pixman_image_fill_rectangles(PIXMAN_OP_SRC, target, &bg, 1, &rect);
        }
        grid.mark_all_dirty();
        if (damage_out) {
            damage_out->clear();
            damage_out->union_rect(0, 0, target_w, target_h);
        }
    }

    int rows = grid.rows();
    int cols = grid.cols();

    // A window's pixel size need not be an exact multiple of the cell size.
    // Rows only cover cols*cell_w x rows*cell_h; the right/bottom gutters must
    // be repainted and reported as damage on every frame. Otherwise a reused
    // IOSurface carries stale pixels there when the display buffer rotates.
    if (cell_w > 0 && cell_h > 0) {
        const int grid_w = std::min(target_w, cols * cell_w);
        const int grid_h = std::min(target_h, rows * cell_h);
        if (target_w > grid_w || target_h > grid_h) {
            const uint32_t gutter_bg = engine.reverse_video()
                ? (config_.default_fg | 0xff000000u)
                : config_.default_bg;
            const auto bg = to_pixman_color(gutter_bg);
            pixman_rectangle16_t gutters[2];
            int count = 0;
            if (target_w > grid_w) {
                gutters[count++] = {static_cast<int16_t>(grid_w), 0,
                    static_cast<uint16_t>(target_w - grid_w), static_cast<uint16_t>(target_h)};
            }
            if (target_h > grid_h) {
                gutters[count++] = {0, static_cast<int16_t>(grid_h),
                    static_cast<uint16_t>(target_w), static_cast<uint16_t>(target_h - grid_h)};
            }
            pixman_image_fill_rectangles(PIXMAN_OP_SRC, target, &bg, count, gutters);
            if (damage_out && !full_redraw) {
                for (int i = 0; i < count; ++i) {
                    damage_out->union_rect(gutters[i].x, gutters[i].y,
                        gutters[i].width, gutters[i].height);
                }
            }
        }
    }

    auto damage_range = [&](int y, int& start_col, int& end_col) {
        auto& row = grid.row(y);
        start_col = std::max(0, row.damage_start);
        end_col = (row.damage_end >= 0) ? std::min(cols - 1, row.damage_end) : (cols - 1);
        if (start_col < row.valid_cols && row.cells[start_col].attrs.width == 0 && start_col > 0) --start_col;
        if (end_col < row.valid_cols && row.cells[end_col].attrs.width == 2 && end_col + 1 < cols) ++end_col;
    };

    const bool has_images = !engine.images().empty();
    const bool has_placeholders = !engine.kitty_graphics().virtual_placements().empty();

    // Placeholder images use OVER compositing. Restrict them to cells whose
    // background was rebuilt this frame: recompositing a clean row on every
    // cursor blink would compound alpha and visibly darken transparent PNGs.
    util::PixmanRegion placeholder_clip;
    if (has_images || has_placeholders) {
        if (full_redraw) {
            placeholder_clip.union_rect(0, 0,
                static_cast<unsigned>(target_w), static_cast<unsigned>(target_h));
        } else {
            for (int y = 0; y < rows; ++y) {
                if (!grid.row(y).dirty) continue;
                int start_col = 0, end_col = 0;
                damage_range(y, start_col, end_col);
                placeholder_clip.union_rect(start_col * cell_w, y * cell_h,
                    static_cast<unsigned>((end_col - start_col + 1) * cell_w),
                    static_cast<unsigned>(cell_h));
            }
        }
    }

    // Backgrounds first for every dirty row. Virtual placeholder images must
    // sit above these fills but below the glyphs, so their aggregated pass runs
    // between the background and foreground passes.
    for (int y = 0; y < rows; ++y) {
        if (!grid.row(y).dirty) continue;
        int start_col = 0, end_col = 0;
        damage_range(y, start_col, end_col);
        if (damage_out && !full_redraw) {
            damage_out->union_rect(start_col * cell_w, y * cell_h,
                (end_col - start_col + 1) * cell_w, cell_h);
        }
        draw_row_backgrounds(grid, y, start_col, end_col, cell_w, cell_h, engine, target, view);
    }

    if (has_images)
        draw_images(engine, target, cell_w, cell_h, true, -1, damage_out, placeholder_clip.get());

    if (has_placeholders)
        draw_placeholders(engine, target, true, placeholder_clip.get(), cell_w, cell_h, metrics, damage_out);

    for (int y = 0; y < rows; ++y) {
        auto& row = grid.row(y);
        if (!row.dirty) continue;
        int start_col = 0, end_col = 0;
        damage_range(y, start_col, end_col);
        const int row_end = std::min(end_col, row.valid_cols - 1);
        for (int x = start_col; x <= row_end; ++x) {
            const auto& cell = row.cells[x];
            if (cell.attrs.width == 0 || cell.attrs.invisible) continue;
            const char32_t cp = cell.codepoint;
            const bool has_glyph = cp != ' ' && cp != 0;
            const bool has_extra = cell.extra_idx != 0;
            if (!has_glyph && cell.attrs.underline_style == 0 &&
                !cell.attrs.strikethrough && !has_extra) continue;
            const core::CellExtra extra = has_extra
                ? grid.get_cell_extra(cell.extra_idx)
                : core::CellExtra{};
            if (!has_glyph && cell.attrs.underline_style == 0 &&
                !cell.attrs.strikethrough && extra.hyperlink_id == 0) continue;

            const bool plain_glyph = glyph_batching_ && has_glyph && !has_extra &&
                cp != 0x10EEEE &&
                cell.attrs.underline_style == 0 && !cell.attrs.strikethrough &&
                !BoxDrawingRenderer::is_box_or_block(cp);
            if (plain_glyph) {
                const uint32_t fg = resolve_foreground(cell, engine);
                if (glyph_batch_.empty()) {
                    glyph_batch_color_ = fg;
                    glyph_batch_x0_ = glyph_batch_y0_ = std::numeric_limits<int>::max();
                    glyph_batch_x1_ = glyph_batch_y1_ = std::numeric_limits<int>::min();
                } else if (fg != glyph_batch_color_) {
                    // Flush before the next glyph lookup so the queued short
                    // run can be blended without holding extra mask refs.
                    flush_glyph_batch(target, view);
                    glyph_batch_color_ = fg;
                    glyph_batch_x0_ = glyph_batch_y0_ = std::numeric_limits<int>::max();
                    glyph_batch_x1_ = glyph_batch_y1_ = std::numeric_limits<int>::min();
                }
                if (!glyph_batch_.empty() &&
                    !glyph_batch_handles_ready_ &&
                    glyph_batch_.size() < kMinGlyphBatch) {
                    retain_batch_masks();
                }
                const FastAsciiGlyph* fast_ascii =
                    (cp >= 0x20 && cp <= 0x7e)
                    ? font_engine_.fast_ascii_glyph(cp, cell.attrs.bold, cell.attrs.italic)
                    : nullptr;
                const CachedGlyph* glyph = (fast_ascii && fast_ascii->cached)
                    ? fast_ascii->cached
                    : font_engine_.get_glyph(cp, cell.attrs.bold, cell.attrs.italic);
                const int span_w = cell_w * (cell.attrs.width > 1 ? cell.attrs.width : 1);
                if (glyph && glyph->mask.valid() && glyph->width > 0 && glyph->height > 0 &&
                    !glyph->is_color && !glyph->is_subpixel &&
                    glyph_fits_cell(*glyph, span_w, cell_h, metrics)) {
                    const bool atlas_reset = glyph_atlas_ && atlas_entries_ >= 8192 &&
                        (glyph->atlas_generation != atlas_generation_ || !glyph->atlas_handle);
                    if (atlas_reset) {
                        flush_glyph_batch(target, view);
                        glyph_batch_color_ = fg;
                        glyph_batch_x0_ = glyph_batch_y0_ = std::numeric_limits<int>::max();
                        glyph_batch_x1_ = glyph_batch_y1_ = std::numeric_limits<int>::min();
                    }
                    const int gx = x * cell_w + glyph->bearing_x;
                    const int gy = y * cell_h + metrics.ascent - glyph->bearing_y;
                    const bool need_handles = glyph_batch_.size() >= kMinGlyphBatch - 1;
                    const void* handle = nullptr;
                    bool handle_ok = true;
                    if (need_handles) {
                        if (!glyph_batch_handles_ready_) {
                            uint32_t generation = 0;
                            bool first = true;
                            for (auto& queued : glyph_batch_) {
                                queued.handle = glyph_atlas_handle_mask(queued.mask, queued.atlas_key);
                                if (!queued.handle) {
                                    handle_ok = false;
                                    break;
                                }
                                if (first) {
                                    generation = atlas_generation_;
                                    first = false;
                                } else if (atlas_generation_ != generation) {
                                    handle_ok = false;
                                    break;
                                }
                            }
                            if (handle_ok) {
                                handle = glyph_atlas_handle(*glyph);
                                handle_ok = handle != nullptr &&
                                    atlas_generation_ == generation;
                            }
                            glyph_batch_handles_ready_ = handle_ok;
                        } else {
                            handle = glyph_atlas_handle(*glyph);
                            handle_ok = handle != nullptr;
                        }
                    }
                    if (!handle_ok) {
                        // The atlas is being rebuilt; keep pixels correct by
                        // flushing the queued short run through the direct A8
                        // path instead of using stale glyph handles.
                        glyph_batch_handles_ready_ = false;
                        flush_glyph_batch(target, view);
                        glyph_batch_color_ = fg;
                        glyph_batch_x0_ = glyph_batch_y0_ = std::numeric_limits<int>::max();
                        glyph_batch_x1_ = glyph_batch_y1_ = std::numeric_limits<int>::min();
                        pixman_image_t* solid = nullptr;
                        if (!((fg >> 24) == 0xff && glyph->mask_bits &&
                              blend_a8_opaque_over_view(view, fg, glyph->mask_bits,
                                  glyph->mask_stride, glyph->width, glyph->height,
                                  gx, gy, glyph->width, glyph->height,
                                  0, 0, target_w, target_h)) &&
                            (solid = get_solid_fill(fg))) {
                            if (solid) pixman_image_composite32(PIXMAN_OP_OVER, solid,
                                glyph->mask.get(), target,
                                0, 0, 0, 0, gx, gy, glyph->width, glyph->height);
                        }
                        continue;
                    }
                    uint32_t bg_argb = 0;
                    bool solid_bg = false;
                    if (glyph_batch_.size() < kMinGlyphBatch - 1 &&
                        !has_images && !has_placeholders && cell.attrs.width == 1) {
                        bg_argb = effective_background(cell, engine);
                        solid_bg = (bg_argb >> 24) == 0xff;
                    }
                    glyph_batch_.push_back(BatchGlyph{
                        gx, gy, glyph->width, glyph->height, y, handle,
                        glyph->mask.get(), glyph->mask_bits, glyph->mask_stride,
                        glyph->atlas_key, bg_argb, solid_bg, false});
                    glyph_batch_x0_ = std::min(glyph_batch_x0_, gx);
                    glyph_batch_y0_ = std::min(glyph_batch_y0_, gy);
                    glyph_batch_x1_ = std::max(glyph_batch_x1_, gx + glyph->width);
                    glyph_batch_y1_ = std::max(glyph_batch_y1_, gy + glyph->height);
                    continue;
                }
            }

            flush_glyph_batch(target, view);
            render_cell_foreground(cell, extra, x, y, cell_w, cell_h,
                metrics, engine, target, view, !has_images && !has_placeholders);
        }
        row.reset_damage();
    }

    // Do not flush at every row boundary: same-colour grayscale glyphs from
    // all dirty rows can share one composite_glyphs call. Colour changes and
    // non-batchable cells already flushed above.
    flush_glyph_batch(target, view);

    if (has_images)
        draw_images(engine, target, cell_w, cell_h, false, -1, damage_out, placeholder_clip.get());
    if (has_placeholders)
        draw_placeholders(engine, target, false, placeholder_clip.get(), cell_w, cell_h, metrics, damage_out);

    if (has_preedit) {
        render_preedit(engine, cell_w, cell_h, metrics, target, damage_out, view);
    } else {
        previous_preedit_row_ = -1;
        previous_preedit_end_col_ = -1;
    }

    previous_cursor_col_ = draw_cursor ? engine.cursor_col() : -1;
    previous_cursor_row_ = draw_cursor ? engine.cursor_row() : -1;
    if (draw_cursor) {
        render_cursor(engine, cell_w, cell_h, target, view);
        if (damage_out) {
            int cursor_col = engine.cursor_col();
            const int cursor_row = engine.cursor_row();
            int cursor_span_w = cell_w;
            if (cursor_col >= 0 && cursor_col < cols && cursor_row >= 0 && cursor_row < rows) {
                if (grid.cell(cursor_col, cursor_row).attrs.width == 0 && cursor_col > 0) --cursor_col;
                const int w = grid.cell(cursor_col, cursor_row).attrs.width;
                if (w == 2 && cursor_col + 1 < cols) cursor_span_w = cell_w * 2;
            }
            damage_out->union_rect(cursor_col * cell_w, cursor_row * cell_h, cursor_span_w, cell_h);
        }
    }

    if (!status_banner_text_.empty()) {
        render_status_banner(engine, cell_w, cell_h, metrics, target, damage_out, view);
    } else {
        previous_banner_row_ = -1;
        previous_banner_end_col_ = -1;
    }
}

bool CpuRenderer::can_direct_scroll(
    const core::TerminalEngine& engine,
    const core::ScrollOp& op,
    pixman_image_t* scroll_source,
    int target_w,
    int target_h
) const noexcept {
    if (!scroll_source || !op.valid() || target_w <= 0 || target_h <= 0) return false;
    if (!preedit_text_.empty() || previous_preedit_row_ >= 0 ||
        !status_banner_text_.empty() || previous_banner_row_ >= 0) return false;
    if (!engine.images().empty() || !engine.kitty_graphics().virtual_placements().empty())
        return false;
    const auto& grid = engine.grid();
    if (op.top < 0 || op.bottom >= grid.rows() || grid.cols() <= 0) return false;
    const int shift = std::abs(op.rows);
    if (shift <= 0 || shift >= op.region_rows()) return false;
    if (pixman_image_get_format(scroll_source) != PIXMAN_a8r8g8b8 ||
        !pixman_image_get_data(scroll_source)) return false;
    return pixman_image_get_width(scroll_source) == target_w &&
           pixman_image_get_height(scroll_source) == target_h;
}

void CpuRenderer::apply_pending_scrolls(
    const core::TerminalEngine& engine,
    core::ScreenGrid& grid,
    pixman_image_t* target,
    int cell_w,
    int cell_h,
    util::PixmanRegion* damage_out,
    pixman_image_t* scroll_source
) {
    grid.take_pending_scrolls(scroll_scratch_);
    if (scroll_scratch_.empty()) return;
    if (grid.cols() <= 0 || cell_h <= 0) { scroll_scratch_.clear(); return; }

    auto repaint_region = [&](const core::ScrollOp& op) {
        for (int y = std::max(0, op.top); y <= std::min(grid.rows() - 1, op.bottom); ++y)
            grid.row(y).mark_all_dirty(grid.cols());
    };
    // All-or-nothing: applying some shifts and repainting others could move
    // pixels that the repaint has not written yet. Validate every shift first;
    // any failure repaints the union of all queued regions instead.
    auto repaint_all = [&] {
        for (const auto& op : scroll_scratch_) repaint_region(op);
        ++stats_.scroll_repaints;
        scroll_scratch_.clear();
    };

    // Pixel memmove cannot move Kitty image layers consistently: an image's
    // bitmap is not part of the grid rows and virtual placeholders are scaled
    // from their full rectangle. Repaint instead of risking torn image layers.
    if (!preedit_text_.empty() || previous_preedit_row_ >= 0 ||
        !status_banner_text_.empty() || previous_banner_row_ >= 0) {
        repaint_all();
        return;
    }
    if (!engine.images().empty() || !engine.kitty_graphics().virtual_placements().empty()) {
        bool intersects = !engine.kitty_graphics().virtual_placements().empty();
        for (const auto& image : engine.images()) {
            if (image.alt_screen != engine.is_alt_screen()) continue;
            for (const auto& op : scroll_scratch_) {
                if (image.row <= op.bottom && image.row + image.rows - 1 >= op.top) {
                    intersects = true;
                    break;
                }
            }
            if (intersects) break;
        }
        if (intersects) {
            repaint_all();
            return;
        }
    }

    uint8_t* base = reinterpret_cast<uint8_t*>(pixman_image_get_data(target));
    const int stride = pixman_image_get_stride(target);
    const int target_height = pixman_image_get_height(target);
    const int target_width = pixman_image_get_width(target);
    const int bpp = std::max(1, static_cast<int>(PIXMAN_FORMAT_BPP(pixman_image_get_format(target)) / 8));
    const size_t row_bytes = static_cast<size_t>(grid.cols() * cell_w) * static_cast<size_t>(bpp);
    if (scroll_mode_ == ScrollMode::Repaint || !base || stride <= 0 ||
        pixman_image_get_format(target) != PIXMAN_a8r8g8b8 ||
        grid.cols() * cell_w > target_width || row_bytes > static_cast<size_t>(stride)) {
        repaint_all();
        return;
    }

    struct Move {
        const core::ScrollOp* op;
        int shift, moved_rows, region_h, moved_px;
    };
    static thread_local std::vector<Move> moves;
    moves.clear();

    for (const auto& op : scroll_scratch_) {
        const int shift = std::abs(op.rows);
        const int moved_rows = op.region_rows() - shift;
        if (!op.valid() || op.top < 0 || op.bottom >= grid.rows() ||
            shift <= 0 || moved_rows <= 0 || (op.bottom + 1) * cell_h > target_height) {
            repaint_all();
            return;
        }
        const int first_dst = op.rows > 0 ? op.top : op.top + shift;
        bool destinations_covered = true;
        for (int y = first_dst; y < first_dst + moved_rows && destinations_covered; ++y) {
            const auto& row = grid.row(y);
            destinations_covered = row.dirty && row.damage_start == 0 && row.damage_end >= grid.cols() - 1;
        }
        if (destinations_covered) {
            ++stats_.scroll_skips;
            repaint_all();
            return;
        }
        if (scroll_mode_ == ScrollMode::Adaptive) {
            long long glyph_cells = 0;
            for (int y = first_dst; y < first_dst + moved_rows; ++y) {
                const auto& row = grid.row(y);
                const int valid = std::min(grid.cols(), row.valid_cols);
                for (int x = 0; x < valid; ++x) {
                    const auto& cell = row.cells[x];
                    if (cell.attrs.width == 0) continue;
                    if (cell.codepoint != U' ' && cell.codepoint != 0) ++glyph_cells;
                }
            }
            if (glyph_cells * 5 <= static_cast<long long>(moved_rows) * grid.cols()) {
                repaint_all();
                return;
            }
        }
        moves.push_back({&op, shift, moved_rows, op.region_rows() * cell_h, moved_rows * cell_h});
    }

    for (const auto& move : moves) {
        const core::ScrollOp& op = *move.op;
        if (scroll_source != nullptr && moves.size() == 1) {
            const bool direct = scroll_source != target &&
                pixman_image_get_format(scroll_source) == PIXMAN_a8r8g8b8 &&
                pixman_image_get_data(scroll_source) != nullptr &&
                pixman_image_get_width(scroll_source) == target_width &&
                pixman_image_get_height(scroll_source) == target_height &&
                pixman_image_get_stride(scroll_source) == stride &&
                row_bytes <= static_cast<size_t>(stride);
            if (!direct) {
                // The caller may already have skipped baseline repair for this
                // scroll region; repaint the whole region instead of moving
                // pixels from an uninitialised target buffer.
                repaint_all();
                return;
            }
            if (previous_cursor_row_ >= 0 && previous_cursor_row_ >= op.top &&
                previous_cursor_row_ <= op.bottom) {
                const int shifted = previous_cursor_row_ - op.rows;
                if (shifted >= op.top && shifted <= op.bottom) {
                    grid.row(shifted).mark_all_dirty(grid.cols());
                    previous_cursor_row_ = shifted;
                } else {
                    previous_cursor_row_ = -1;
                }
            }
            const auto* source = reinterpret_cast<const uint8_t*>(pixman_image_get_data(scroll_source));
            const int first_dst = op.rows > 0 ? op.top : op.top + move.shift;
            const bool contiguous_rows = row_bytes == static_cast<size_t>(stride);
            for (int y = first_dst; y < first_dst + move.moved_rows; ++y) {
                const auto& row = grid.row(y);
                if (row.dirty && row.damage_start == 0 && row.damage_end >= grid.cols() - 1)
                    continue;
                const int src_y = y + op.rows;
                const size_t dst_offset = static_cast<size_t>(y * cell_h) * stride;
                const size_t src_offset = static_cast<size_t>(src_y * cell_h) * stride;
                if (contiguous_rows) {
                    std::memcpy(base + dst_offset, source + src_offset,
                        static_cast<size_t>(cell_h) * row_bytes);
                } else {
                    for (int py = 0; py < cell_h; ++py) {
                        std::memcpy(base + dst_offset + static_cast<size_t>(py) * stride,
                            source + src_offset + static_cast<size_t>(py) * stride,
                            row_bytes);
                    }
                }
            }
            if (damage_out) damage_out->union_rect(0, op.top * cell_h, target_width, move.region_h);
            ++stats_.scroll_moves;
            stats_.scrolled_rows += move.shift;
            continue;
        }
        if (row_bytes == static_cast<size_t>(stride)) {
            const size_t bytes = static_cast<size_t>(move.moved_px) * static_cast<size_t>(stride);
            if (op.rows > 0) {
                std::memmove(base + static_cast<size_t>(op.top * cell_h) * stride,
                             base + static_cast<size_t>((op.top + move.shift) * cell_h) * stride,
                             bytes);
            } else {
                std::memmove(base + static_cast<size_t>((op.top + move.shift) * cell_h) * stride,
                             base + static_cast<size_t>(op.top * cell_h) * stride,
                             bytes);
            }
        } else if (op.rows > 0) {
            const int dst_y0 = op.top * cell_h;
            const int src_y0 = (op.top + move.shift) * cell_h;
            for (int y = 0; y < move.moved_px; ++y) {
                std::memmove(base + static_cast<size_t>(dst_y0 + y) * stride,
                             base + static_cast<size_t>(src_y0 + y) * stride,
                             row_bytes);
            }
        } else {
            const int dst_y0 = (op.top + move.shift) * cell_h;
            const int src_y0 = op.top * cell_h;
            for (int y = move.moved_px - 1; y >= 0; --y) {
                std::memmove(base + static_cast<size_t>(dst_y0 + y) * stride,
                             base + static_cast<size_t>(src_y0 + y) * stride,
                             row_bytes);
            }
        }

        // The cursor's previous pixels moved with its row; repaint the row that
        // now carries them before the new cursor position is drawn.
        if (previous_cursor_row_ >= 0 && previous_cursor_row_ >= op.top && previous_cursor_row_ <= op.bottom) {
            const int shifted = previous_cursor_row_ - op.rows;
            if (shifted >= op.top && shifted <= op.bottom) {
                grid.row(shifted).mark_all_dirty(grid.cols());
                previous_cursor_row_ = shifted;
            } else {
                previous_cursor_row_ = -1;
            }
        }

        if (damage_out) damage_out->union_rect(0, op.top * cell_h, target_width, move.region_h);
        ++stats_.scroll_moves;
        stats_.scrolled_rows += move.shift;
    }
    scroll_scratch_.clear();
}

uint32_t CpuRenderer::effective_background(
    const core::Cell& cell, const core::TerminalEngine& engine
) const noexcept {
    // SGR inverse (or DECSCNM) swaps fg/bg and makes the swapped background
    // opaque; dim only affects the foreground.
    const bool inv = cell.attrs.inverse ^ engine.reverse_video();
    const uint32_t bg_argb = resolve_color(inv ? cell.fg : cell.bg, engine, !inv);
    return inv ? (bg_argb | 0xff000000) : bg_argb;
}

void CpuRenderer::draw_row_backgrounds(
    const core::ScreenGrid& grid,
    int row,
    int start_col,
    int end_col,
    int cell_w,
    int cell_h,
    const core::TerminalEngine& engine,
    pixman_image_t* target,
    const TargetView& view
) {
    const auto& r = grid.row(row);
    const auto& cells = r.cells;
    int run_px = 0, run_width = 0;
    uint32_t run_color = 0;
    bool run_open = false;

    uint32_t* dst_data = view.data;
    const int dst_stride = view.stride_px;
    const int dst_w = view.width;
    const int dst_h = view.height;
    const bool direct_fill = view.valid;

    auto flush = [&] {
        if (!run_open) return;
        if (direct_fill && (run_color >> 24) == 0xff) {
            const int x0 = std::max(0, run_px);
            const int x1 = std::min(dst_w, run_px + run_width);
            const int y0 = std::max(0, row * cell_h);
            const int y1 = std::min(dst_h, (row + 1) * cell_h);
            for (int y = y0; y < y1; ++y)
                std::fill_n(dst_data + static_cast<size_t>(y) * dst_stride + x0,
                    static_cast<size_t>(std::max(0, x1 - x0)), run_color);
        } else {
            const pixman_color_t pcol = to_pixman_color(run_color);
            const pixman_rectangle16_t rect = {
                static_cast<int16_t>(run_px), static_cast<int16_t>(row * cell_h),
                static_cast<uint16_t>(run_width), static_cast<uint16_t>(cell_h)
            };
            pixman_image_fill_rectangles(PIXMAN_OP_SRC, target, &pcol, 1, &rect);
        }
        run_open = false;
    };
    auto add_run = [&](int px, int span_w, uint32_t bg) {
        if (run_open && bg == run_color && px == run_px + run_width) {
            run_width += span_w;
            return;
        }
        flush();
        run_open = true;
        run_color = bg;
        run_px = px;
        run_width = span_w;
    };

    const int valid_end = std::min(end_col, r.valid_cols - 1);
    for (int x = start_col; x <= valid_end; ++x) {
        const auto& cell = cells[static_cast<size_t>(x)];
        if (cell.attrs.width == 0) continue; // Span of the preceding leader cell.
        const int px = x * cell_w;
        const int span_w = cell_w * (cell.attrs.width > 1 ? cell.attrs.width : 1);
        add_run(px, span_w, effective_background(cell, engine));
    }
    const int tail_start = std::max(start_col, r.valid_cols);
    if (tail_start <= end_col) {
        add_run(tail_start * cell_w, (end_col - tail_start + 1) * cell_w,
            effective_background(r.blank_cell, engine));
    }
    flush();
}

CpuRenderer::~CpuRenderer() {
    if (glyph_atlas_) pixman_glyph_cache_destroy(glyph_atlas_);
}

void CpuRenderer::reset_glyph_atlas() noexcept {
    if (glyph_atlas_) {
        pixman_glyph_cache_destroy(glyph_atlas_);
        glyph_atlas_ = nullptr;
    }
    atlas_generation_ = next_atlas_generation();
    atlas_entries_ = 0;
}

uint32_t CpuRenderer::resolve_foreground(
    const core::Cell& cell, const core::TerminalEngine& engine
) const noexcept {
    const bool inv = cell.attrs.inverse ^ engine.reverse_video();
    uint32_t fg_argb = inv
        ? (resolve_color(cell.bg, engine, true) | 0xff000000)
        : resolve_color(cell.fg, engine, false);
    if (cell.attrs.dim) {
        const uint8_t a = (fg_argb >> 24) & 0xFF;
        const uint8_t r = ((fg_argb >> 16) & 0xFF) * 2 / 3;
        const uint8_t g = ((fg_argb >> 8) & 0xFF) * 2 / 3;
        const uint8_t b = (fg_argb & 0xFF) * 2 / 3;
        fg_argb = (static_cast<uint32_t>(a) << 24) | (static_cast<uint32_t>(r) << 16) |
                  (static_cast<uint32_t>(g) << 8) | b;
    }
    return fg_argb;
}

pixman_image_t* CpuRenderer::get_solid_fill(uint32_t argb) {
    if ((argb >> 24) == 0xff) {
        if (!opaque_solid_src_.valid()) {
            opaque_solid_src_.reset(pixman_image_create_bits_no_clear(
                PIXMAN_x8r8g8b8, 1, 1, &opaque_solid_pixel_, 4));
            if (!opaque_solid_src_.valid()) return nullptr;
            pixman_image_set_repeat(opaque_solid_src_.get(), PIXMAN_REPEAT_NORMAL);
        }
        opaque_solid_pixel_ = argb;
        return opaque_solid_src_.get();
    }
    if (!dynamic_solid_src_.valid()) {
        dynamic_solid_src_.reset(pixman_image_create_bits_no_clear(
            PIXMAN_a8r8g8b8, 1, 1, &dynamic_solid_pixel_, 4));
        if (!dynamic_solid_src_.valid()) return nullptr;
        pixman_image_set_repeat(dynamic_solid_src_.get(), PIXMAN_REPEAT_NORMAL);
    }
    const pixman_color_t color = to_pixman_color(argb);
    dynamic_solid_pixel_ = (static_cast<uint32_t>(color.alpha >> 8) << 24) |
        (static_cast<uint32_t>(color.red >> 8) << 16) |
        (static_cast<uint32_t>(color.green >> 8) << 8) |
        static_cast<uint32_t>(color.blue >> 8);
    return dynamic_solid_src_.get();
}

const void* CpuRenderer::glyph_atlas_handle_mask(pixman_image_t* mask, uint64_t key) {
    if (!mask) return nullptr;
    if (!glyph_atlas_) {
        glyph_atlas_ = pixman_glyph_cache_create();
        if (!glyph_atlas_) return nullptr;
        atlas_generation_ = next_atlas_generation();
        atlas_entries_ = 0;
    }
    void* cache_key = atlas_key_ptr(key);
    if (const void* existing = pixman_glyph_cache_lookup(glyph_atlas_, cache_key, cache_key))
        return existing;
    if (atlas_entries_ >= 8192) {
        // Pixman's internal glyph cache evicts and frees entries above 8192 on thaw;
        // rebuild and invalidate all embedded handles by generation before hitting it.
        pixman_glyph_cache_destroy(glyph_atlas_);
        glyph_atlas_ = pixman_glyph_cache_create();
        if (!glyph_atlas_) return nullptr;
        atlas_generation_ = next_atlas_generation();
        atlas_entries_ = 0;
    }
    pixman_glyph_cache_freeze(glyph_atlas_);
    const void* handle = pixman_glyph_cache_insert(
        glyph_atlas_, cache_key, cache_key, 0, 0, mask);
    pixman_glyph_cache_thaw(glyph_atlas_);
    if (handle) ++atlas_entries_;
    return handle;
}

const void* CpuRenderer::glyph_atlas_handle(const CachedGlyph& glyph) {
    auto& mutable_glyph = const_cast<CachedGlyph&>(glyph);
    pixman_image_t* mask = glyph.mask.get();
    if (!mask) return nullptr;
    if (glyph_atlas_ && glyph.atlas_generation == atlas_generation_ && glyph.atlas_handle)
        return glyph.atlas_handle;
    const void* handle = glyph_atlas_handle_mask(mask, glyph.atlas_key);
    if (handle) {
        mutable_glyph.atlas_handle = handle;
        mutable_glyph.atlas_generation = atlas_generation_;
    }
    return handle;
}

void CpuRenderer::retain_batch_masks() {
    for (auto& glyph : glyph_batch_) {
        if (glyph.mask && !glyph.mask_ref) {
            glyph.mask_ref = true;
            pixman_image_ref(glyph.mask);
        }
    }
}

void CpuRenderer::flush_glyph_batch(pixman_image_t* target, const TargetView& view) {
    if (glyph_batch_.empty()) return;
    // Short runs (interleaved with box glyphs or decorations) are cheaper as
    // plain per-glyph composites; the atlas only pays off for longer runs.
    pixman_image_t* batch_solid = nullptr;
    const bool use_atlas = glyph_batch_.size() >= kMinGlyphBatch &&
        glyph_batch_handles_ready_ && glyph_atlas_ &&
        glyph_batch_x1_ > glyph_batch_x0_ && glyph_batch_y1_ > glyph_batch_y0_;
    if (use_atlas) batch_solid = get_solid_fill(glyph_batch_color_);
    if (use_atlas && batch_solid) {
        // Glyphs arrive in screen-row order. Keep cross-row batching, but cap
        // each composite's vertical span: Pixman's cost includes the bounding
        // rectangle, and a full-height batch is slower than small bands.
        size_t begin = 0;
        while (begin < glyph_batch_.size()) {
            const int band_row = glyph_batch_[begin].row;
            size_t end = begin + 1;
            while (end < glyph_batch_.size() && glyph_batch_[end].row == band_row) ++end;
            int x0 = std::numeric_limits<int>::max(), y0 = std::numeric_limits<int>::max();
            int x1 = std::numeric_limits<int>::min(), y1 = std::numeric_limits<int>::min();
            for (size_t i = begin; i < end; ++i) {
                const auto& glyph = glyph_batch_[i];
                x0 = std::min(x0, glyph.x);
                y0 = std::min(y0, glyph.y);
                x1 = std::max(x1, glyph.x + glyph.width);
                y1 = std::max(y1, glyph.y + glyph.height);
            }
            if (x1 > x0 && y1 > y0 && glyph_atlas_) {
                glyph_write_.clear();
                glyph_write_.reserve(end - begin);
                for (size_t i = begin; i < end; ++i)
                    glyph_write_.push_back(pixman_glyph_t{
                        glyph_batch_[i].x - x0, glyph_batch_[i].y - y0, glyph_batch_[i].handle});
                pixman_composite_glyphs(PIXMAN_OP_OVER, batch_solid, target, PIXMAN_a8,
                    0, 0, 0, 0, x0, y0, x1 - x0, y1 - y0,
                    glyph_atlas_, static_cast<int>(glyph_write_.size()), glyph_write_.data());
            }
            begin = end;
        }
    } else {
        const bool direct = (glyph_batch_color_ >> 24) == 0xff;
        for (const auto& glyph : glyph_batch_) {
            if (!glyph.mask) continue;
            if (direct && glyph.mask_bits && view.valid) {
                if (glyph.solid_bg) {
                    if (blend_a8_opaque_over_solid_bg(view, glyph_batch_color_, glyph.bg_argb,
                            glyph.mask_bits, glyph.mask_stride, glyph.width, glyph.height,
                            glyph.x, glyph.y)) {
                        continue;
                    }
                } else if (blend_a8_opaque_over_view(view, glyph_batch_color_,
                        glyph.mask_bits, glyph.mask_stride, glyph.width, glyph.height,
                        glyph.x, glyph.y, glyph.width, glyph.height,
                        0, 0, view.width, view.height)) {
                    continue;
                }
            }
            if (!batch_solid) batch_solid = get_solid_fill(glyph_batch_color_);
            if (batch_solid) {
                pixman_image_composite32(PIXMAN_OP_OVER, batch_solid, glyph.mask, target,
                    0, 0, 0, 0, glyph.x, glyph.y, glyph.width, glyph.height);
            }
        }
    }
    for (auto& glyph : glyph_batch_) {
        if (glyph.mask_ref) {
            glyph.mask_ref = false;
            pixman_image_unref(glyph.mask);
        }
    }
    glyph_batch_.clear();
    glyph_batch_handles_ready_ = false;
}

CpuRenderer::PlaceholderScaleEntry* CpuRenderer::find_placeholder_scale(
    uint32_t image_id, uint64_t serial,
    int src_x, int src_y, int src_w, int src_h, int dst_w, int dst_h
) {
    for (auto& entry : placeholder_scale_cache_) {
        if (!entry.matches(image_id, serial, src_x, src_y, src_w, src_h, dst_w, dst_h)) continue;
        entry.tick = ++placeholder_scale_cache_tick_;
        return &entry;
    }
    return nullptr;
}

void CpuRenderer::evict_placeholder_scales() {
    while (placeholder_scale_cache_.size() > kPlaceholderScaleCacheEntries ||
           (placeholder_scale_cache_bytes_ > kPlaceholderScaleCacheBytes &&
            placeholder_scale_cache_.size() > 1)) {
        auto oldest = placeholder_scale_cache_.begin();
        for (auto it = std::next(placeholder_scale_cache_.begin());
             it != placeholder_scale_cache_.end(); ++it) {
            if (it->tick < oldest->tick) oldest = it;
        }
        placeholder_scale_cache_bytes_ -= oldest->bytes;
        placeholder_scale_cache_.erase(oldest);
    }
}

pixman_image_t* CpuRenderer::store_placeholder_scale(
    uint32_t image_id, uint64_t serial,
    int src_x, int src_y, int src_w, int src_h, int dst_w, int dst_h,
    util::PixmanImage image
) {
    if (!image.valid()) return nullptr;
    PlaceholderScaleEntry entry{
        .image = std::move(image),
        .image_id = image_id,
        .serial = serial,
        .src_x = src_x, .src_y = src_y, .src_w = src_w, .src_h = src_h,
        .dst_w = dst_w, .dst_h = dst_h,
        .tick = ++placeholder_scale_cache_tick_,
    };
    entry.bytes = static_cast<size_t>(entry.image.height()) * static_cast<size_t>(entry.image.stride());
    placeholder_scale_cache_bytes_ += entry.bytes;
    placeholder_scale_cache_.push_back(std::move(entry));
    evict_placeholder_scales();
    for (auto& cached : placeholder_scale_cache_) {
        if (cached.matches(image_id, serial, src_x, src_y, src_w, src_h, dst_w, dst_h))
            return cached.image.get();
    }
    return nullptr;
}

void CpuRenderer::blit_image(
    pixman_image_t* target,
    pixman_image_t* source,
    int dx, int dy, int dw, int dh,
    const pixman_region32_t* clip,
    util::PixmanRegion* damage_out,
    int src_x, int src_y, int src_w, int src_h,
    const core::PlacedImage* placed,
    uint32_t cache_image_id, uint64_t cache_serial
) {
    if (!target || !source || dw <= 0 || dh <= 0) return;
    const int image_w = pixman_image_get_width(source);
    const int image_h = pixman_image_get_height(source);
    if (image_w <= 0 || image_h <= 0) return;
    if (src_w <= 0) src_w = image_w;
    if (src_h <= 0) src_h = image_h;
    src_x = std::clamp(src_x, 0, std::max(0, image_w - 1));
    src_y = std::clamp(src_y, 0, std::max(0, image_h - 1));
    src_w = std::clamp(src_w, 1, image_w - src_x);
    src_h = std::clamp(src_h, 1, image_h - src_y);

    // Build a zero-copy subimage for the crop. Sampling the full image with a
    // translated transform would let bilinear filtering bleed in pixels just
    // outside the requested source rectangle.
    pixman_image_t* view = source;
    bool owns_view = false;
    if (src_x != 0 || src_y != 0 || src_w != image_w || src_h != image_h) {
        const int stride = pixman_image_get_stride(source);
        auto* pixels = reinterpret_cast<uint8_t*>(pixman_image_get_data(source)) +
            static_cast<size_t>(src_y) * stride + src_x * 4;
        view = pixman_image_create_bits_no_clear(pixman_image_get_format(source),
            src_w, src_h, reinterpret_cast<uint32_t*>(pixels), stride);
        if (!view) return;
        owns_view = true;
    }

    pixman_image_t* draw_source = view;
    pixman_image_t* scaled = nullptr;
    bool cache_hit = false;
    if (src_w != dw || src_h != dh) {
        if (placed) {
            cache_hit = placed->cache_source == source &&
                placed->cache_src_x == src_x && placed->cache_src_y == src_y &&
                placed->cache_src_w == src_w && placed->cache_src_h == src_h &&
                placed->cache_dst_w == dw && placed->cache_dst_h == dh &&
                placed->scaled_cache.valid();
            if (cache_hit) draw_source = placed->scaled_cache.get();
        } else if (cache_serial != 0) {
            if (auto* entry = find_placeholder_scale(
                    cache_image_id, cache_serial, src_x, src_y, src_w, src_h, dw, dh)) {
                cache_hit = true;
                draw_source = entry->image.get();
                ++stats_.placeholder_cache_hits;
            }
        }
        if (!cache_hit) {
            auto* scaled_image = pixman_image_create_bits(PIXMAN_a8r8g8b8, dw, dh, nullptr, 0);
            if (!scaled_image) { if (owns_view) pixman_image_unref(view); return; }
            scaled = scaled_image;
            pixman_transform_t transform;
            pixman_transform_init_identity(&transform);
            transform.matrix[0][0] = pixman_double_to_fixed(static_cast<double>(src_w) / dw);
            transform.matrix[1][1] = pixman_double_to_fixed(static_cast<double>(src_h) / dh);
            pixman_image_set_transform(view, &transform);
            pixman_image_set_filter(view, PIXMAN_FILTER_BILINEAR, nullptr, 0);
            pixman_image_set_repeat(view, PIXMAN_REPEAT_PAD);
            pixman_image_composite32(PIXMAN_OP_SRC, view, nullptr, scaled,
                0, 0, 0, 0, 0, 0, dw, dh);
            pixman_image_set_transform(view, nullptr);
            pixman_image_set_filter(view, PIXMAN_FILTER_NEAREST, nullptr, 0);
            pixman_image_set_repeat(view, PIXMAN_REPEAT_NONE);
            if (placed) {
                placed->scaled_cache.reset(scaled);
                scaled = nullptr; // Owned by placed->scaled_cache now.
                placed->cache_source = source;
                placed->cache_src_x = src_x; placed->cache_src_y = src_y;
                placed->cache_src_w = src_w; placed->cache_src_h = src_h;
                placed->cache_dst_w = dw; placed->cache_dst_h = dh;
                draw_source = placed->scaled_cache.get();
            } else if (cache_serial != 0) {
                ++stats_.placeholder_scales;
                draw_source = store_placeholder_scale(cache_image_id, cache_serial,
                    src_x, src_y, src_w, src_h, dw, dh, util::PixmanImage(scaled));
                scaled = nullptr; // Owned by the renderer cache now.
                if (!draw_source) { if (owns_view) pixman_image_unref(view); return; }
            } else {
                draw_source = scaled;
            }
        }
    }

    if (clip) pixman_image_set_clip_region32(target, const_cast<pixman_region32_t*>(clip));
    pixman_image_composite32(PIXMAN_OP_OVER, draw_source, nullptr, target,
        0, 0, 0, 0, dx, dy, dw, dh);
    if (clip) pixman_image_set_clip_region32(target, nullptr);

    if (damage_out) {
        int x0 = dx, y0 = dy, x1 = dx + dw, y1 = dy + dh;
        if (clip) {
            const auto* extents = pixman_region32_extents(const_cast<pixman_region32_t*>(clip));
            x0 = std::max(x0, extents->x1);
            y0 = std::max(y0, extents->y1);
            x1 = std::min(x1, extents->x2);
            y1 = std::min(y1, extents->y2);
        }
        if (x1 > x0 && y1 > y0)
            damage_out->union_rect(x0, y0, static_cast<unsigned>(x1 - x0), static_cast<unsigned>(y1 - y0));
    }
    if (scaled) pixman_image_unref(scaled);
    if (owns_view) pixman_image_unref(view);
}

void CpuRenderer::draw_placeholders(
    const core::TerminalEngine& engine,
    pixman_image_t* target,
    bool below_text,
    const pixman_region32_t* clip,
    int cell_w,
    int cell_h,
    const FontMetrics& metrics,
    util::PixmanRegion* damage_out
) {
    (void)metrics;
    if (engine.kitty_graphics().virtual_placements().empty() || cell_w <= 0 || cell_h <= 0) return;
    if (clip && !pixman_region32_not_empty(const_cast<pixman_region32_t*>(clip))) return;
    const auto& grid = engine.grid();
    const auto& virtuals = engine.kitty_graphics().virtual_placements();
    const int rows = grid.rows(), cols = grid.cols();
    const int target_w = pixman_image_get_width(target);
    const int target_h = pixman_image_get_height(target);

    auto has_virtual_for = [&](uint32_t image_id) {
        for (const auto& vp : virtuals) {
            if (vp.image_id == image_id && ((vp.z_index < 0) == below_text)) return true;
        }
        return false;
    };
    // placement_id == 0 is the normal path inside tmux, where nvim cannot
    // advertise SGR 58. Match the visible bbox to the placement that most
    // likely produced it: exact size first, then a matching right edge (bottom
    // clipped), then a matching bottom edge (right clipped), then the largest
    // placement that still contains the visible span. A fully clipped group
    // falls back to the first placement of the image, matching the old behavior.
    auto select_virtual_for = [&](uint32_t image_id, int span_cols, int span_rows)
        -> const core::KittyVirtualPlacement* {
        const core::KittyVirtualPlacement* exact = nullptr;
        const core::KittyVirtualPlacement* cols_exact = nullptr;
        const core::KittyVirtualPlacement* rows_exact = nullptr;
        const core::KittyVirtualPlacement* contained = nullptr;
        const core::KittyVirtualPlacement* any = nullptr;
        int cols_exact_rows = 0;
        int rows_exact_cols = 0;
        int64_t contained_area = 0;
        for (const auto& vp : virtuals) {
            if (vp.image_id != image_id || ((vp.z_index < 0) != below_text)) continue;
            if (!any) any = &vp;
            if (vp.cols <= 0 || vp.rows <= 0) continue;
            if (vp.cols == span_cols && vp.rows == span_rows) {
                exact = &vp;
                break;
            }
            if (vp.cols == span_cols && vp.rows > span_rows) {
                if (!cols_exact || vp.rows > cols_exact_rows) {
                    cols_exact = &vp;
                    cols_exact_rows = vp.rows;
                }
                continue;
            }
            if (vp.rows == span_rows && vp.cols > span_cols) {
                if (!rows_exact || vp.cols > rows_exact_cols) {
                    rows_exact = &vp;
                    rows_exact_cols = vp.cols;
                }
                continue;
            }
            if (span_cols <= vp.cols && span_rows <= vp.rows) {
                const int64_t area = static_cast<int64_t>(vp.cols) * vp.rows;
                if (!contained || area > contained_area) {
                    contained = &vp;
                    contained_area = area;
                }
            }
        }
        if (exact) return exact;
        if (cols_exact) return cols_exact;
        if (rows_exact) return rows_exact;
        return contained ? contained : any;
    };

    placeholder_cells_.assign(static_cast<size_t>(rows) * cols, PlaceholderCell{});
    placeholder_groups_.clear();
    placeholder_parent_.assign(placeholder_cells_.size(), -1);
    placeholder_group_of_.assign(placeholder_cells_.size(), -1);

    auto index = [cols](int row, int col) { return static_cast<size_t>(row) * cols + col; };
    auto find_root = [&](int value) {
        int root = value;
        while (placeholder_parent_[static_cast<size_t>(root)] != root)
            root = placeholder_parent_[static_cast<size_t>(root)];
        while (placeholder_parent_[static_cast<size_t>(value)] != root) {
            const int next = placeholder_parent_[static_cast<size_t>(value)];
            placeholder_parent_[static_cast<size_t>(value)] = root;
            value = next;
        }
        return root;
    };
    auto unite_roots = [&](int ra, int rb) {
        if (ra == rb) return ra;
        const int ga = placeholder_group_of_[static_cast<size_t>(ra)];
        const int gb = placeholder_group_of_[static_cast<size_t>(rb)];
        if (ga >= 0 && gb >= 0 && ga != gb) {
            auto& a = placeholder_groups_[static_cast<size_t>(ga)];
            auto& b = placeholder_groups_[static_cast<size_t>(gb)];
            a.max_image_col = std::max(a.max_image_col, b.max_image_col);
            a.max_image_row = std::max(a.max_image_row, b.max_image_row);
            b.active = false;
        }
        placeholder_parent_[static_cast<size_t>(rb)] = ra;
        return ra;
    };
    auto compatible = [](const PlaceholderCell& a, const PlaceholderCell& b, bool horizontal) {
        if (!a.valid || !b.valid || a.image_id != b.image_id || a.placement_id != b.placement_id) return false;
        return horizontal
            ? a.image_row == b.image_row && a.image_col + 1 == b.image_col
            : a.image_col == b.image_col && a.image_row + 1 == b.image_row;
    };

    struct Previous {
        bool valid{false};
        uint32_t fg{0}, underline{0};
        int row{0}, col{0}, msb{0};
    } previous;

    for (int row = 0; row < rows; ++row) {
        previous = Previous{};
        for (int col = 0; col < cols; ++col) {
            const auto& cell = grid.cell(col, row);
            const core::CellExtra extra = grid.get_cell_extra(cell.extra_idx);
            const auto at = index(row, col);
            if (cell.codepoint != 0x10EEEE) {
                previous.valid = false;
                continue;
            }
            uint32_t image_id = 0;
            if (cell.fg.is_indexed()) image_id = cell.fg.index();
            else if (cell.fg.is_rgb()) {
                image_id = (static_cast<uint32_t>(cell.fg.r()) << 16) |
                    (static_cast<uint32_t>(cell.fg.g()) << 8) | cell.fg.b();
            } else {
                previous.valid = false;
                continue;
            }
            uint32_t placement_id = 0;
            if (extra.underline_color.is_indexed()) placement_id = extra.underline_color.index();
            else if (extra.underline_color.is_rgb()) {
                placement_id = (static_cast<uint32_t>(extra.underline_color.r()) << 16) |
                    (static_cast<uint32_t>(extra.underline_color.g()) << 8) | extra.underline_color.b();
            }

            int values[3] = {0, 0, 0};
            int count = 0;
            for (const char32_t mark : grid.get_combining_codepoints(extra.combining_idx)) {
                const int number = core::placeholder_number(mark);
                if (number < 0 || count == 3) break;
                values[count++] = number;
            }
            int image_row = values[0], image_col = values[1], msb = values[2];
            const uint32_t fg_value = cell.fg.value, underline_value = extra.underline_color.value;
            if (count == 0 && previous.valid && previous.fg == fg_value &&
                previous.underline == underline_value) {
                image_row = previous.row; image_col = previous.col + 1; msb = previous.msb;
            } else if (count == 1 && previous.valid && previous.row == image_row &&
                       previous.fg == fg_value && previous.underline == underline_value) {
                image_col = previous.col + 1; msb = previous.msb;
            } else if (count == 2 && previous.valid && previous.row == image_row &&
                       previous.fg == fg_value && previous.underline == underline_value &&
                       previous.col + 1 == image_col) {
                msb = previous.msb;
            }
            image_id |= static_cast<uint32_t>(msb) << 24;
            previous = Previous{true, fg_value, underline_value, image_row, image_col, msb};

            const auto* vp = placement_id != 0
                ? engine.kitty_graphics().find_virtual_placement(image_id, placement_id)
                : nullptr;
            if (placement_id != 0) {
                if (!vp || (vp->z_index < 0) != below_text ||
                    !engine.kitty_graphics().get_image(image_id)) continue;
            } else if (!has_virtual_for(image_id) ||
                       !engine.kitty_graphics().get_image(image_id)) {
                continue;
            }
            PlaceholderCell current{true, image_id, placement_id, image_row, image_col};
            placeholder_cells_[at] = current;

            int root = -1;
            if (col > 0 && placeholder_parent_[index(row, col - 1)] >= 0 &&
                compatible(placeholder_cells_[index(row, col - 1)], current, true)) {
                root = find_root(index(row, col - 1));
            }
            if (row > 0 && placeholder_parent_[index(row - 1, col)] >= 0 &&
                compatible(placeholder_cells_[index(row - 1, col)], current, false)) {
                const int up_root = find_root(index(row - 1, col));
                root = root < 0 ? up_root : unite_roots(root, up_root);
            }
            if (root < 0) {
                root = static_cast<int>(at);
                placeholder_parent_[at] = root;
                placeholder_group_of_[at] = static_cast<int>(placeholder_groups_.size());
                placeholder_groups_.push_back(PlaceholderGroup{
                    true, image_id, placement_id, col - image_col, row - image_row,
                    image_col, image_row});
            } else {
                placeholder_parent_[at] = root;
            }
            const int group_idx = placeholder_group_of_[static_cast<size_t>(root)];
            if (group_idx >= 0) {
                auto& group = placeholder_groups_[static_cast<size_t>(group_idx)];
                group.max_image_col = std::max(group.max_image_col, image_col);
                group.max_image_row = std::max(group.max_image_row, image_row);
            }
        }
    }

    placeholder_boxes_.resize(placeholder_groups_.size());
    for (auto& boxes : placeholder_boxes_) boxes.clear();
    for (int row = 0; row < rows; ++row) {
        int run_group = -1;
        int run_start = 0;
        for (int col = 0; col <= cols; ++col) {
            int g = -1;
            if (col < cols) {
                const auto at = index(row, col);
                if (placeholder_cells_[at].valid) {
                    g = placeholder_group_of_[static_cast<size_t>(find_root(static_cast<int>(at)))];
                }
            }
            if (g != run_group) {
                if (run_group >= 0) {
                    placeholder_boxes_[static_cast<size_t>(run_group)].push_back(pixman_box32_t{
                        run_start * cell_w, row * cell_h, col * cell_w, (row + 1) * cell_h});
                }
                run_group = g;
                run_start = col;
            }
        }
    }

    for (size_t g = 0; g < placeholder_groups_.size(); ++g) {
        const auto& group = placeholder_groups_[g];
        if (!group.active || placeholder_boxes_[g].empty()) continue;
        const auto* image = engine.kitty_graphics().get_image(group.image_id);
        const auto* vp = group.placement_id != 0
            ? engine.kitty_graphics().find_virtual_placement(group.image_id, group.placement_id)
            : select_virtual_for(group.image_id, group.max_image_col + 1, group.max_image_row + 1);
        if (!image || !image->image.valid() || !vp ||
            (vp->z_index < 0) != below_text) continue;
        const int image_w = image->image.width(), image_h = image->image.height();
        if (image_w <= 0 || image_h <= 0) continue;
        const int eff_x = std::clamp(vp->src_x, 0, std::max(0, image_w - 1));
        const int eff_y = std::clamp(vp->src_y, 0, std::max(0, image_h - 1));
        const int src_w = vp->src_w > 0 ? std::clamp(vp->src_w, 1, image_w - eff_x) : (image_w - eff_x);
        const int src_h = vp->src_h > 0 ? std::clamp(vp->src_h, 1, image_h - eff_y) : (image_h - eff_y);
        if (src_w <= 0 || src_h <= 0) continue;
        const int vp_cols = vp->cols > 0 ? vp->cols : std::max(1, (src_w + cell_w - 1) / cell_w);
        const int vp_rows = vp->rows > 0 ? vp->rows : std::max(1, (src_h + cell_h - 1) / cell_h);
        const double fit = std::min(static_cast<double>(vp_cols * cell_w) / src_w,
                                    static_cast<double>(vp_rows * cell_h) / src_h);
        const int draw_w = std::max(1, static_cast<int>(src_w * fit));
        const int draw_h = std::max(1, static_cast<int>(src_h * fit));

        const int origin_x = group.origin_col * cell_w;
        const int origin_y = group.origin_row * cell_h;
        const int bx0 = std::max(0, origin_x);
        const int by0 = std::max(0, origin_y);
        const int bx1 = std::min(target_w, origin_x + draw_w);
        const int by1 = std::min(target_h, origin_y + draw_h);
        if (bx1 <= bx0 || by1 <= by0) continue;

        pixman_region32_t render_clip;
        pixman_region32_init_rects(&render_clip, placeholder_boxes_[g].data(),
            static_cast<int>(placeholder_boxes_[g].size()));
        pixman_region32_t bounds_clip;
        pixman_region32_init_rect(&bounds_clip, bx0, by0,
            static_cast<unsigned>(bx1 - bx0), static_cast<unsigned>(by1 - by0));
        pixman_region32_intersect(&render_clip, &render_clip, &bounds_clip);
        pixman_region32_fini(&bounds_clip);
        if (clip) {
            pixman_region32_intersect(&render_clip, &render_clip,
                const_cast<pixman_region32_t*>(clip));
        }
        if (pixman_region32_not_empty(&render_clip)) {
            blit_image(target, image->image.get(), origin_x, origin_y, draw_w, draw_h,
                &render_clip, damage_out, vp->src_x, vp->src_y, vp->src_w, vp->src_h,
                nullptr, image->id, image->serial);
        }
        pixman_region32_fini(&render_clip);
    }
}

void CpuRenderer::draw_images(
    const core::TerminalEngine& engine,
    pixman_image_t* target,
    int cell_w,
    int cell_h,
    bool below_text,
    int row,
    util::PixmanRegion* damage_out,
    const pixman_region32_t* clip
) {
    if (cell_w <= 0 || cell_h <= 0) return;
    if (clip && !pixman_region32_not_empty(const_cast<pixman_region32_t*>(clip))) return;
    const int target_w = pixman_image_get_width(target);
    const int target_h = pixman_image_get_height(target);
    const int band_top = row >= 0 ? row * cell_h : 0;
    const int band_bottom = row >= 0 ? std::min(target_h, (row + 1) * cell_h) : target_h;
    if (band_bottom <= band_top) return;

    for (const auto& placed : engine.images()) {
        if (placed.alt_screen != engine.is_alt_screen()) continue;
        if ((placed.z_index < 0) != below_text) continue;
        const int src_w = placed.image.width();
        const int src_h = placed.image.height();
        const int dst_w = placed.draw_w > 0 ? placed.draw_w : placed.cols * cell_w;
        const int dst_h = placed.draw_h > 0 ? placed.draw_h : placed.rows * cell_h;
        if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) continue;

        const int dx = placed.col * cell_w + placed.x_offset;
        const int dy = placed.row * cell_h + placed.y_offset;
        int eff_top = std::max(band_top, placed.clip_top_row * cell_h);
        int eff_bottom = placed.clip_bottom_row >= 0
            ? std::min(band_bottom, (placed.clip_bottom_row + 1) * cell_h)
            : band_bottom;
        const int x0 = std::max(0, dx), y0 = std::max(eff_top, dy);
        const int x1 = std::min(target_w, dx + dst_w), y1 = std::min(eff_bottom, dy + dst_h);
        if (x1 <= x0 || y1 <= y0) continue;

        pixman_region32_t image_clip;
        pixman_region32_init_rect(&image_clip, x0, y0,
            static_cast<unsigned>(x1 - x0), static_cast<unsigned>(y1 - y0));
        if (clip) {
            pixman_region32_intersect(&image_clip, &image_clip,
                const_cast<pixman_region32_t*>(clip));
            if (!pixman_region32_not_empty(&image_clip)) {
                pixman_region32_fini(&image_clip);
                continue;
            }
        }
        blit_image(target, placed.image.get(), dx, dy, dst_w, dst_h, &image_clip, damage_out,
            placed.src_x, placed.src_y, placed.src_w, placed.src_h, &placed);
        pixman_region32_fini(&image_clip);
    }
}

void CpuRenderer::render_cell(
    const core::Cell& cell,
    const core::CellExtra& extra,
    int col,
    int row,
    int cell_w,
    int cell_h,
    const FontMetrics& metrics,
    const core::TerminalEngine& engine,
    pixman_image_t* target,
    const TargetView& view
) {
    if (cell.attrs.width == 0) return;
    pixman_color_t bg_pcol = to_pixman_color(effective_background(cell, engine));
    pixman_rectangle16_t bg_rect = {
        static_cast<int16_t>(col * cell_w), static_cast<int16_t>(row * cell_h),
        static_cast<uint16_t>(cell_w * (cell.attrs.width > 1 ? cell.attrs.width : 1)),
        static_cast<uint16_t>(cell_h)
    };
    pixman_image_fill_rectangles(PIXMAN_OP_SRC, target, &bg_pcol, 1, &bg_rect);
    if (!cell.attrs.invisible)
        render_cell_foreground(cell, extra, col, row, cell_w, cell_h,
            metrics, engine, target, view, false);
}

void CpuRenderer::render_cell_foreground(
    const core::Cell& cell,
    const core::CellExtra& extra,
    int col,
    int row,
    int cell_w,
    int cell_h,
    const FontMetrics& metrics,
    const core::TerminalEngine& engine,
    pixman_image_t* target,
    const TargetView& view,
    bool allow_solid_bg
) {
    if (cell.attrs.width == 0 || cell.attrs.invisible) return;
    // Unicode image placeholder: the image tile is drawn by the placeholder
    // pass; the placeholder character itself must not be rasterized.
    if (cell.codepoint == 0x10EEEE) return;

    int px = col * cell_w;
    int py = row * cell_h;
    int span_w = cell_w * (cell.attrs.width > 1 ? cell.attrs.width : 1);

    const uint32_t fg_argb = resolve_foreground(cell, engine);

    // Procedural box / block rendering
    char32_t cp = cell.codepoint;
    bool rendered_box = false;
    if (BoxDrawingRenderer::is_box_or_block(cp)) {
        const pixman_color_t fg_pcol = to_pixman_color(fg_argb);
        rendered_box = BoxDrawingRenderer::render(target, cp, px, py, span_w, cell_h, fg_pcol);
    }

    if (!rendered_box && cp != ' ' && cp != 0) {
        // A cell with combining marks is one grapheme cluster: shape it so the
        // marks land on their HarfBuzz anchors instead of being dropped.
        if (extra.combining_idx != 0) {
            // The store holds the marks only; the base codepoint lives in the
            // cell. Shape them together so marks get their anchors.
            const auto marks = engine.grid().get_combining_codepoints(extra.combining_idx);
            std::array<char32_t, 16> cluster{};
            size_t count = 1;
            cluster[0] = cp;
            for (const char32_t mark : marks) {
                if (count == cluster.size()) break;
                cluster[count++] = mark;
            }
            const ShapedCluster* shaped = font_engine_.shape_cluster(
                std::span<const char32_t>(cluster.data(), count), cell.attrs.bold, cell.attrs.italic);
            if (shaped && !shaped->glyphs.empty()) {
                // HarfBuzz offsets are relative to the pen *after* the previous
                // glyph; accumulate advances so zero-advance marks land back
                // over the base instead of one cell to the left. Clip to the
                // cell like foot, so a mark that reaches above the ascent
                // cannot leave ink in the neighbouring row's damage.
                pixman_region32_t clip;
                pixman_region32_init_rect(&clip, px, py, static_cast<unsigned>(span_w),
                    static_cast<unsigned>(cell_h));
                pixman_image_set_clip_region32(target, &clip);
                int pen_x = 0, pen_y = 0;
                for (const auto& part : shaped->glyphs) {
                    const CachedGlyph* glyph = font_engine_.glyph_for_index(
                        shaped->face_idx, part.glyph_index, cell.attrs.bold, cell.attrs.italic);
                    if (glyph && glyph->mask.valid() && glyph->width > 0 && glyph->height > 0) {
                        const int gx = px + pen_x + part.x_offset + glyph->bearing_x;
                        const int gy = py + metrics.ascent - pen_y - part.y_offset - glyph->bearing_y;
                        if (!blend_glyph_direct(view, fg_argb, *glyph, gx, gy,
                                px, py, span_w, cell_h)) {
                            pixman_image_t* solid = get_solid_fill(fg_argb);
                            if (solid) composite_cached_glyph(target, solid, *glyph, gx, gy);
                        }
                    }
                    pen_x += part.x_advance;
                    pen_y += part.y_advance;
                }
                pixman_image_set_clip_region32(target, nullptr);
                pixman_region32_fini(&clip);
                cp = 0; // Already rendered the whole cluster.
            }
        }

        if (cp != 0) {
            const FastAsciiGlyph* fast = (cp >= 0x20 && cp <= 0x7e)
                ? font_engine_.fast_ascii_glyph(cp, cell.attrs.bold, cell.attrs.italic)
                : nullptr;
            const CachedGlyph* glyph = (fast && fast->cached)
                ? fast->cached
                : font_engine_.get_glyph(cp, cell.attrs.bold, cell.attrs.italic);
            if (glyph && glyph->mask.valid() && glyph->width > 0 && glyph->height > 0) {
                const int gx = px + glyph->bearing_x;
                const int gy = py + metrics.ascent - glyph->bearing_y;
                bool done = false;
                if (allow_solid_bg && !glyph->is_color && !glyph->is_subpixel &&
                    extra.combining_idx == 0 && cell.attrs.width == 1 &&
                    (fg_argb >> 24) == 0xff && glyph->mask_bits &&
                    glyph_fits_cell(*glyph, span_w, cell_h, metrics)) {
                    const uint32_t bg_argb = effective_background(cell, engine);
                    if ((bg_argb >> 24) == 0xff) {
                        done = blend_a8_opaque_over_solid_bg(
                            view, fg_argb, bg_argb, glyph->mask_bits,
                            glyph->mask_stride, glyph->width, glyph->height, gx, gy);
                    }
                }
                if (!done && !blend_glyph_direct(view, fg_argb, *glyph, gx, gy,
                        px, py, span_w, cell_h)) {
                    pixman_image_t* solid = get_solid_fill(fg_argb);
                    if (solid) composite_clipped_glyph(target, solid, *glyph,
                        gx, gy, px, py, span_w, cell_h);
                }
            }
        }
    }

    // Underlines
    if (cell.attrs.underline_style != 0) {
        uint32_t ul_argb = extra.underline_color.is_default() ? fg_argb : resolve_color(extra.underline_color, engine, false);
        const auto fill_ul = [&](const pixman_rectangle16_t& rect) {
            if (!fill_rect_argb(view, ul_argb, rect.x, rect.y,
                    rect.width, rect.height)) {
                const pixman_color_t pcol = to_pixman_color(ul_argb);
                pixman_image_fill_rectangles(PIXMAN_OP_SRC, target, &pcol, 1, &rect);
            }
        };
        const int ul_h = std::max(1, std::min(metrics.underline_thickness, cell_h));
        const int ul_max_y = py + cell_h - ul_h;
        const int ul_y = std::clamp(py + metrics.ascent + metrics.underline_pos, py, ul_max_y);

        auto ustyle = static_cast<core::UnderlineStyle>(cell.attrs.underline_style);
        switch (ustyle) {
            case core::UnderlineStyle::Single: {
                pixman_rectangle16_t r = {static_cast<int16_t>(px), static_cast<int16_t>(ul_y), static_cast<uint16_t>(span_w), static_cast<uint16_t>(ul_h)};
                fill_ul(r);
                break;
            }
            case core::UnderlineStyle::Double: {
                const int lower_y = std::clamp(ul_y + 1, py, ul_max_y);
                const int upper_y = std::clamp(lower_y - ul_h - 1, py, ul_max_y);
                pixman_rectangle16_t r[2] = {
                    {static_cast<int16_t>(px), static_cast<int16_t>(upper_y), static_cast<uint16_t>(span_w), static_cast<uint16_t>(ul_h)},
                    {static_cast<int16_t>(px), static_cast<int16_t>(lower_y), static_cast<uint16_t>(span_w), static_cast<uint16_t>(ul_h)}
                };
                fill_ul(r[0]);
                fill_ul(r[1]);
                break;
            }
            case core::UnderlineStyle::Dotted: {
                const int dot_w = std::max(1, cell_w / 4);
                pixman_rectangle16_t dots[8];
                int num_dots = 0;
                for (int dx = 0; dx < span_w && num_dots < 8; dx += dot_w * 2) {
                    const int w = std::min(dot_w, span_w - dx);
                    dots[num_dots++] = {static_cast<int16_t>(px + dx), static_cast<int16_t>(ul_y), static_cast<uint16_t>(w), static_cast<uint16_t>(ul_h)};
                }
                for (int dot = 0; dot < num_dots; ++dot) fill_ul(dots[dot]);
                break;
            }
            case core::UnderlineStyle::Dashed: {
                const int dash_w = std::max(2, span_w / 2);
                pixman_rectangle16_t dashes[2];
                int num_dashes = 0;
                if (dash_w - 1 > 0) {
                    dashes[num_dashes++] = {static_cast<int16_t>(px), static_cast<int16_t>(ul_y),
                        static_cast<uint16_t>(std::min(dash_w - 1, span_w)), static_cast<uint16_t>(ul_h)};
                }
                if (dash_w + 1 < span_w) {
                    dashes[num_dashes++] = {static_cast<int16_t>(px + dash_w + 1), static_cast<int16_t>(ul_y),
                        static_cast<uint16_t>(span_w - dash_w - 1), static_cast<uint16_t>(ul_h)};
                }
                if (num_dashes > 0) {
                    for (int dash = 0; dash < num_dashes; ++dash) fill_ul(dashes[dash]);
                }
                break;
            }
            case core::UnderlineStyle::Curly: {
                // Wave zigzag
                const int low_y = std::clamp(ul_y + 1, py, ul_max_y);
                const int high_y = std::clamp(ul_y - 1, py, ul_max_y);
                pixman_rectangle16_t wave[4] = {
                    {static_cast<int16_t>(px), static_cast<int16_t>(low_y), static_cast<uint16_t>(span_w / 4), static_cast<uint16_t>(ul_h)},
                    {static_cast<int16_t>(px + span_w / 4), static_cast<int16_t>(high_y), static_cast<uint16_t>(span_w / 4), static_cast<uint16_t>(ul_h)},
                    {static_cast<int16_t>(px + span_w / 2), static_cast<int16_t>(low_y), static_cast<uint16_t>(span_w / 4), static_cast<uint16_t>(ul_h)},
                    {static_cast<int16_t>(px + (3 * span_w) / 4), static_cast<int16_t>(high_y), static_cast<uint16_t>(span_w - (3 * span_w) / 4), static_cast<uint16_t>(ul_h)}
                };
                for (const auto& rect : wave) fill_ul(rect);
                break;
            }
            default:
                break;
        }
    }

    // OSC 8 hyperlink: underline it so the link is visible (tmux forwards links).
    if (extra.hyperlink_id != 0 && cell.attrs.underline_style == 0) {
        const int link_h = std::max(1, std::min(metrics.underline_thickness, cell_h));
        const int link_y = std::clamp(py + metrics.ascent + metrics.underline_pos, py, py + cell_h - link_h);
        pixman_rectangle16_t link = {
            static_cast<int16_t>(px), static_cast<int16_t>(link_y),
            static_cast<uint16_t>(span_w), static_cast<uint16_t>(link_h)
        };
        if (!fill_rect_argb(view, fg_argb, link.x, link.y, link.width, link.height)) {
            const pixman_color_t pcol = to_pixman_color(fg_argb);
            pixman_image_fill_rectangles(PIXMAN_OP_SRC, target, &pcol, 1, &link);
        }
    }

    // Strikethrough
    if (cell.attrs.strikethrough) {
        int strike_y = py + cell_h / 2;
        int strike_h = std::max(1, metrics.underline_thickness);
        pixman_rectangle16_t r = {static_cast<int16_t>(px), static_cast<int16_t>(strike_y), static_cast<uint16_t>(span_w), static_cast<uint16_t>(strike_h)};
        if (!fill_rect_argb(view, fg_argb, r.x, r.y, r.width, r.height)) {
            const pixman_color_t pcol = to_pixman_color(fg_argb);
            pixman_image_fill_rectangles(PIXMAN_OP_SRC, target, &pcol, 1, &r);
        }
    }
}

void CpuRenderer::set_preedit(std::string_view utf8, size_t sel_start, size_t sel_end) {
    preedit_text_.assign(utf8);
    preedit_sel_start_ = std::min(sel_start, preedit_text_.size());
    preedit_sel_end_ = std::clamp(sel_end, preedit_sel_start_, preedit_text_.size());
}

void CpuRenderer::render_preedit(
    const core::TerminalEngine& engine,
    int cell_w,
    int cell_h,
    const FontMetrics& metrics,
    pixman_image_t* target,
    util::PixmanRegion* damage_out,
    const TargetView& view
) {
    const int cols = engine.grid().cols();
    const int rows = engine.grid().rows();
    if (cols <= 0 || rows <= 0 || cell_w <= 0 || cell_h <= 0 || preedit_text_.empty()) {
        previous_preedit_row_ = -1;
        previous_preedit_end_col_ = -1;
        return;
    }

    std::vector<OverlayGlyph> glyphs;
    int caret_rel_col = 0;
    const int total_cols = decode_overlay_glyphs(
        preedit_text_, cols, preedit_sel_start_, preedit_sel_end_, glyphs, &caret_rel_col);
    if (total_cols <= 0) {
        previous_preedit_row_ = -1;
        previous_preedit_end_col_ = -1;
        return;
    }

    const int row = std::clamp(engine.cursor_row(), 0, rows - 1);
    const int start_col = std::clamp(engine.cursor_col(), 0, std::max(0, cols - total_cols));
    const int target_w = pixman_image_get_width(target);
    const int target_h = pixman_image_get_height(target);
    const int bar_x = start_col * cell_w;
    const int bar_y = row * cell_h;
    const int bar_w = std::min(total_cols * cell_w, std::max(0, target_w - bar_x));
    const int bar_h = std::min(cell_h, std::max(0, target_h - bar_y));
    if (bar_w <= 0 || bar_h <= 0) return;

    const uint32_t bg_argb = config_.default_bg | 0xff000000u;
    const uint32_t fg_argb = config_.default_fg | 0xff000000u;
    const pixman_color_t bg_pcol = to_pixman_color(bg_argb);
    const pixman_color_t fg_pcol = to_pixman_color(fg_argb);

    const pixman_rectangle16_t bar_rect{
        static_cast<int16_t>(bar_x), static_cast<int16_t>(bar_y),
        static_cast<uint16_t>(bar_w), static_cast<uint16_t>(bar_h)
    };
    pixman_image_fill_rectangles(PIXMAN_OP_SRC, target, &bg_pcol, 1, &bar_rect);

    for (const auto& g : glyphs) {
        const int gx0 = (start_col + g.col_offset) * cell_w;
        const int gw = g.width * cell_w;
        if (g.selected && gx0 < target_w) {
            const pixman_rectangle16_t sel_rect{
                static_cast<int16_t>(gx0), static_cast<int16_t>(bar_y),
                static_cast<uint16_t>(std::min(gw, target_w - gx0)), static_cast<uint16_t>(bar_h)
            };
            pixman_image_fill_rectangles(PIXMAN_OP_SRC, target, &fg_pcol, 1, &sel_rect);
        }
        const CachedGlyph* glyph = font_engine_.get_glyph(g.cp, false, false);
        if (glyph && glyph->mask.valid() && glyph->width > 0 && glyph->height > 0) {
            const uint32_t glyph_argb = g.selected ? bg_argb : fg_argb;
            const int gx = gx0 + glyph->bearing_x;
            const int gy = bar_y + metrics.ascent - glyph->bearing_y;
            if (!blend_glyph_direct(view, glyph_argb, *glyph, gx, gy,
                    bar_x, bar_y, bar_w, bar_h)) {
                pixman_image_t* solid = get_solid_fill(glyph_argb);
                if (solid) composite_clipped_glyph(target, solid, *glyph,
                    gx, gy, bar_x, bar_y, bar_w, bar_h);
            }
        }
    }

    const int under_h = std::max(1, metrics.underline_thickness);
    const int under_y = std::min(bar_y + bar_h - under_h, bar_y + metrics.ascent + metrics.underline_pos);
    const pixman_rectangle16_t under_rect{
        static_cast<int16_t>(bar_x), static_cast<int16_t>(std::max(bar_y, under_y)),
        static_cast<uint16_t>(bar_w), static_cast<uint16_t>(under_h)
    };
    pixman_image_fill_rectangles(PIXMAN_OP_SRC, target, &fg_pcol, 1, &under_rect);

    if (preedit_sel_start_ == preedit_sel_end_ && bar_w >= 2) {
        const int caret_w = std::max(2, cell_w / 5);
        const int max_caret_x = bar_x + bar_w - caret_w;
        const int caret_x = std::clamp((start_col + caret_rel_col) * cell_w, bar_x, std::max(bar_x, max_caret_x));
        const pixman_color_t caret_pcol = to_pixman_color(config_.cursor_color | 0xff000000u);
        const pixman_rectangle16_t caret_rect{
            static_cast<int16_t>(caret_x), static_cast<int16_t>(bar_y),
            static_cast<uint16_t>(std::min(caret_w, bar_w)), static_cast<uint16_t>(bar_h)
        };
        pixman_image_fill_rectangles(PIXMAN_OP_SRC, target, &caret_pcol, 1, &caret_rect);
    }

    previous_preedit_row_ = row;
    previous_preedit_start_col_ = start_col;
    previous_preedit_end_col_ = start_col + total_cols - 1;
    if (damage_out) damage_out->union_rect(bar_x, bar_y, bar_w, bar_h);
}

void CpuRenderer::set_status_banner(std::string_view utf8) {
    status_banner_text_.assign(utf8);
}

void CpuRenderer::render_status_banner(
    const core::TerminalEngine& engine,
    int cell_w,
    int cell_h,
    const FontMetrics& metrics,
    pixman_image_t* target,
    util::PixmanRegion* damage_out,
    const TargetView& view
) {
    const int cols = engine.grid().cols();
    const int rows = engine.grid().rows();
    if (cols <= 0 || rows <= 0 || cell_w <= 0 || cell_h <= 0 || status_banner_text_.empty()) {
        previous_banner_row_ = -1;
        previous_banner_end_col_ = -1;
        return;
    }

    std::vector<OverlayGlyph> glyphs;
    const int total_cols = decode_overlay_glyphs(status_banner_text_, cols, 0, 0, glyphs);
    if (total_cols <= 0) {
        previous_banner_row_ = -1;
        previous_banner_end_col_ = -1;
        return;
    }

    const int row = rows - 1;
    const int start_col = std::max(0, (cols - total_cols) / 2);
    const int target_w = pixman_image_get_width(target);
    const int target_h = pixman_image_get_height(target);
    const int bar_x = start_col * cell_w;
    const int bar_y = row * cell_h;
    const int bar_w = std::min(total_cols * cell_w, std::max(0, target_w - bar_x));
    const int bar_h = std::min(cell_h, std::max(0, target_h - bar_y));
    if (bar_w <= 0 || bar_h <= 0) return;

    const uint32_t bg_argb = config_.default_fg | 0xff000000u;
    const uint32_t fg_argb = config_.default_bg | 0xff000000u;
    const pixman_color_t bg_pcol = to_pixman_color(bg_argb);
    const pixman_color_t fg_pcol = to_pixman_color(fg_argb);

    const pixman_rectangle16_t bar_rect{
        static_cast<int16_t>(bar_x), static_cast<int16_t>(bar_y),
        static_cast<uint16_t>(bar_w), static_cast<uint16_t>(bar_h)
    };
    pixman_image_fill_rectangles(PIXMAN_OP_SRC, target, &bg_pcol, 1, &bar_rect);

    if (bar_w >= 2 && bar_h >= 2) {
        const pixman_rectangle16_t borders[4] = {
            {static_cast<int16_t>(bar_x), static_cast<int16_t>(bar_y),
             static_cast<uint16_t>(bar_w), 1},
            {static_cast<int16_t>(bar_x), static_cast<int16_t>(bar_y + bar_h - 1),
             static_cast<uint16_t>(bar_w), 1},
            {static_cast<int16_t>(bar_x), static_cast<int16_t>(bar_y),
             1, static_cast<uint16_t>(bar_h)},
            {static_cast<int16_t>(bar_x + bar_w - 1), static_cast<int16_t>(bar_y),
             1, static_cast<uint16_t>(bar_h)},
        };
        pixman_image_fill_rectangles(PIXMAN_OP_SRC, target, &fg_pcol, 4, borders);
    }

    for (const auto& g : glyphs) {
        if (g.cp == ' ') continue;
        const CachedGlyph* glyph = font_engine_.get_glyph(g.cp, false, false);
        if (glyph && glyph->mask.valid() && glyph->width > 0 && glyph->height > 0) {
            const int gx0 = (start_col + g.col_offset) * cell_w;
            const int gx = gx0 + glyph->bearing_x;
            const int gy = bar_y + metrics.ascent - glyph->bearing_y;
            if (!blend_glyph_direct(view, fg_argb, *glyph, gx, gy,
                    bar_x, bar_y, bar_w, bar_h)) {
                pixman_image_t* solid = get_solid_fill(fg_argb);
                if (solid) composite_clipped_glyph(target, solid, *glyph,
                    gx, gy, bar_x, bar_y, bar_w, bar_h);
            }
        }
    }

    previous_banner_row_ = row;
    previous_banner_start_col_ = start_col;
    previous_banner_end_col_ = start_col + total_cols - 1;
    if (damage_out) damage_out->union_rect(bar_x, bar_y, bar_w, bar_h);
}

void CpuRenderer::render_cursor(
    const core::TerminalEngine& engine,
    int cell_w,
    int cell_h,
    pixman_image_t* target,
    const TargetView& view
) {
    int cx = engine.cursor_col() * cell_w;
    int cy = engine.cursor_row() * cell_h;

    pixman_color_t cursor_pcol = to_pixman_color(config_.cursor_color);

    switch (engine.cursor_shape()) {
        case core::CursorShape::Block: {
            // Pixman's XOR is Porter-Duff XOR, not a bitwise color invert:
            // XOR of two opaque pixels becomes transparent. Redraw instead.
            int col = engine.cursor_col();
            if (engine.grid().cell(col, engine.cursor_row()).attrs.width == 0 && col > 0) --col;
            auto cell = engine.grid().cell(col, engine.cursor_row());
            const bool inv = cell.attrs.inverse ^ engine.reverse_video();
            const auto bg = resolve_color(inv ? cell.fg : cell.bg, engine, !inv);
            cell.fg = core::Color::make_rgb((bg >> 16) & 255, (bg >> 8) & 255, bg & 255);
            cell.bg = core::Color::make_rgb((config_.cursor_color >> 16) & 255,
                (config_.cursor_color >> 8) & 255, config_.cursor_color & 255);
            cell.attrs.inverse = engine.reverse_video();
            const core::CellExtra extra = engine.grid().get_cell_extra(cell.extra_idx);
            render_cell(cell, extra, col, engine.cursor_row(), cell_w, cell_h,
                font_engine_.metrics(), engine, target, view);
            break;
        }
        case core::CursorShape::Beam: {
            int beam_w = std::max(2, cell_w / 4);
            pixman_rectangle16_t r = {static_cast<int16_t>(cx), static_cast<int16_t>(cy), static_cast<uint16_t>(beam_w), static_cast<uint16_t>(cell_h)};
            pixman_image_fill_rectangles(PIXMAN_OP_SRC, target, &cursor_pcol, 1, &r);
            break;
        }
        case core::CursorShape::Underline: {
            int col = engine.cursor_col();
            const int row = engine.cursor_row();
            if (col > 0 && engine.grid().cell(col, row).attrs.width == 0) --col;
            const int w = engine.grid().cell(col, row).attrs.width;
            const int span_w = cell_w * (w == 2 && col + 1 < engine.grid().cols() ? 2 : 1);
            int under_h = std::max(2, cell_h / 6);
            pixman_rectangle16_t r = {static_cast<int16_t>(col * cell_w),
                static_cast<int16_t>(cy + cell_h - under_h),
                static_cast<uint16_t>(span_w), static_cast<uint16_t>(under_h)};
            pixman_image_fill_rectangles(PIXMAN_OP_SRC, target, &cursor_pcol, 1, &r);
            break;
        }
    }
}

} // namespace gritty::render
