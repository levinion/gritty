#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <pixman.h>
#include "util/raii.hpp"

namespace gritty::util {

// Copies the pixels covered by stale (minus overwrite_region, if any) from src
// into dst. Full-width bands with matching strides are copied in one memcpy so
// inter-row padding does not force per-row calls. Returns bytes copied.
[[nodiscard]] inline size_t repair_pixels_from(
    PixmanImage& dst,
    const PixmanImage& src,
    const PixmanRegion& stale,
    const PixmanRegion* overwrite_region = nullptr
) noexcept {
    PixmanRegion filtered;
    const pixman_region32_t* repair_region = stale.get();
    if (overwrite_region != nullptr && !overwrite_region->empty()) {
        pixman_region32_subtract(
            filtered.get(),
            const_cast<pixman_region32_t*>(stale.get()),
            const_cast<pixman_region32_t*>(overwrite_region->get()));
        repair_region = filtered.get();
    }
    int count = 0;
    const auto* boxes = pixman_region32_rectangles(
        const_cast<pixman_region32_t*>(repair_region), &count);
    const int dst_stride = dst.stride();
    const int src_stride = src.stride();
    const int dst_width = dst.width();
    auto* dst_data = reinterpret_cast<uint8_t*>(dst.data());
    const auto* src_data = reinterpret_cast<const uint8_t*>(src.data());
    size_t copied = 0;
    for (int i = 0; i < count; ++i) {
        const auto& box = boxes[i];
        if (box.y2 <= box.y1 || box.x2 <= box.x1) continue;
        if (box.x1 == 0 && box.x2 == dst_width && dst_stride == src_stride) {
            // Full-width rectangles have no inter-row padding to preserve:
            // copy the whole band in one call (stride * (rows - 1) + row_bytes).
            const size_t stride = static_cast<size_t>(dst_stride);
            const size_t row_bytes = static_cast<size_t>(box.x2 - box.x1) * 4;
            const size_t rows = static_cast<size_t>(box.y2 - box.y1);
            const size_t span_bytes = (rows - 1) * stride + row_bytes;
            const size_t offset = static_cast<size_t>(box.y1) * stride;
            std::memcpy(dst_data + offset, src_data + offset, span_bytes);
            copied += span_bytes;
            continue;
        }
        const size_t bytes = static_cast<size_t>(box.x2 - box.x1) * 4;
        for (int y = box.y1; y < box.y2; ++y) {
            auto* dst_row = dst_data + static_cast<size_t>(y) * dst_stride +
                static_cast<size_t>(box.x1) * 4;
            const auto* src_row = src_data + static_cast<size_t>(y) * src_stride +
                static_cast<size_t>(box.x1) * 4;
            std::memcpy(dst_row, src_row, bytes);
            copied += bytes;
        }
    }
    return copied;
}

// Adds presented damage to a buffer's stale region, clipping it to the frame
// and falling back to the full frame if the region grows too complex.
inline void add_stale_damage(
    PixmanRegion& stale,
    const PixmanRegion* damage,
    int width,
    int height
) noexcept {
    if (!damage ||
        !pixman_region32_union(stale.get(), stale.get(),
            const_cast<pixman_region32_t*>(damage->get()))) {
        stale.clear();
        stale.union_rect(0, 0, static_cast<unsigned>(width), static_cast<unsigned>(height));
        return;
    }
    if (!pixman_region32_intersect_rect(stale.get(), stale.get(), 0, 0, width, height) ||
        pixman_region32_n_rects(stale.get()) > 64) {
        stale.clear();
        stale.union_rect(0, 0, static_cast<unsigned>(width), static_cast<unsigned>(height));
    }
}

} // namespace gritty::util

