#pragma once

#include "platform/pal_interfaces.hpp"

namespace gritty::platform::wayland {

// Fontconfig-backed counterpart to the macOS CoreText discovery step. Font
// files themselves are always opened and rasterized by FreeType/HarfBuzz;
// fontconfig only resolves family/style to a path plus face index.
class FontconfigFinder final : public IFontDiscovery {
public:
    FontconfigFinder() = default;
    ~FontconfigFinder() override = default;

    FontconfigFinder(const FontconfigFinder&) = delete;
    FontconfigFinder& operator=(const FontconfigFinder&) = delete;

    std::optional<FontMatch> find_font(const FontPattern& pattern) override;
    std::vector<FontMatch> fallback_chain(const FontPattern& pattern) override;
};

} // namespace gritty::platform::wayland
