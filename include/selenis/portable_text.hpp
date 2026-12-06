// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "portable_images.hpp"
#include "portable_font.hpp"
#include "observed_font_layout.hpp"
#include <array>
#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace selenis {
using PortableTextOwnerId = std::uint64_t;
struct PortableTextFontGlyph {
    PortableImageId image = 0;
    double bearing_x = 0, bearing_y = 0, advance = 0;
    PixelRect source;
};
struct PortableTextSquarePulse {
    double from = 0, to = 0.5;
    std::optional<std::uint64_t> start;
    std::int32_t yoyo = -1;
    bool reverse = false;
};
struct PortableTextGlyph {
    std::uint32_t id = 0;
    PortableImageId image = 0;
    double bearing_x = 0, bearing_y = 0, advance = 0;
    PixelRect source;
    Point pen;
    Color tint;
    Sampling sampling = Sampling::nearest;
    double birth_opacity = 1, opacity = 1;
    bool advance_only = false, missing_font = false, observed_alpha = false;
    TextCharacterState birth_character, character;
    Affine2D layout;
    std::optional<float> tween_ordinal;
    bool ruby_annotation = false;
    std::optional<PortableTextFontGlyph> emphasis_glyph;
    Color emphasis_tint;
    std::optional<FloatRect> emphasis_solid;
    bool emphasized = false;
    double square_alpha = 0;
    std::optional<PortableTextSquarePulse> square_pulse;
};
struct PortableTextBlock {
    std::uint32_t first_id = 0;
    std::vector<PortableTextGlyph> glyphs;
    std::optional<MissingFontBlockMetrics> missing_font;
};
struct PortableTextActualBlock {
    TextBlockLayout layout;
    double opacity = 1;
    TextCharacterState character;
};
struct PortableTextTween {
    std::uint32_t glyph = 0;
    double from = 0, to = 0;
    std::uint32_t duration = 0, delay = 0;
    std::optional<std::uint64_t> start;
    bool observed_alpha = false;
    TextTweenProperty property = TextTweenProperty::alpha;
    bool finished = false; // Registered until the real manager phase.
    TextTweenTargetKind target_kind = TextTweenTargetKind::glyph;
    TextTweenEase ease = TextTweenEase::none;
    std::int32_t yoyo = 0;
    bool reverse = false;
    std::uint64_t registration = 0;
    float delay_rank = 0;
    bool reserved = true;
    bool ordinary_query_owned = true; // Independent from finished/manager retirement.
};
struct PortableTextOutgoingPage {
    bool prepared = false;
    std::uint64_t generation = 0;
    std::vector<PortableTextBlock> blocks;
    std::vector<PortableTextTween> tweens;
    std::optional<PixelRect> clip;
    std::vector<PortableTextActualBlock> actual_blocks;
    bool actual_blocks_dirty = false;
    std::vector<TextTweenDelayTables> delay_tables;
};
struct PortableTextMessage {
    PortableTextOwnerId owner = 0;
    std::optional<std::string> name; // nullopt is a retained, unnamed owner.
    bool prepared = false;
    std::uint32_t cursor = 0, next_glyph_id = 0;
    std::vector<PortableTextBlock> blocks;
    std::vector<PortableTextTween> tweens;
    std::optional<PixelRect> clip;
    std::uint64_t generation = 0;
    std::optional<PortableTextOutgoingPage> outgoing;
    std::vector<PortableTextActualBlock> actual_blocks;
    bool actual_blocks_dirty = false;
    std::vector<TextTweenDelayTables> delay_tables;
};
struct PortableOwnedTextState {
    std::string selected;
    std::optional<std::uint64_t> clock;
    std::vector<PortableTextMessage> messages;
    std::uint64_t next_tween = 1;
    std::uint64_t delay_random_state = UINT64_C(0x6a09e667f3bcc909);
    std::uint64_t next_delay_table = 1;
};
struct PortableContinuousTextPage {
    std::vector<ContinuousTextLine> lines{1};
    std::uint64_t generation = 0;
    std::optional<ObservedTextPage> observed; // Deep value, never shared_ptr.
};
struct PortableRetainedTextLayout { PortableContinuousTextPage page; FontStyle font; };
enum class PortableTextLayoutMode : std::uint8_t { none, provider, resolver, selector };
struct PortableTextLink {
    TextLinkId id = 0;
    ScriptTag event;
    std::vector<std::uint32_t> characters;
    bool enabled = true, hovered = false, square = false;
    std::array<std::uint32_t, 3> colors{};
};
struct PortableTextState {
    // v5 adds ordinary-query membership to each retained work. v4 keeps actual
    // Block receivers and GeneralEase registrations; prior byte layouts persist.
    static constexpr std::uint32_t current_version = 6;
    std::uint32_t version = current_version;
    PortableOwnedTextState text;
    TextPageGeometry geometry;
    PortableTextLayoutMode layout_mode = PortableTextLayoutMode::none;
    std::vector<std::string> stack;
    PortableFontState fonts;
    std::map<std::string, PortableContinuousTextPage, std::less<>> pages;
    std::map<std::string, bool, std::less<>> layered;
    std::map<std::string, std::array<std::vector<TextAlphaTween>, 4>, std::less<>> tween_configuration;
    PortableFontArchive font_archive;
    std::map<std::string, PortableFontSelection, std::less<>> backends;
    std::map<PortableTextOwnerId, PortableRetainedTextLayout> retained_layouts;
    std::map<PortableTextOwnerId, PortableRetainedTextLayout> outgoing_layouts;
    // v6: closed value-backed Link groups. Open collectors and callbacks are not portable.
    std::map<PortableTextOwnerId, std::vector<PortableTextLink>> links;
    TextLinkId next_link = 1;
};
// Process-local handoff to the Scene capture; never persisted in the DTO.
struct PortableTextCaptureBindings { std::map<TextOwnerId, PortableTextOwnerId> owners; };
struct PortableTextEnvironment {
    TextLayoutProvider provider;
    TextFontResolver font_resolver;
    TextFontSelector font_selector;
    FreeTypeFont* fonts = nullptr; // Isolated new Runtime's service, not archived.
    std::shared_ptr<LayerPropertyOwners> properties = {}; // Same isolated owner factory as Scene.
    FontStyle fresh_font;
};
struct PreparedPortableText {
    std::unique_ptr<TextLayers> text;
    std::map<PortableTextOwnerId, TextOwnerId> owners;
};
// Images are shared with Scene. Export publishes capture contexts only after success.
PortableTextState export_portable_text_state(const TextLayers& text,
    PortableImageCapture& images, const FreeTypeFont* fonts = nullptr,
    PortableTextCaptureBindings* captured = nullptr, TextLayersLimits limits = {});
// Builds a new owner candidate; font resources may be read and content-verified.
// The environment must belong to an isolated new Runtime. The Runtime publishes
// this candidate with Script/Scene/Audio/etc.; there is no live-target publish.
PreparedPortableText prepare_portable_text_layers(const PortableTextState& state,
    const PortableImageBindings& images, PortableTextEnvironment environment = {},
    TextLayersLimits limits = {});
std::size_t portable_owned_text_payload_bytes(const PortableOwnedTextState& state,
    const PortableImageBindings& images, OwnedTextLimits limits = {},
    std::uint32_t archive_version = PortableTextState::current_version);
std::size_t portable_text_payload_bytes(const PortableTextState& state,
    const PortableImageBindings& images, TextLayersLimits limits = {});
// Pure archive-catalog variants admit references/crops and expected RGBA byte
// charges before any resource reconstruction. They do not create image owners.
std::size_t portable_owned_text_payload_bytes(const PortableOwnedTextState& state,
    const PortableImages& catalog, OwnedTextLimits limits = {}, PortableImageLimits image_limits = {},
    std::uint32_t archive_version = PortableTextState::current_version);
std::size_t portable_text_payload_bytes(const PortableTextState& state,
    const PortableImages& catalog, TextLayersLimits limits = {}, PortableImageLimits image_limits = {});
} // namespace selenis
