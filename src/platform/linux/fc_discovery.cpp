#include "platform/linux/fc_discovery.hpp"

#include <algorithm>
#include <fontconfig/fontconfig.h>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace gritty::platform::wayland {
namespace {

struct FcPatternDeleter {
    void operator()(FcPattern* pattern) const noexcept {
        if (pattern) FcPatternDestroy(pattern);
    }
};

struct FcFontSetDeleter {
    void operator()(FcFontSet* set) const noexcept {
        if (set) FcFontSetDestroy(set);
    }
};

using PatternPtr = std::unique_ptr<FcPattern, FcPatternDeleter>;
using FontSetPtr = std::unique_ptr<FcFontSet, FcFontSetDeleter>;

PatternPtr make_pattern(const FontPattern& pattern) {
    PatternPtr pat(FcPatternCreate());
    if (!pat) return {};

    if (!pattern.family.empty() &&
        !FcPatternAddString(pat.get(), FC_FAMILY,
            reinterpret_cast<const FcChar8*>(pattern.family.c_str()))) {
        return {};
    }
    FcPatternAddInteger(pat.get(), FC_WEIGHT,
        pattern.bold ? FC_WEIGHT_BOLD : FC_WEIGHT_REGULAR);
    FcPatternAddInteger(pat.get(), FC_SLANT,
        pattern.italic ? FC_SLANT_ITALIC : FC_SLANT_ROMAN);

    FcConfig* config = FcConfigGetCurrent();
    if (!config) return {};
    if (!FcConfigSubstitute(config, pat.get(), FcMatchPattern)) return {};
    FcDefaultSubstitute(pat.get());
    return pat;
}

std::optional<FontMatch> match_from_pattern(FcPattern* pattern) {
    if (!pattern) return std::nullopt;

    FcChar8* file = nullptr;
    if (FcPatternGetString(pattern, FC_FILE, 0, &file) != FcResultMatch || !file) {
        return std::nullopt;
    }
    FontMatch match;
    match.path = reinterpret_cast<const char*>(file);
    if (match.path.empty()) return std::nullopt;

    int face_index = 0;
    if (FcPatternGetInteger(pattern, FC_INDEX, 0, &face_index) == FcResultMatch) {
        match.face_index = face_index;
    }

    FcChar8* postscript = nullptr;
    if (FcPatternGetString(pattern, FC_POSTSCRIPT_NAME, 0, &postscript) ==
            FcResultMatch &&
        postscript) {
        match.postscript_name = reinterpret_cast<const char*>(postscript);
    }
    return match;
}

} // namespace

std::optional<FontMatch> FontconfigFinder::find_font(const FontPattern& pattern) {
    PatternPtr pat = make_pattern(pattern);
    if (!pat) return std::nullopt;

    FcConfig* config = FcConfigGetCurrent();
    if (!config) return std::nullopt;

    FcResult result = FcResultNoMatch;
    PatternPtr matched(FcFontMatch(config, pat.get(), &result));
    if (!matched) return std::nullopt;

    // Never bind Regular as Bold/Italic: FontEngine applies FreeType
    // synthesis when no real face is installed. Fontconfig happily returns
    // the closest regular face instead of failing the match.
    int weight = FC_WEIGHT_REGULAR;
    FcPatternGetInteger(matched.get(), FC_WEIGHT, 0, &weight);
    if (pattern.bold && weight < FC_WEIGHT_SEMIBOLD) return std::nullopt;

    int slant = FC_SLANT_ROMAN;
    FcPatternGetInteger(matched.get(), FC_SLANT, 0, &slant);
    if (pattern.italic && slant == FC_SLANT_ROMAN) return std::nullopt;

    return match_from_pattern(matched.get());
}

std::vector<FontMatch> FontconfigFinder::fallback_chain(const FontPattern& pattern) {
    std::vector<FontMatch> results;
    PatternPtr pat = make_pattern(pattern);
    if (!pat) return results;

    FcConfig* config = FcConfigGetCurrent();
    if (!config) return results;

    FcResult result = FcResultNoMatch;
    FontSetPtr set(FcFontSort(config, pat.get(), FcTrue, nullptr, &result));
    if (!set) return results;

    std::set<std::tuple<std::string, int, std::string>> seen;
    constexpr size_t kMaxFallbacks = 64;
    results.reserve(std::min<size_t>(static_cast<size_t>(set->nfont), kMaxFallbacks));
    for (int i = 0; i < set->nfont && results.size() < kMaxFallbacks; ++i) {
        auto match = match_from_pattern(set->fonts[i]);
        if (!match) continue;
        auto key = std::make_tuple(match->path, match->face_index, match->postscript_name);
        if (!seen.insert(std::move(key)).second) continue;
        results.push_back(std::move(*match));
    }
    return results;
}

} // namespace gritty::platform::wayland
