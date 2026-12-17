#pragma once

#include <cstdint>
#include <string>
#include <span>
#include <string_view>
#include <vector>
#include <unordered_map>
#include <array>
#include <list>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_LCD_FILTER_H
#include <hb.h>
#include <hb-ft.h>
#include "util/raii.hpp"

namespace gritty::render {

enum class AntialiasMode : uint8_t {
    Grayscale,
    SubpixelLcd,
    None,
};

struct FontMetrics {
    int cell_width{8};
    int cell_height{16};
    int ascent{12};
    int descent{4};
    int cap_height{9};
    int underline_pos{2};
    int underline_thickness{1};
};

struct ShapedGlyph {
    uint32_t glyph_index{0};
    int x_offset{0};  // HarfBuzz offsets, in pixels, applied on top of the mask bearing.
    int y_offset{0};  // Positive means "up" (screen Y grows down; subtract it).
    int x_advance{0}; // Pen advance after this glyph; marks carry zero advance and
    int y_advance{0}; // are positioned relative to the pen *after* the base glyph.
};

struct ShapedCluster {
    uint16_t face_idx{0};
    std::vector<ShapedGlyph> glyphs;
};

struct CachedGlyph {
    util::PixmanImage mask;
    const uint8_t* mask_bits{nullptr};

    // Stable atlas key; mask pointers can be reused after glyph-cache eviction.
    uint64_t atlas_key{0};

    // Owned by the renderer's glyph atlas, not by the glyph cache. Generation
    // invalidates handles after an atlas rebuild.
    mutable const void* atlas_handle{nullptr};
    int bearing_x{0};
    int bearing_y{0};
    int width{0};
    int height{0};
    mutable uint32_t atlas_generation{0};
    int16_t mask_stride{0};
    // Straight-colour emoji bitmaps are their own source image, not a mask.
    bool is_subpixel{false};
    bool is_color{false};
};

struct FastAsciiGlyph {
    const uint8_t* mask_bits{nullptr};
    int16_t mask_stride{0};
    int16_t width{0};
    int16_t height{0};
    int16_t bearing_x{0};
    int16_t bearing_y{0};
    bool fits_cell{false};
    const CachedGlyph* cached{nullptr};
};

struct GlyphKey {
    uint32_t glyph_index{0};
    uint16_t face_idx{0};
    bool bold{false};
    bool italic{false};

    bool operator==(const GlyphKey& other) const noexcept {
        return glyph_index == other.glyph_index &&
               face_idx == other.face_idx &&
               bold == other.bold &&
               italic == other.italic;
    }
};

struct GlyphKeyHash {
    size_t operator()(const GlyphKey& k) const noexcept {
        size_t h = k.glyph_index;
        h ^= (static_cast<size_t>(k.face_idx) << 20);
        h ^= (k.bold ? 0x10000000u : 0u);
        h ^= (k.italic ? 0x20000000u : 0u);
        return h;
    }
};

struct GlyphCacheLimits {
    size_t max_bitmap_bytes{48 * 1024 * 1024}; // Cached stride * height, excluding one oversized transient.
    size_t max_entries{65536}; // Zero disables caching (including empty glyphs).
};

struct GlyphCacheStats {
    size_t entries{0}, bitmap_bytes{0}, transient_bitmap_bytes{0};
    size_t hits{0}, misses{0}, evictions{0};
};

class FontEngine final {
public:
    explicit FontEngine(AntialiasMode antialias = AntialiasMode::Grayscale, GlyphCacheLimits limits = {});
    ~FontEngine() = default;

    FontEngine(const FontEngine&) = delete;
    FontEngine& operator=(const FontEngine&) = delete;

    // Load primary font from file path
    bool load_font(std::string_view font_path, double pt_size, unsigned int dpi = 96,
                   std::string_view postscript_name = {});
    // Update font size or DPI without clearing registered fallback or style faces.
    bool set_size(double pt_size);
    bool set_dpi(unsigned int dpi);
    [[nodiscard]] double pt_size() const noexcept { return pt_size_; }
    // Register a lazy style face (bold / italic / bold-italic).
    bool set_style_font(bool bold, bool italic, std::string_view font_path,
                        std::string_view postscript_name = {});

    // Register a fallback path; FreeType/HarfBuzz are opened only on a primary
    // coverage miss. Success means registration, not validation of the file.
    bool add_fallback_font(std::string_view font_path, std::string_view postscript_name = {});
    [[nodiscard]] size_t loaded_face_count() const noexcept;
    [[nodiscard]] size_t face_load_attempt_count() const noexcept { return face_load_attempts_; }

    [[nodiscard]] const FontMetrics& metrics() const noexcept { return metrics_; }
    [[nodiscard]] AntialiasMode antialias_mode() const noexcept { return antialias_mode_; }
    void set_antialias_mode(AntialiasMode mode) noexcept { antialias_mode_ = mode; clear_cache(); }
    [[nodiscard]] AntialiasMode effective_antialias_mode() const noexcept {
        return antialias_mode_ == AntialiasMode::SubpixelLcd && !subpixel_allowed_
            ? AntialiasMode::Grayscale : antialias_mode_;
    }
    void set_subpixel_allowed(bool allowed) noexcept {
        if (subpixel_allowed_ != allowed) { subpixel_allowed_ = allowed; clear_cache(); }
    }

    // Resolve and retrieve a glyph. Consume the result before the next lookup:
    // cache misses may evict old entries; oversized glyphs use one transient slot.
    const CachedGlyph* get_glyph(char32_t cp, bool bold, bool italic);
    [[nodiscard]] const FastAsciiGlyph* fast_ascii_glyph(
        char32_t cp, bool bold, bool italic) const noexcept {
        if (cp < 0x20 || cp > 0x7e) return nullptr;
        const size_t style = static_cast<size_t>(bold) * 2 + (italic ? 1 : 0);
        const auto& slot = fast_ascii_table_[style][static_cast<size_t>(cp - 0x20)];
        return slot.cached ? &slot : nullptr;
    }
    // Glyph by index, used for shaped clusters where the codepoint mapping has
    // already been resolved by HarfBuzz.
    const CachedGlyph* glyph_for_index(uint16_t face_idx, uint32_t glyph_index, bool bold, bool italic);
    // Shape a grapheme cluster (base + combining marks / ZWJ sequences) with
    // HarfBuzz so marks land on their anchors instead of being dropped. Cached
    // per cluster text and style; cleared with the glyph cache.
    const ShapedCluster* shape_cluster(std::span<const char32_t> cluster, bool bold, bool italic);
    [[nodiscard]] GlyphCacheStats cache_stats() const noexcept;
    [[nodiscard]] GlyphCacheLimits cache_limits() const noexcept { return cache_limits_; }
    void set_cache_limits(GlyphCacheLimits limits) noexcept;

    // Clear glyph cache
    void clear_cache() noexcept;

private:
    struct LoadedFace {
        util::FtFace face;
        util::HbFont hb_font;
        std::string path;
        std::string postscript_name;
        bool attempted{false};
    };

    struct GlyphCacheEntry {
        CachedGlyph glyph;
        std::list<GlyphKey>::iterator recency;
        size_t bitmap_bytes{0};
        uint8_t l1_kind{0}; // 0 = none, 1 = ascii, 2 = non_ascii, 3 = multiple
        uint8_t l1_style{0};
        uint16_t l1_slot{0};
        bool referenced{false};
    };

    struct CharIndex {
        uint16_t face_idx{0};
        uint32_t glyph_index{0};
        bool resolved{false}; // Present but not found in any face (cached miss).
    };
    static constexpr uint16_t kStyleFaceOffset = 256;
    const CachedGlyph* cache_glyph(const GlyphKey& key, CachedGlyph glyph, GlyphCacheEntry** entry_out = nullptr);
    [[nodiscard]] CharIndex resolve_char(char32_t cp, bool bold = false, bool italic = false);
    const CachedGlyph* cached_or_rasterize(const GlyphKey& key, GlyphCacheEntry** entry_out = nullptr,
                                             bool constrain_icon = false);
    void refresh_fast_ascii(char32_t cp, bool bold, bool italic, GlyphCacheEntry* entry) noexcept;
    LoadedFace* face_for_idx(uint16_t face_idx) noexcept;
    bool open_fallback(LoadedFace& face);
    bool update_size_and_dpi(double pt_size, unsigned int dpi);
    void compute_metrics();
    const CachedGlyph* rasterize_glyph(uint16_t face_idx, uint32_t glyph_index, bool bold, bool italic,
                                       GlyphCacheEntry** entry_out = nullptr, bool constrain_icon = false);

    util::FtLibrary ft_lib_;
    AntialiasMode antialias_mode_{AntialiasMode::Grayscale};
    bool subpixel_allowed_{true};
    double pt_size_{12.0};
    unsigned int dpi_{96};
    FontMetrics metrics_{};

    size_t face_load_attempts_{0};
    std::vector<LoadedFace> faces_;
    std::array<LoadedFace, 3> style_faces_{}; // 0: bold, 1: italic, 2: bold+italic
    GlyphCacheLimits cache_limits_;
    size_t cache_bitmap_bytes_{0}, cache_hits_{0}, cache_misses_{0}, cache_evictions_{0};
    size_t transient_bitmap_bytes_{0};
    // Codepoint to (face, glyph index) memo per style. FreeType cmap lookups
    // otherwise run for every cell of every frame before the glyph bitmap cache
    // is consulted; foot's fcft indexes its cache directly by codepoint.
    std::array<std::unordered_map<char32_t, CharIndex>, 4> char_index_cache_;
    // Fixed-size key: cluster lookups happen per combined cell per frame and
    // must not allocate (project rule for per-frame cell rendering).
    struct ShapedClusterKey {
        std::array<char32_t, 16> text{};
        uint8_t length{0};
        bool bold{false};
        bool italic{false};
        bool operator==(const ShapedClusterKey& other) const noexcept {
            return length == other.length && bold == other.bold && italic == other.italic &&
                std::equal(text.begin(), text.begin() + length, other.text.begin());
        }
    };
    struct ShapedClusterKeyHash {
        size_t operator()(const ShapedClusterKey& key) const noexcept {
            size_t h = 1469598103934665603ull; // FNV-1a over the codepoints.
            for (uint8_t i = 0; i < key.length; ++i) {
                h ^= static_cast<size_t>(key.text[i]);
                h *= 1099511628211ull;
            }
            h ^= key.bold ? 0x9e3779b9u : 0u;
            h ^= key.italic ? 0x85ebca6bu : 0u;
            return h;
        }
    };
    std::unordered_map<ShapedClusterKey, ShapedCluster, ShapedClusterKeyHash> shaped_cache_;
    // Reused across shaping misses; hb_buffer_clear_contents() keeps the
    // allocation while resetting per-cluster state.
    util::HbBuffer shape_buffer_;
    CachedGlyph transient_glyph_;
    uint64_t next_atlas_key_{1};
    std::list<GlyphKey> glyph_lru_;
    std::unordered_map<GlyphKey, GlyphCacheEntry, GlyphKeyHash> glyph_cache_;
    // L1 lookup for printable ASCII: [bold * 2 + italic][cp - 0x20].
    struct AsciiGlyphSlot {
        GlyphCacheEntry* entry{nullptr};
    };
    mutable AsciiGlyphSlot ascii_glyph_table_[4][95]{};
    FastAsciiGlyph fast_ascii_table_[4][95]{};
    // 4096-slot interleaved L1 for non-ASCII codepoints. The folded index can
    // collide, so the parallel cp tag validates the hit.
    static constexpr size_t kNonAsciiL1Size = 4096;
    static constexpr size_t non_ascii_l1_slot(char32_t cp) noexcept {
        return static_cast<size_t>((static_cast<uint32_t>(cp) * 2654435761u) >> 20) &
               (kNonAsciiL1Size - 1);
    }
    struct NonAsciiL1Slot {
        const CachedGlyph* glyph{nullptr};
        char32_t cp{0};
    };
    mutable NonAsciiL1Slot non_ascii_l1_[4][kNonAsciiL1Size]{};
};

} // namespace gritty::render
