// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/command_policy.hpp"
#include "selenis/backlog.hpp"
#include <cmath>
#include <stdexcept>
#include <utility>

namespace selenis {
namespace {
constexpr std::size_t mode_bytes = 16 * 1024;
constexpr std::size_t page_overhead = 32, tag_overhead = 32;
void check_bounds(const std::optional<FloatRect>& bounds) {
    if (!bounds) return;
    for (const auto value : {bounds->x, bounds->y, bounds->width, bounds->height})
        if (!std::isfinite(value) || std::abs(value) > 1000000 || static_cast<double>(static_cast<float>(value)) != value)
            throw std::invalid_argument("history logical envelope requires bounded binary32 values");
    if (bounds->width <= 0 || bounds->height <= 0)
        throw std::invalid_argument("history logical envelope requires positive ordinary dimensions");
}
void check_mode(std::optional<std::string_view> value) {
    if (value && value->size() > mode_bytes)
        throw std::length_error("backlog field exceeds project 16-KiB bound");
}
bool font_tag(std::string_view name) noexcept {
    return name == "font" || name == "/font" || name == "fontinit";
}
void add_bytes(std::size_t& bytes, std::size_t amount, std::size_t limit) {
    if (amount > limit - bytes)
        throw std::length_error("backlog page exceeds project byte budget");
    bytes += amount;
}
void add_font_bytes(std::size_t& bytes, const FontStyle& font, std::size_t limit) {
    validate_font_style(font);
    add_bytes(bytes, 64 + font.face.size() + font.ruby_face.size()
        + (font.layout.align ? font.layout.align->size() : 0), limit);
}
void add_native_font_bytes(std::size_t& bytes, const std::optional<FontStack>& fonts,
                           std::size_t limit) {
    if (!fonts) return;
    if (fonts->size() > FontState::maximum_stack)
        throw std::length_error("backlog selected history font baseline exceeds budget");
    add_bytes(bytes, 4, limit);
    for (const auto& font : *fonts) add_font_bytes(bytes, font, limit);
}
}

bool backlog_field_enabled(std::string_view value) noexcept { return value != "0"; }

BacklogStore::BacklogStore(BacklogLimits limits) : limits_(limits) {
    if (!limits_.max_pages || limits_.max_pages > maximum_pages
        || !limits_.max_tags_per_page || limits_.max_tags_per_page > 1024
        || limits_.max_annotation_bytes > mode_bytes
        || limits_.max_page_bytes < page_overhead
        || limits_.max_page_bytes > 256 * 1024
        || limits_.max_total_bytes < limits_.max_page_bytes
        || limits_.max_total_bytes > maximum_payload_bytes)
        throw std::invalid_argument("invalid project backlog limits");
}

void BacklogStore::set_write_mode(std::optional<std::string_view> mode) {
    check_mode(mode);
    write_enabled_ = mode && backlog_field_enabled(*mode);
}

void BacklogStore::apply_writebacklog(const ScriptTag& tag) {
    validate_tag(tag);
    if (tag.name != "writebacklog")
        throw std::invalid_argument("backlog write mode requires writebacklog");
    // The native command consumes only mode; unrelated expanded fields have no
    // effect. The ordinary tag boundary still validates all field budgets.
    const auto mode = tag.parameters.find("mode");
    set_write_mode(mode == tag.parameters.end() ? std::nullopt
        : std::optional<std::string_view>(mode->second));
}

void BacklogStore::set_include_font(std::optional<std::string_view> value) {
    check_mode(value);
    if (value) include_font_ = backlog_field_enabled(*value);
}

void BacklogStore::apply_configuration(const ScriptTag& tag) {
    validate_tag(tag);
    if (tag.name != "backlog")
        throw std::invalid_argument("backlog configuration requires backlog");
    for (const auto& field : tag.parameters) {
        if (event_routing_field(tag, field.first)) continue;
        if (field.first != "allow" && field.first != "includefont" && field.first != "clear")
            { if (!command_log_and_return) throw std::invalid_argument("unsupported backlog menu/layout field"); }
        check_mode(field.second);
    }
    const auto allow = tag.parameters.find("allow");
    const auto font = tag.parameters.find("includefont");
    const auto clear_field = tag.parameters.find("clear");
    // All validation precedes publishing flags or destroying owned history.
    menu_allowed_ = allow == tag.parameters.end() || backlog_field_enabled(allow->second);
    if (font != tag.parameters.end()) include_font_ = backlog_field_enabled(font->second);
    if (clear_field != tag.parameters.end() && backlog_field_enabled(clear_field->second)) clear();
}

bool BacklogStore::consume_clear(std::optional<std::string_view> value) {
    check_mode(value);
    if (!value || !backlog_field_enabled(*value)) return false;
    clear();
    return true;
}

void BacklogStore::clear() noexcept { pages_.clear(); bytes_ = 0; }

bool BacklogStore::records_page(std::optional<std::string_view> per_page_mode) const noexcept {
    return per_page_mode ? backlog_field_enabled(*per_page_mode) : write_enabled_;
}
BacklogAppendResult BacklogStore::append_page(
    const BacklogPage& page, std::optional<std::string_view> per_page_mode) {
    check_mode(per_page_mode);
    if (!records_page(per_page_mode))
        return {BacklogAppendStatus::disabled, 0};
    check_bounds(page.logical_bounds);
    if (page.tags.size() > limits_.max_tags_per_page)
        throw std::length_error("backlog page exceeds project tag budget");
    if (page.annotation.size() > limits_.max_annotation_bytes)
        throw std::length_error("backlog annotation exceeds project byte budget");

    bool has_print = false;
    std::size_t bytes = page_overhead;
    if (page.logical_bounds) add_bytes(bytes, sizeof(FloatRect), limits_.max_page_bytes);
    add_bytes(bytes, page.annotation.size(), limits_.max_page_bytes);
    if (page.start_fonts.size() > 256) throw std::length_error("backlog initial font stack exceeds budget");
    for (const auto& font : page.start_fonts) {
        add_font_bytes(bytes, font, limits_.max_page_bytes);
    }
    add_native_font_bytes(bytes, page.native_fonts, limits_.max_page_bytes);
    for (const auto& tag : page.tags) {
        const auto payload = validate_tag(tag);
        if (!include_font_ && font_tag(tag.name)) continue;
        has_print = has_print || tag.name == "print";
        auto final_payload = payload;
        if (tag.name == "print" && !page.annotation.empty()) {
            const auto annotation = tag.parameters.find("annotation");
            if (annotation == tag.parameters.end()) {
                if (tag.parameters.size() == 128)
                    throw std::length_error("backlog annotation exceeds tag parameter budget");
                final_payload += 10;
            } else final_payload -= annotation->second.size();
            final_payload += page.annotation.size();
        }
        add_bytes(bytes, tag_overhead, limits_.max_page_bytes);
        add_bytes(bytes, final_payload, limits_.max_page_bytes);
    }
    if (!has_print) return {BacklogAppendStatus::no_print, 0};

    StoredPage staged;
    staged.page.annotation = page.annotation;
    staged.page.start_fonts = page.start_fonts;
    staged.page.logical_bounds = page.logical_bounds;
    staged.page.native_fonts = page.native_fonts;
    staged.page.tags.reserve(page.tags.size());
    for (const auto& tag : page.tags) {
        if (!include_font_ && font_tag(tag.name)) continue;
        staged.page.tags.push_back(tag);
        auto& copied = staged.page.tags.back();
        if (copied.name == "print" && !page.annotation.empty())
            copied.parameters["annotation"] = page.annotation;
        // The added annotation must satisfy the same ingress bounds as other fields.
        validate_tag(copied);
    }
    staged.bytes = bytes;

    auto retained_bytes = bytes_;
    auto retained_pages = pages_.size();
    std::size_t evicted = 0;
    for (const auto& old : pages_) {
        if (retained_pages < limits_.max_pages
            && bytes <= limits_.max_total_bytes - retained_bytes) break;
        retained_bytes -= old.bytes;
        --retained_pages;
        ++evicted;
    }
    // Stage the owning allocation before discarding any old page.
    pages_.push_back(std::move(staged));
    for (std::size_t i = 0; i < evicted; ++i) pages_.pop_front();
    bytes_ = retained_bytes + bytes;
    return {BacklogAppendStatus::appended, evicted};
}

std::optional<BacklogPage> BacklogStore::page(std::size_t index) const {
    if (index >= pages_.size()) return std::nullopt;
    return pages_[index].page;
}

std::optional<std::vector<ScriptTag>> BacklogStore::tags(std::size_t index) const {
    if (index >= pages_.size()) return std::nullopt;
    return pages_[index].page.tags;
}
std::vector<BacklogPage> BacklogStore::snapshot_pages() const {
    std::vector<BacklogPage> result;
    result.reserve(pages_.size());
    for (const auto& page : pages_) result.push_back(page.page);
    return result;
}
BacklogSnapshot BacklogStore::snapshot() const {
    return {snapshot_pages(), write_enabled_, include_font_, menu_allowed_};
}
void BacklogStore::restore_snapshot(const BacklogSnapshot& snapshot) {
    BacklogStore candidate(limits_);
    if (snapshot.pages.size() > limits_.max_pages)
        throw std::length_error("backlog snapshot exceeds project page budget");
    for (const auto& page : snapshot.pages) {
        check_bounds(page.logical_bounds);
        if (page.tags.size() > limits_.max_tags_per_page
            || page.annotation.size() > limits_.max_annotation_bytes
            || page.start_fonts.size() > FontState::maximum_stack)
            throw std::length_error("backlog snapshot page exceeds project budget");
        std::size_t bytes = page_overhead;
        if (page.logical_bounds) add_bytes(bytes, sizeof(FloatRect), limits_.max_page_bytes);
        add_bytes(bytes, page.annotation.size(), limits_.max_page_bytes);
        for (const auto& font : page.start_fonts) {
            add_font_bytes(bytes, font, limits_.max_page_bytes);
        }
        add_native_font_bytes(bytes, page.native_fonts, limits_.max_page_bytes);
        bool has_print = false;
        for (const auto& tag : page.tags) {
            has_print = has_print || tag.name == "print";
            add_bytes(bytes, tag_overhead, limits_.max_page_bytes);
            add_bytes(bytes, validate_tag(tag), limits_.max_page_bytes);
        }
        if (!has_print) throw std::invalid_argument("backlog snapshot page has no captured print");
        add_bytes(candidate.bytes_, bytes, limits_.max_total_bytes);
        candidate.pages_.push_back({page, bytes});
    }
    candidate.write_enabled_ = snapshot.write_enabled;
    candidate.include_font_ = snapshot.include_font;
    candidate.menu_allowed_ = snapshot.menu_allowed;
    swap(candidate);
}
void BacklogStore::swap(BacklogStore& other) noexcept {
    using std::swap;
    swap(limits_, other.limits_);
    pages_.swap(other.pages_);
    swap(bytes_, other.bytes_);
    swap(write_enabled_, other.write_enabled_);
    swap(include_font_, other.include_font_);
    swap(menu_allowed_, other.menu_allowed_);
}
} // namespace selenis
