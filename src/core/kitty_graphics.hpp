#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <functional>
#include <list>
#include <span>
#include <unordered_map>
#include <vector>
#include <optional>
#include "util/raii.hpp"
#include "util/mapped_buffer.hpp"

namespace gritty::core {

enum class KittyAction : uint8_t {
    Transmit = 't',
    TransmitAndDisplay = 'T',
    Put = 'p',
    Delete = 'd',
    Query = 'q',
};

enum class KittyMedium : char {
    Direct = 'd',
    File = 'f',
    TempFile = 't',
    SharedMem = 's',
};

enum class KittyFormat : uint8_t {
    Rgb = 24,
    Rgba = 32,
    Png = 100,
};

struct KittyPlacement {
    uint64_t uid{0};
    uint32_t image_id{0};
    uint32_t placement_id{0};
    int col{0};
    int row{0};
    int cols{0};
    int rows{0};
    int z_index{0}; // z < 0 below text, z >= 0 above text
    int src_x{0}, src_y{0}, src_w{0}, src_h{0}; // Pixel-space crop; 0 size means full image.
    int x_offset{0}, y_offset{0}; // Cell pixel offset (X, Y).
    int cursor_policy{1};
    bool alt_screen{false};
};

// A virtual placement created with U=1: it has no screen position and only
// defines the cell rectangle that Unicode placeholders resolve against.
struct KittyVirtualPlacement {
    uint32_t image_id{0};
    uint32_t placement_id{0};
    int cols{0};
    int rows{0};
    int z_index{0};
    int src_x{0}, src_y{0}, src_w{0}, src_h{0};
};

struct KittyImage {
    uint32_t id{0};
    // Monotonic identity of this bitmap. Re-transmitting the same image id
    // produces a new serial so render-side caches cannot alias old pixels.
    uint64_t serial{0};
    util::PixmanImage image;
    size_t byte_size{0};
    std::list<uint32_t>::iterator lru_it;
};

class KittyGraphicsEngine final {
public:
    static constexpr size_t kDefaultMaxMemoryBytes = size_t{320} << 20;
    static constexpr size_t kDefaultMaxImageBytes = size_t{128} << 20;

    explicit KittyGraphicsEngine(
        size_t max_memory_bytes = kDefaultMaxMemoryBytes,
        size_t max_image_bytes = kDefaultMaxImageBytes);
    ~KittyGraphicsEngine() = default;

    KittyGraphicsEngine(const KittyGraphicsEngine&) = delete;
    KittyGraphicsEngine& operator=(const KittyGraphicsEngine&) = delete;

    // Handle APC G sequence payload
    std::string process_apc_sequence(std::string_view payload, int cursor_col, int cursor_row);

    [[nodiscard]] const KittyImage* get_image(uint32_t image_id) const noexcept;
    [[nodiscard]] const std::vector<KittyPlacement>& placements() const noexcept { return placements_; }
    [[nodiscard]] size_t memory_bytes() const noexcept { return current_memory_; }
    [[nodiscard]] const std::vector<KittyVirtualPlacement>& virtual_placements() const noexcept { return virtual_placements_; }
    [[nodiscard]] const KittyVirtualPlacement* find_virtual_placement(
        uint32_t image_id, uint32_t placement_id) const noexcept;

    // Let the terminal own the render-side copy of placements and image
    // deletions (keeps the grid's scroll/erase hooks authoritative).
    using PlacementHandler = std::function<void(KittyPlacement& placement, pixman_image_t* image)>;
    using DeleteHandler = std::function<void(uint32_t image_id)>;
    using PlacementDeleteHandler = std::function<void(const KittyPlacement&)>;
    using ImageUpdateHandler = std::function<void(uint32_t image_id, pixman_image_t* image)>;
    using ClearImagesHandler = std::function<void()>;
    using VirtualPlacementChangeHandler = std::function<void()>;
    void set_placement_handler(PlacementHandler handler) { placement_handler_ = std::move(handler); }
    void set_delete_handler(DeleteHandler handler) { delete_handler_ = std::move(handler); }
    void set_placement_delete_handler(PlacementDeleteHandler handler) { placement_delete_handler_ = std::move(handler); }
    // Called after a successful store, including same-id replacement, so the
    // terminal can refresh direct PlacedImage bitmap references.
    void set_image_update_handler(ImageUpdateHandler handler) { image_update_handler_ = std::move(handler); }
    void set_clear_images_handler(ClearImagesHandler handler) { clear_images_handler_ = std::move(handler); }
    void set_virtual_placement_change_handler(VirtualPlacementChangeHandler handler) {
        virtual_placement_change_handler_ = std::move(handler);
    }

    void set_alt_screen(bool alt_screen) noexcept { active_alt_screen_ = alt_screen; }
    void delete_placements(const KittyPlacement& placement);
    void scroll_placements(int top, int bottom, int rows, bool alt_screen = false) noexcept;
    void clear_placements();
    void clear_placements_for_screen(bool alt_screen);
    void delete_image(uint32_t image_id);
    void clear();
    // Idle cleanup: drop retained capacity from chunked base64 transfers and
    // placement tables once no image is left on screen. Never called per frame.
    void release_temporary_buffers();

private:
    std::optional<util::PixmanImage> decode_image(
        std::span<const uint8_t> data,
        KittyFormat format,
        int width,
        int height,
        bool compressed
    );

    size_t max_memory_{kDefaultMaxMemoryBytes};
    size_t max_image_bytes_{kDefaultMaxImageBytes};
    size_t current_memory_{0};
    uint64_t next_image_serial_{1};
    uint32_t next_auto_id_{1};
    uint64_t next_placement_uid_{1};
    bool active_alt_screen_{false};

    struct PendingChunkTransmission {
        uint32_t image_id{0};
        uint32_t placement_id{0};
        KittyAction action{KittyAction::Transmit};
        KittyMedium medium{KittyMedium::Direct};
        KittyFormat format{KittyFormat::Rgba};
        bool compressed{false};
        int width{0};
        int height{0};
        int cols{0};
        int rows{0};
        int z_index{0};
        int unicode_placeholder{0};
        int quiet{0};
        int cursor_policy{1};
        char delete_target{'a'};
        bool has_delete_target{false};
        int src_x{0}, src_y{0}, src_w{0}, src_h{0};
        int x_offset{0}, y_offset{0};
        int64_t file_size{0}, file_offset{0};
        std::string buffer;
        bool in_progress{false};
    } pending_chunk_;

    struct KittyRequest {
        KittyAction action{KittyAction::Transmit};
        KittyMedium medium{KittyMedium::Direct};
        KittyFormat format{KittyFormat::Rgba};
        bool compressed{false};
        uint32_t image_id{0};
        bool has_image_id{false};
        uint32_t placement_id{0};
        int width{0}, height{0}, cols{0}, rows{0};
        int z_index{0}, unicode_placeholder{0}, quiet{0}, cursor_policy{1};
        char delete_target{'a'};
        bool has_delete_target{false};
        int src_x{0}, src_y{0}, src_w{0}, src_h{0};
        int x_offset{0}, y_offset{0};
        int64_t file_size{0}, file_offset{0};
        char feature{0};
        int more_data{0};
    };

    static KittyRequest parse_control(std::string_view control_part,
                                      const PendingChunkTransmission& pending);
    [[nodiscard]] bool image_is_referenced(uint32_t image_id) const noexcept;
    bool handle_delete(const KittyRequest& request, int cursor_col, int cursor_row);
    bool load_source(const KittyRequest& request, std::string_view payload,
                     std::vector<uint8_t>& decoded, util::MappedBuffer& mapping,
                     std::span<const uint8_t>& source) const;
    bool store_image(const KittyRequest& request, std::span<const uint8_t> source);

    PlacementHandler placement_handler_;
    DeleteHandler delete_handler_;
    PlacementDeleteHandler placement_delete_handler_;
    ImageUpdateHandler image_update_handler_;
    ClearImagesHandler clear_images_handler_;
    VirtualPlacementChangeHandler virtual_placement_change_handler_;
    std::unordered_map<uint32_t, KittyImage> images_;
    std::list<uint32_t> image_lru_;
    std::vector<KittyVirtualPlacement> virtual_placements_;
    std::vector<KittyPlacement> placements_;
};

} // namespace gritty::core
