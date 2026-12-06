// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include "font_state.hpp"
#include "render_types.hpp"
#include <cstddef>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
// Exact stored-string comparison, not atoi or a C-prefix comparison.
bool backlog_field_enabled(std::string_view value) noexcept;

struct BacklogLimits {
    std::size_t max_pages = 101;
    std::size_t max_tags_per_page = 1024;
    std::size_t max_annotation_bytes = 16 * 1024;
    std::size_t max_page_bytes = 256 * 1024;
    std::size_t max_total_bytes = 4 * 1024 * 1024;
};
struct BacklogPage {
    std::vector<ScriptTag> tags;
    // Caller supplies the resolved s.backlog.annotation from the real producer.
    std::string annotation;
    std::vector<FontStyle> start_fonts; // Typed project history baseline, not native wire data.
    // Add freezes the selected owner's logical polygon envelope before Clear.
    // Legacy script-only history has no such value, never a guessed draw bbox.
    std::optional<FloatRect> logical_bounds;
    // nullopt retains legacy Project origin; an engaged deque is the actual
    // recording-time font baseline, including an explicitly empty baseline.
    std::optional<FontStack> native_fonts;
    // Origin in the current immutable loaded BOWS archive. New and portable
    // pages have no native wire origin; eviction preserves surviving origins.
    std::optional<std::uint32_t> native_bow_page_index;
};
enum class BacklogAppendStatus { disabled, no_print, appended };
struct BacklogAppendResult {
    BacklogAppendStatus status = BacklogAppendStatus::disabled;
    std::size_t evicted_pages = 0;
};
// Stable project data, not the native serializer wire format. Restoring history
// preserves its exact captured tags even when recording/font inclusion is off.
struct BacklogSnapshot {
    std::vector<BacklogPage> pages; // Oldest first.
    bool write_enabled = false, include_font = false, menu_allowed = false;
};

// Owns script history, separate from diagnostic logs. No rendering or font ABI.
// Serial use only; all query results own their strings and tags.
class BacklogStore final {
public:
    static constexpr std::size_t maximum_pages = 101;
    static constexpr std::size_t maximum_payload_bytes = 4 * 1024 * 1024;
    explicit BacklogStore(BacklogLimits limits = {});
    BacklogStore(const BacklogStore&) = delete;
    BacklogStore& operator=(const BacklogStore&) = delete;
    BacklogStore(BacklogStore&&) = delete;
    BacklogStore& operator=(BacklogStore&&) = delete;

    // Missing mode resets to false. The initial false is a project default.
    void set_write_mode(std::optional<std::string_view> mode);
    void apply_writebacklog(const ScriptTag& tag);
    bool write_enabled() const noexcept { return write_enabled_; }
    // Policy only. append_page still validates the supplied mode.
    bool records_page(std::optional<std::string_view> per_page_mode) const noexcept;
    // Native menu permission is independent of recording. Missing allow enables;
    // the initial disabled value is project policy, not a native default claim.
    void apply_configuration(const ScriptTag& tag);
    bool menu_allowed() const noexcept { return menu_allowed_; }
    void restore_menu_permission(bool allowed) noexcept { menu_allowed_ = allowed; }
    void restore_configuration(bool write, bool include_font, bool menu) noexcept {
        write_enabled_ = write;
        include_font_ = include_font;
        menu_allowed_ = menu;
    }
    // Missing includefont preserves the current setting; initial false is project policy.
    void set_include_font(std::optional<std::string_view> value);
    bool include_font() const noexcept { return include_font_; }
    // Missing clear or exact "0" preserves history. Does not change either mode.
    bool consume_clear(std::optional<std::string_view> value);
    void clear() noexcept;

    // A completed real text batch: rp.backlog overrides the stored write mode.
    // Needs at least one exact print tag, even when its data is empty.
    // Filters font tags, attaches nonempty annotation, then owns a validated copy.
    // Oversized/malformed batches leave all retained entries/counters unchanged.
    BacklogAppendResult append_page(
        const BacklogPage& page,
        std::optional<std::string_view> per_page_mode = std::nullopt);
    std::size_t size() const noexcept { return pages_.size(); }
    std::size_t byte_count() const noexcept { return bytes_; }
    // Oldest page is index 0. Out-of-range returns nullopt, never a fake empty page.
    std::optional<BacklogPage> page(std::size_t index) const;
    std::optional<std::vector<ScriptTag>> tags(std::size_t index) const;
    // Owned oldest-first view snapshot; does not expose storage or replay script.
    std::vector<BacklogPage> snapshot_pages() const;
    BacklogSnapshot snapshot() const;
    // Validates an isolated candidate against this store's limits, then swaps.
    // No recording gate, font filtering, annotation injection or eviction runs.
    void restore_snapshot(const BacklogSnapshot& snapshot);
    void swap(BacklogStore& other) noexcept;
    const BacklogLimits& limits() const noexcept { return limits_; }
private:
    struct StoredPage { BacklogPage page; std::size_t bytes = 0; };
    BacklogLimits limits_;
    std::deque<StoredPage> pages_;
    std::size_t bytes_ = 0;
    bool write_enabled_ = false, include_font_ = false, menu_allowed_ = false;
};
} // namespace selenis
