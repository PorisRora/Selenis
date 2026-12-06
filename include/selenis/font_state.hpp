// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
inline constexpr std::string_view platform_default_font_face = "platform:default";
struct PortableFontState;
struct FontLayoutProperties {
    std::optional<int> left, top, width, height;
    std::optional<unsigned> ruby_size;
    std::optional<int> space_top, space_middle, space_bottom;
    int kerning = 0, ruby_kerning = 0;
    std::optional<std::string> align;
    bool operator==(const FontLayoutProperties& other) const noexcept;
    bool operator!=(const FontLayoutProperties& other) const noexcept { return !(*this == other); }
};
struct FontStyle {
    std::string face;
    unsigned size = 24;
    unsigned shadow = 0, outline = 0;
    unsigned ruby_shadow = 0, ruby_outline = 0;
    std::string ruby_face;
    FontLayoutProperties layout;
    bool hung = false;
    unsigned overflow = 0; // Stack policy: zero queues the unaccepted print suffix.
    std::uint32_t color = 0xffffff, shadow_color = 0, outline_color = 0;
    unsigned flags = 0;
    // CFontProperty's ordinary character birth properties, stored binary32.
    float alpha = 1, rotate = 0, xscale = 1, yscale = 1;
    bool vertical = false;
    bool operator==(const FontStyle& other) const noexcept;
    bool operator!=(const FontStyle& other) const noexcept { return !(*this == other); }
};
using FontStack = std::vector<FontStyle>;
void validate_font_style(const FontStyle& style);
// Reconstructs every admitted FontStyle field for history tag output. Absent
// layout overrides stay absent; exact page replay seeds the typed stack first.
ScriptTag font_style_tag(const FontStyle& style, bool replace_top = false);

// A copyable, serial value owner. No resource reads, callbacks or font loading.
// Every mutation stages privately and publishes by nonthrowing swap.
class FontState final {
public:
    static constexpr std::size_t maximum_messages = 512;
    static constexpr std::size_t maximum_stack = 256;
    static constexpr std::size_t maximum_bytes = 4 * 1024 * 1024;
    static constexpr std::size_t maximum_message_bytes = 256;
    static constexpr std::size_t maximum_face_bytes = 1024;
    static constexpr unsigned maximum_size = 512;

    FontState();
    explicit FontState(FontStyle fresh);
    FontState(const FontState&) = default;
    FontState& operator=(const FontState& other);
    FontState(FontState&&) noexcept = default;
    FontState& operator=(FontState&&) noexcept = default;
    void swap(FontState& other) noexcept;

    bool handles(std::string_view command) const noexcept;
    void apply(const ScriptTag& tag, std::string_view message);
    // Missing-message reads do not register it: current returns global defaults,
    // while the two stack queries return an immutable empty stack.
    const FontStyle& current(std::string_view message) const;
    const FontStack& stack(std::string_view message) const;
    const FontStack& page_start(std::string_view message) const;
    // Explicit creation seeds both stacks with the current global defaults.
    // Direct font on an unregistered message exercises the native empty-stack
    // branch: it pushes one modified default, with the old default page baseline.
    void ensure_message(std::string_view message);
    void clone_message(std::string_view source, std::string_view destination, bool copy);
    // Copies the complete active stack; does not reset active styles or glyphs.
    void start_page(std::string_view message);
    // History replay seeds a private empty page with its captured stack. Empty
    // historical metadata selects the current defaults, rather than an empty
    // stack. Each style uses the complete admitted typed FontStyle validation.
    void restore_page_fonts(std::string_view message, const FontStack& fonts);
    const FontStyle& defaults() const noexcept { return defaults_; }
    bool has_nondefault_state() const noexcept;
    std::size_t message_count() const noexcept { return messages_.size(); }
    std::size_t byte_count() const noexcept;
    PortableFontState export_portable_state() const;
    // Exact typed stacks, independent of tag replay; validates before swap.
    void import_portable_state(const PortableFontState& state);
private:
    struct Message {
        FontStack active;
        FontStack page_start;
    };
    FontStyle fresh_;
    FontStyle defaults_;
    std::map<std::string, Message, std::less<>> messages_;
    static std::size_t stack_bytes(const Message& message) noexcept;
    void replace_message(std::string_view name, Message replacement);
    void check_budget() const;
};
} // namespace selenis
