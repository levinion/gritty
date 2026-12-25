#pragma once

#include <array>
#include <memory>
#include <unordered_map>
#include <vector>
#include <pixman.h>
#include "core/screen_grid.hpp"
#include "core/terminal_engine.hpp"
#include "render/font_engine.hpp"
#include "render/box_drawing.hpp"
#include "util/raii.hpp"

namespace gritty::render {

struct TargetView {
    uint32_t* data{nullptr};
    int width{0};
    int height{0};
    int stride_px{0};
    bool valid{false};
};

struct RenderConfig {
    uint32_t default_fg{0xffdddddd};
    uint32_t default_bg{0xff111111};
    uint32_t cursor_color{0xffffffff};
    bool render_cursor{true};
};

// Direct A8 blend using a cached raw mask view (already inside the cell).
[[nodiscard]] bool blend_a8_opaque_over_view(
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
) noexcept;

// Like blend_a8_opaque_over_view, but the cell background is known to be a
// solid opaque bg_argb, so framebuffer reads and dst alpha math are avoided.
[[nodiscard]] bool blend_a8_opaque_over_solid_bg(
    const TargetView& view,
    uint32_t fg_argb,
    uint32_t bg_argb,
    const uint8_t* mask_data,
    int mask_stride,
    int mask_w,
    int mask_h,
    int dst_x,
    int dst_y
) noexcept;

class CpuRenderer final {
public:
    explicit CpuRenderer(FontEngine& font_engine, RenderConfig config = RenderConfig{});
    ~CpuRenderer();

    CpuRenderer(const CpuRenderer&) = delete;
    CpuRenderer& operator=(const CpuRenderer&) = delete;

    [[nodiscard]] FontEngine& font_engine() noexcept { return font_engine_; }
    [[nodiscard]] const FontEngine& font_engine() const noexcept { return font_engine_; }

    [[nodiscard]] const RenderConfig& config() const noexcept { return config_; }
    void set_config(const RenderConfig& cfg) noexcept { config_ = cfg; config_changed_ = true; }

    // Scrolling whole-width regions can move the existing pixels instead of
    // re-rasterizing every row (foot render.c grid_render_scroll). Adaptive
    // (default) compares the cost of a move (read+write every moved pixel) with
    // the cost of repainting the destination cells, which now collapses
    // background runs and skips blank cells. Repaint wins on sparse screens.
    enum class ScrollMode { Adaptive, AlwaysMove, Repaint };
    void set_scroll_mode(ScrollMode mode) noexcept { scroll_mode_ = mode; }
    // Batch same-colour grayscale glyphs of a row through pixman's glyph atlas
    // (measured 118 -> 87 ns per glyph). Disabled only for A/B and pixel tests.
    void set_glyph_batching(bool enabled) noexcept { glyph_batching_ = enabled; }
    void set_scroll_optimization(bool enabled) noexcept {
        scroll_mode_ = enabled ? ScrollMode::Adaptive : ScrollMode::Repaint;
    }
    void set_preedit(std::string_view utf8, size_t sel_start, size_t sel_end);
    void set_status_banner(std::string_view utf8);
    void reset_glyph_atlas() noexcept;
    struct RenderStats {
        size_t scroll_moves{0};
        size_t scroll_skips{0};    // Move was redundant: destinations are fully repainted anyway.
        size_t scroll_repaints{0}; // Sparse destinations: repainting was cheaper.
        long long scrolled_rows{0};
        size_t full_redraws{0};
        size_t placeholder_cache_hits{0};
        size_t placeholder_scales{0}; // Placeholder tiles resampled into the cache.
    };
    [[nodiscard]] const RenderStats& stats() const noexcept { return stats_; }

    // Render the terminal grid onto target PixmanImage.
    // If damage_out is non-null, populates it with the bounding pixel damage region.
    // full_redraw forces redrawing all cells regardless of row dirty bits.
    void render(
        core::TerminalEngine& engine,
        pixman_image_t* target,
        util::PixmanRegion* damage_out = nullptr,
        bool full_redraw = false,
        pixman_image_t* scroll_source = nullptr
    );

    [[nodiscard]] bool can_direct_scroll(
        const core::TerminalEngine& engine,
        const core::ScrollOp& op,
        pixman_image_t* scroll_source,
        int target_w,
        int target_h
    ) const noexcept;

    [[nodiscard]] static pixman_color_t to_pixman_color(uint32_t argb) noexcept;

private:
    uint32_t resolve_color(const core::Color& c, const core::TerminalEngine& engine, bool is_bg) const noexcept;

    void render_cell(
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
    );

    // Background and foreground are drawn in separate passes per row: adjacent
    // cells sharing a background become one fill_rectangles() call (foot fills
    // each cell individually), and blank cells with no decoration skip the
    // foreground pass entirely.
    [[nodiscard]] uint32_t effective_background(
        const core::Cell& cell, const core::TerminalEngine& engine) const noexcept;
    void draw_row_backgrounds(
        const core::ScreenGrid& grid,
        int row,
        int start_col,
        int end_col,
        int cell_w,
        int cell_h,
        const core::TerminalEngine& engine,
        pixman_image_t* target,
        const TargetView& view
    );
    [[nodiscard]] uint32_t resolve_foreground(
        const core::Cell& cell, const core::TerminalEngine& engine) const noexcept;
    [[nodiscard]] const void* glyph_atlas_handle(const CachedGlyph& glyph);
    [[nodiscard]] const void* glyph_atlas_handle_mask(pixman_image_t* mask, uint64_t key);
    void retain_batch_masks();
    // Reuse one in-place 1x1 image for every solid color instead of allocating
    // pixman solid fills while rendering high-frequency SGR color changes.
    pixman_image_t* get_solid_fill(uint32_t argb);
    void flush_glyph_batch(pixman_image_t* target, const TargetView& view);
    void render_cell_foreground(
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
    );

    void apply_pending_scrolls(
        const core::TerminalEngine& engine,
        core::ScreenGrid& grid,
        pixman_image_t* target,
        int cell_w,
        int cell_h,
        util::PixmanRegion* damage_out,
        pixman_image_t* scroll_source = nullptr
    );

    void draw_placeholders(
        const core::TerminalEngine& engine,
        pixman_image_t* target,
        bool below_text,
        const pixman_region32_t* clip,
        int cell_w,
        int cell_h,
        const FontMetrics& metrics,
        util::PixmanRegion* damage_out
    );

    // Composite `source` into (dx,dy,dw,dh), resampling into a temporary when
    // the size differs. Keeps 1:1 blits allocation-free.
    void blit_image(
        pixman_image_t* target,
        pixman_image_t* source,
        int dx, int dy, int dw, int dh,
        const pixman_region32_t* clip,
        util::PixmanRegion* damage_out,
        int src_x = 0, int src_y = 0, int src_w = 0, int src_h = 0,
        const core::PlacedImage* placed = nullptr,
        uint32_t cache_image_id = 0, uint64_t cache_serial = 0
    );

    void draw_images(
        const core::TerminalEngine& engine,
        pixman_image_t* target,
        int cell_w,
        int cell_h,
        bool below_text,
        int row, // >= 0: clip to this row band; -1: full target.
        util::PixmanRegion* damage_out,
        const pixman_region32_t* clip = nullptr
    );

    void render_cursor(
        const core::TerminalEngine& engine,
        int cell_w,
        int cell_h,
        pixman_image_t* target,
        const TargetView& view
    );

    struct OverlayGlyph {
        char32_t cp{0};
        int width{0};
        int col_offset{0};
        bool selected{false};
    };
    struct OverlayBar {
        int x{0}, y{0}, w{0}, h{0};
    };
    [[nodiscard]] static int decode_overlay_glyphs(
        std::string_view utf8,
        int max_cols,
        size_t sel_start,
        size_t sel_end,
        std::vector<OverlayGlyph>& out,
        int* caret_rel_col = nullptr
    );
    [[nodiscard]] static OverlayBar overlay_bar_rect(
        int row, int start_col, int total_cols,
        int cell_w, int cell_h, pixman_image_t* target
    ) noexcept;
    void draw_overlay_bar(
        const std::vector<OverlayGlyph>& glyphs,
        int start_col,
        const OverlayBar& bar,
        int cell_w,
        const FontMetrics& metrics,
        uint32_t bg_argb,
        uint32_t fg_argb,
        bool border,
        pixman_image_t* target,
        const TargetView& view
    );

    void render_preedit(
        const core::TerminalEngine& engine,
        int cell_w,
        int cell_h,
        const FontMetrics& metrics,
        pixman_image_t* target,
        util::PixmanRegion* damage_out,
        const TargetView& view
    );

    void render_status_banner(
        const core::TerminalEngine& engine,
        int cell_w,
        int cell_h,
        const FontMetrics& metrics,
        pixman_image_t* target,
        util::PixmanRegion* damage_out,
        const TargetView& view
    );

    FontEngine& font_engine_;
    RenderConfig config_;
    bool config_changed_{true};

    int previous_cursor_col_{-1};
    int previous_cursor_row_{-1};
    std::string preedit_text_;
    size_t preedit_sel_start_{0};
    size_t preedit_sel_end_{0};
    int previous_preedit_row_{-1};
    int previous_preedit_start_col_{0};
    int previous_preedit_end_col_{-1};
    std::string status_banner_text_;
    int previous_banner_row_{-1};
    int previous_banner_start_col_{0};
    int previous_banner_end_col_{-1};
    ScrollMode scroll_mode_{ScrollMode::Adaptive};
    bool glyph_batching_{true};
    pixman_glyph_cache_t* glyph_atlas_{nullptr};
    uint32_t atlas_generation_;
    size_t atlas_entries_{0};

    uint32_t opaque_solid_pixel_{0xff000000};
    util::PixmanImage opaque_solid_src_;
    uint32_t dynamic_solid_pixel_{0};
    util::PixmanImage dynamic_solid_src_;
    static constexpr size_t kMinGlyphBatch = 4;
    struct BatchGlyph {
        int x{0}, y{0}, width{0}, height{0};
        int row{0};
        const void* handle{nullptr};
        pixman_image_t* mask{nullptr};
        const uint8_t* mask_bits{nullptr};
        int mask_stride{0};
        uint64_t atlas_key{0};
        uint32_t bg_argb{0};
        bool solid_bg{false};
        bool mask_ref{false};
    };
    std::vector<BatchGlyph> glyph_batch_;
    std::vector<pixman_glyph_t> glyph_write_;
    bool glyph_batch_handles_ready_{false};
    uint32_t glyph_batch_color_{0};
    int glyph_batch_x0_{0}, glyph_batch_y0_{0}, glyph_batch_x1_{0}, glyph_batch_y1_{0};
    std::vector<core::ScrollOp> scroll_scratch_;

    struct PlaceholderCell {
        bool valid{false};
        uint32_t image_id{0}, placement_id{0};
        int image_row{0}, image_col{0};
    };
    struct PlaceholderGroup {
        bool active{true};
        uint32_t image_id{0}, placement_id{0};
        int origin_col{0}, origin_row{0}; // Constant grid_col - img_col, grid_row - img_row for the component.
        int max_image_col{0}, max_image_row{0}; // Inclusive visible image coordinates.
    };
    struct PlaceholderScaleEntry {
        util::PixmanImage image;
        uint32_t image_id{0};
        uint64_t serial{0};
        int src_x{0}, src_y{0}, src_w{0}, src_h{0};
        int dst_w{0}, dst_h{0};
        size_t bytes{0};
        uint64_t tick{0};

        [[nodiscard]] bool matches(uint32_t id, uint64_t img_serial,
            int sx, int sy, int sw, int sh, int dw, int dh) const noexcept {
            return image_id == id && serial == img_serial &&
                src_x == sx && src_y == sy && src_w == sw && src_h == sh &&
                dst_w == dw && dst_h == dh;
        }
    };
    [[nodiscard]] PlaceholderScaleEntry* find_placeholder_scale(
        uint32_t image_id, uint64_t serial,
        int src_x, int src_y, int src_w, int src_h, int dst_w, int dst_h);
    [[nodiscard]] pixman_image_t* store_placeholder_scale(
        uint32_t image_id, uint64_t serial,
        int src_x, int src_y, int src_w, int src_h, int dst_w, int dst_h,
        util::PixmanImage image);
    void evict_placeholder_scales();
    std::vector<PlaceholderScaleEntry> placeholder_scale_cache_;
    size_t placeholder_scale_cache_bytes_{0};
    uint64_t placeholder_scale_cache_tick_{0};
    static constexpr size_t kPlaceholderScaleCacheEntries = 16;
    static constexpr size_t kPlaceholderScaleCacheBytes = size_t{32} << 20;
    std::vector<PlaceholderCell> placeholder_cells_;
    std::vector<PlaceholderGroup> placeholder_groups_;
    std::vector<int> placeholder_parent_;
    std::vector<int> placeholder_group_of_;
    std::vector<std::vector<pixman_box32_t>> placeholder_boxes_;
    RenderStats stats_{};
};

} // namespace gritty::render
