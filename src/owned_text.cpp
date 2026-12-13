// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/owned_text.hpp"
#include "font_glyph_validation.hpp"
#include "borrowed_pointer_set.hpp"
#include "selenis/font_state.hpp"
#include "selenis/portable_text.hpp"
#include "selenis/layer_event_owner.hpp"
#include "selenis/text_polygons.hpp"
#include "selenis/ordinary_layer_cache.hpp"
#include <algorithm>
#include <array>
#include <bitset>
#include <cfenv>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <cstring>
#include <type_traits>
#include <utility>

namespace selenis {
static_assert(OwnedTextLimits{}.max_messages == FontState::maximum_messages);
TextTweenEase parse_text_tween_ease(std::string_view token) noexcept {
    return parse_general_ease(token);
}
namespace {
float polygon_float(double value) {
    const float narrowed = static_cast<float>(value);
    if (!std::isfinite(narrowed) || std::abs(narrowed) > 1000000)
        throw std::invalid_argument("logical polygon exceeds bounded binary32 coordinates");
    return narrowed;
}
Point polygon_point(float x, float y, const Affine2D& transform) {
    const auto a = polygon_float(transform.a), b = polygon_float(transform.b);
    const auto c = polygon_float(transform.c), d = polygon_float(transform.d);
    const auto tx = polygon_float(transform.tx), ty = polygon_float(transform.ty);
    return {polygon_float(std::fma(a, x, c * y) + tx), polygon_float(std::fma(b, x, d * y) + ty)};
}
}
TextPolygon make_text_polygon(float left, float top, float right, float bottom, Affine2D transform) {
    validate_affine(transform);
    left = polygon_float(left); top = polygon_float(top); right = polygon_float(right); bottom = polygon_float(bottom);
    TextPolygon result;
    result.points[0] = polygon_point(left, top, transform);
    result.points[1] = polygon_point(right, top, transform);
    result.points[2] = polygon_point(right, bottom, transform);
    result.points[3] = polygon_point(left, bottom, transform);
    result.points[4] = result.points[0]; return result;
}
void validate_text_polygon(const TextPolygon& polygon) {
    for (const auto point : polygon.points) { (void)polygon_float(point.x); (void)polygon_float(point.y); }
    if (polygon.points[0].x != polygon.points[4].x || polygon.points[0].y != polygon.points[4].y)
        throw std::invalid_argument("logical polygon must retain its closed endpoint");
}
TextPolygon transform_text_polygon(const TextPolygon& polygon, Affine2D transform) {
    validate_text_polygon(polygon); validate_affine(transform); TextPolygon result;
    for (unsigned i = 0; i < 4; ++i)
        result.points[i] = polygon_point(polygon_float(polygon.points[i].x), polygon_float(polygon.points[i].y), transform);
    result.points[4] = result.points[0]; return result;
}
std::optional<FloatRect> text_polygon_envelope(const std::vector<TextPolygon>& polygons) {
    if (polygons.size() > 65536) throw std::length_error("logical polygon count exceeds project bound");
    if (polygons.empty()) return {};
    float left = std::numeric_limits<float>::max(), top = left, right = -left, bottom = -left;
    for (const auto& polygon : polygons) { validate_text_polygon(polygon);
        for (const auto point : polygon.points) {
            left = std::min(left, polygon_float(point.x)); top = std::min(top, polygon_float(point.y));
            right = std::max(right, polygon_float(point.x)); bottom = std::max(bottom, polygon_float(point.y));
        }
    }
    return FloatRect{left, top, polygon_float(right - left + 1), polygon_float(bottom - top + 1)};
}
bool text_polygon_contains(const TextPolygon& polygon, Point point) {
    validate_text_polygon(polygon); (void)polygon_float(point.x); (void)polygon_float(point.y);
    int direction = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const auto a = polygon.points[i], b = polygon.points[i + 1];
        const double cross = (b.x - a.x) * (point.y - a.y) - (b.y - a.y) * (point.x - a.x);
        const int next = cross > 0 ? 1 : cross < 0 ? -1 : 0;
        if (next && direction && next != direction) return false;
        if (next) direction = next;
    }
    if (!direction) throw std::logic_error("degenerate logical polygon point-hit is outside the supported query");
    return true;
}
TextGlyphOwner::TextGlyphOwner(std::shared_ptr<LayerPropertyOwners> properties)
    : properties_(std::move(properties)) {
    if (!properties_) throw std::invalid_argument("CPU glyph child requires its actual property factory");
}
std::shared_ptr<TextGlyphOwner> TextGlyphOwner::create(std::shared_ptr<LayerPropertyOwners> properties, SceneNode node) {
    auto result = std::shared_ptr<TextGlyphOwner>(new TextGlyphOwner(std::move(properties)));
    result->factory_cache_lineage_ = !node.ordinary_cache;
    LayerPropertyValue value; value.node = std::move(node);
    if (value.node.properties.transform.a != 1 || value.node.properties.transform.b != 0
        || value.node.properties.transform.c != 0 || value.node.properties.transform.d != 1)
        throw std::invalid_argument("CPU glyph child factory requires its actual bearing translation");
    value.transform.position = {value.node.properties.transform.tx, value.node.properties.transform.ty};
    if (value.node.image) value.surface = {LayerSurfaceAvailability::available, value.node.image, {}};
    result->property_ = result->properties_->create(std::move(value));
    result->remember_factory_cache();
    return result;
}
std::shared_ptr<LayerOwnedChild> TextGlyphOwner::clone_owner(bool copy_state) const {
    auto result = std::shared_ptr<TextGlyphOwner>(new TextGlyphOwner(properties_));
    // A true copy cannot turn an external cache edit into factory provenance.
    result->factory_cache_lineage_ = !copy_state || retains_factory_cache();
    result->property_ = copy_state ? properties_->copy_property(property_) : properties_->create(LayerPropertyValue{});
    result->remember_factory_cache();
    return result;
}
LayerPropertyView TextGlyphOwner::property(bool) const { return property_; }
void TextGlyphOwner::remember_factory_cache() noexcept {
    properties_->mark_text_glyph(property_);
    const auto* value = property_.value_readonly();
    factory_cache_owner_ = value->node.ordinary_cache;
    factory_cache_image_ = value->cache.image;
    factory_cache_availability_ = value->cache.availability;
}
bool TextGlyphOwner::retains_factory_cache() const noexcept {
    const auto* value = property_.value_readonly();
    if (!factory_cache_lineage_ || !value || value->cache.source_owner
        || value->cache.availability != factory_cache_availability_) return false;
    const auto same_alias = [](const auto& recorded, const auto& actual) {
        return !recorded.owner_before(actual) && !actual.owner_before(recorded)
            && recorded.lock().get() == actual.get();
    };
    if (!same_alias(factory_cache_owner_, value->node.ordinary_cache)
        || !same_alias(factory_cache_image_, value->cache.image)) return false;
    const auto& node = value->node;
    const auto& owner = node.ordinary_cache;
    if (!owner || !owner->image()) return true;
    const auto* input = owner->retained_input();
    if (!input) return false;
    const auto same_rectangle = [](const auto& a, const auto& b) {
        return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
    };
    const auto same_optional_rectangle = [&](const auto& a, const auto& b) {
        return bool(a) == bool(b) && (!a || same_rectangle(*a, *b));
    };
    // A retained key is not provenance by itself: assigning another warm cache
    // into this same cell must not admit another glyph's source or crop.
    // Parent/Text transform, clip and tint may differ across real Displays;
    // caches with the same fixed glyph inputs are rebuildable internal state.
    const auto& a = input->style; const auto& b = node.style;
    return input->image == node.image && input->source_owner == node.source_owner
        && !input->captured_source_revision
        && same_rectangle(input->bounds, node.bounds)
        && same_optional_rectangle(input->source, node.source)
        && same_optional_rectangle(input->source_rectangle, node.source_rectangle)
        && input->sampling == node.sampling && input->surface_format == node.surface_format
        && input->ordinary_mask == node.ordinary_mask && !input->rule_transition
        && a.mode == b.mode && a.color_key == b.color_key
        && a.mask_vague == b.mask_vague && a.mask_step == b.mask_step
        && a.negative == b.negative && a.grayscale == b.grayscale;
}
void TextGlyphOwner::project(Scene& destination, SceneNodeId parent, SceneNodeId& next_id, bool) const {
    if (!next_id || next_id == UINT64_MAX) throw std::overflow_error("CPU glyph projection identity exhausted");
    destination.create(next_id++, property_.snapshot().node, parent);
}
namespace {
struct SquareLinkPulse {
    double from = 0, to = 0.5;
    std::optional<std::uint64_t> start;
    int yoyo = -1;
    bool reverse = false;
};
struct Glyph {
    std::uint32_t id; PreparedTextGlyph input; double opacity; bool observed_alpha = false;
    TextCharacterState character;
    bool emphasized = false;
    double square_alpha = 0;
    std::optional<SquareLinkPulse> square_pulse;
    TextGlyphChildren children;
    bool link_character = false; // Child class survives secondary-owner transfer.
};
struct Block {
    std::uint32_t first;
    std::vector<Glyph> glyphs;
    std::optional<MissingFontBlockMetrics> missing_font;
};
struct Tween {
    std::uint32_t glyph;
    double from, to;
    std::uint32_t duration, delay;
    std::optional<std::uint64_t> start;
    bool observed_alpha = false;
    bool finished = false; // Still registered until the manager phase in advance.
    TextTweenProperty property = TextTweenProperty::alpha;
    TextTweenEase ease = TextTweenEase::none;
    std::int32_t yoyo = 0;
    bool reverse = false;
    TextTweenTargetKind target_kind = TextTweenTargetKind::glyph;
    std::uint64_t registration = 0;
    float delay_rank = 0;
    bool reserved = true;
    // Ordinary query membership of this existing manager handle. Its finished
    // marker and manager lifetime are independent. Clear queries ignore it.
    bool ordinary_query_owned = true;
};
using ActualBlock = TextBlockReceiverSnapshot;
struct OutgoingPage {
    bool prepared = false;
    std::uint64_t generation = 0;
    std::vector<Block> blocks;
    std::vector<Tween> tweens;
    std::optional<PixelRect> clip;
    std::vector<ActualBlock> actual_blocks;
    std::vector<TextTweenDelayTables> delay_tables;
    bool actual_blocks_dirty = false;
};
struct Message {
    TextOwnerId owner = 0;
    bool prepared = false;
    std::uint32_t cursor = 0, next = 0;
    std::vector<Block> blocks;
    std::vector<Tween> tweens;
    std::optional<PixelRect> clip;
    std::uint64_t generation = 0;
    std::optional<OutgoingPage> outgoing;
    std::vector<ActualBlock> actual_blocks;
    std::vector<TextTweenDelayTables> delay_tables;
    bool actual_blocks_dirty = false;
};
TextGlyphChildren make_glyph_children(const PreparedTextGlyph& input,
    const std::shared_ptr<LayerPropertyOwners>& properties) {
    TextGlyphChildren result;
    if (!input.advance_only && !input.missing_font)
        result.ordinary = TextGlyphOwner::create(properties,
            font_glyph_node(input.glyph, {}, input.tint, input.sampling));
    if (input.emphasis_glyph)
        result.extra = TextGlyphOwner::create(properties,
            font_glyph_node(*input.emphasis_glyph, {}, input.emphasis_tint, input.sampling));
    else if (input.emphasis_solid) {
        SceneNode square; square.kind = SceneNodeKind::solid; square.bounds = *input.emphasis_solid;
        square.properties.tint = input.emphasis_tint; square.style.mode = LayerBlendMode::additive;
        result.extra = TextGlyphOwner::create(properties, std::move(square));
    }
    return result;
}
bool same_pixels(const std::optional<PixelRect>& a, const std::optional<PixelRect>& b) noexcept {
    return bool(a) == bool(b) && (!a || (a->x == b->x && a->y == b->y
        && a->width == b->width && a->height == b->height));
}
bool ordinary_child_node(const SceneNode& actual, const SceneNode& expected) noexcept {
    const auto& a = actual.properties; const auto& e = expected.properties;
    const auto& at = a.transform; const auto& et = e.transform;
    const auto& ab = actual.bounds; const auto& eb = expected.bounds;
    const auto& as = actual.style; const auto& es = expected.style;
    // Text v3 reconstructs the actual CPU child from its glyph/square input.
    // Every other held node descriptor must remain at its constructor value;
    // equal pixels do not make invisible, clipped or inactive state portable.
    return actual.kind == expected.kind && actual.image == expected.image
        && at.a == et.a && at.b == et.b && at.c == et.c && at.d == et.d && at.tx == et.tx && at.ty == et.ty
        && a.tint.r == e.tint.r && a.tint.g == e.tint.g && a.tint.b == e.tint.b && a.tint.a == e.tint.a
        && a.opacity == e.opacity && a.visible && a.transform_active && a.z == 0 && a.sibling_name.empty()
        && a.sibling_kind == SiblingKeyKind::numeric
        && !a.clip && ab.x == eb.x && ab.y == eb.y && ab.width == eb.width && ab.height == eb.height
        && same_pixels(actual.source, expected.source) && actual.sampling == expected.sampling
        && as.mode == es.mode && as.color_key == es.color_key && as.mask_vague == es.mask_vague
        && as.mask_step == es.mask_step && as.negative == es.negative && as.grayscale == es.grayscale
        && actual.surface_format == expected.surface_format && !actual.shader && !actual.ordinary_mask
        && !actual.requested_source && !actual.source_rectangle && !actual.requested_source_rectangle
        && !actual.source_owner && !actual.logical_envelope && !actual.intermediate_allocation
        && !actual.intermediate.enabled && actual.intermediate.raw_format == 2
        && !actual.intermediate.local_extent && !actual.intermediate.local_rectangle && !actual.intermediate.mask;
}
void portable_child(const std::shared_ptr<LayerOwnedChild>& child, SceneNode expected) {
    if (!child) throw std::logic_error("portable glyph lacks its actual CPU child owner");
    const auto* actual_child = dynamic_cast<const TextGlyphOwner*>(child.get());
    if (!actual_child)
        throw std::logic_error("portable Text does not encode a custom glyph child owner");
    const auto property = child->property(false).snapshot();
    if (!property.event_state) throw std::logic_error("portable CPU glyph lacks its actual event holder");
    const auto events = property.event_state->read();
    const LayerEventNodeState initial;
    if (events->state.callback_present != initial.callback_present || events->state.enabled != initial.enabled
        || events->state.previous_hit || events->state.draggable || events->state.drag_start.x != -1
        || events->state.drag_start.y != -1 || events->state.layer_start.x || events->state.layer_start.y
        || std::any_of(events->callbacks.begin(), events->callbacks.end(), [](const auto& value) { return bool(value); }))
        throw std::logic_error("portable Text does not encode custom glyph child event state");
    const auto& transform = property.transform;
    const std::weak_ptr<LayerGroupOwner> empty_group;
    const auto expected_surface = expected.image ? LayerSurfaceAvailability::available : LayerSurfaceAvailability::unsupported;
    if (transform.position.x != expected.properties.transform.tx || transform.position.y != expected.properties.transform.ty
        || transform.anchor.x || transform.anchor.y || transform.scale.x != 1 || transform.scale.y != 1
        || transform.rotation_degrees || transform.reverse_x || transform.reverse_y
        || !property.shader.shader.empty() || !property.shader.constants.empty() || !property.shader.textures.empty()
        || property.color_multiply != 0xffffffU || property.animation_state
        || property.group_backlink.owner_before(empty_group) || empty_group.owner_before(property.group_backlink)
        || !actual_child->retains_factory_cache()
        || property.surface.availability != expected_surface || property.surface.image != expected.image || property.surface.source_owner
        || !ordinary_child_node(property.node, expected))
        throw std::logic_error("portable Text does not encode externally changed glyph child properties");
}
// The maps and selection belong to each candidate. A retained message keeps
// its glyphs, outgoing page and work until a writer detaches that value.
struct MessageBudget;
class MessageCell {
public:
    explicit MessageCell(Message value) : value_(std::make_shared<Message>(std::move(value))) {}
    const Message& read() const noexcept { return *value_; }
    std::shared_ptr<const void> preview_key() const {
        if (!preview_key_) preview_key_=std::make_shared<const unsigned char>(0);
        return preview_key_;
    }
    bool has_preview_key(const std::shared_ptr<const void>& key) const noexcept {
        return key && preview_key_==key;
    }
    Message& edit() {
        preview_key_.reset();
        budget.reset();
        if (!value_.unique()) value_ = std::make_shared<Message>(*value_);
        return *value_;
    }
    // Only a committed immutable layout keeps a receipt. A writer detaches
    // its receipt before exposing writable blocks or characters.
    mutable std::shared_ptr<MessageBudget> budget;
private:
    std::shared_ptr<Message> value_;
    mutable std::shared_ptr<const unsigned char> preview_key_;
};
// Named messages are bounded by OwnedTextLimits and retain lexicographic
// iteration. A candidate shares the immutable MessageCells and detaches
// their directory in one contiguous allocation, including during cloning.
class NamedMessages {
    using Row = std::pair<std::string, MessageCell>;
    using RowIndex = std::uint16_t;
    static_assert(FontState::maximum_messages <= std::numeric_limits<RowIndex>::max());
    std::vector<Row> rows_;
    // Stable name order is used by admission and portable saves. The owner
    // order stores only ordinals, so the same COW copy serves both lookups.
    std::vector<RowIndex> owners_;
public:
    auto begin() noexcept { return rows_.begin(); }
    auto end() noexcept { return rows_.end(); }
    auto begin() const noexcept { return rows_.begin(); }
    auto end() const noexcept { return rows_.end(); }
    std::size_t size() const noexcept { return rows_.size(); }
    auto find(std::string_view name) const noexcept {
        const auto row = std::lower_bound(begin(), end(), name, precedes);
        return row != end() && row->first == name ? row : end();
    }
    auto find_owner(TextOwnerId owner) const noexcept {
        const auto position = owner_position(owner);
        if (position == owners_.end() || owner_at(*position) != owner) return end();
        return begin() + *position;
    }
    std::size_t count(std::string_view name) const noexcept { return find(name) != end(); }
    const MessageCell& at(std::string_view name) const {
        const auto row = find(name);
        if (row == end()) throw std::out_of_range("owned text message is absent");
        return row->second;
    }
    MessageCell& at(std::string_view name) {
        const auto row = std::lower_bound(begin(), end(), name, precedes);
        if (row == end() || row->first != name) throw std::out_of_range("owned text message is absent");
        return row->second;
    }
    std::pair<std::vector<Row>::iterator, bool> emplace(std::string name, Message value) {
        const auto row = std::lower_bound(begin(), end(), name, precedes);
        if (row != end() && row->first == name) return {row, false};
        if (rows_.size() >= FontState::maximum_messages)
            throw std::length_error("owned text message budget exceeded");
        require_new_owner(value.owner);
        const auto offset = static_cast<RowIndex>(row - begin());
        owners_.reserve(rows_.size() + 1);
        const auto inserted = rows_.emplace(row, std::move(name), MessageCell(std::move(value)));
        for (auto& index : owners_) if (index >= offset) ++index;
        owners_.push_back(offset);
        return {inserted, true};
    }
    Message& assign_new_owner(std::string_view name, TextOwnerId owner) {
        require_new_owner(owner);
        auto& cell = at(name);
        const auto previous = owner_position(cell.read().owner);
        if (previous == owners_.end() || owner_at(*previous) != cell.read().owner)
            throw std::logic_error("named text owner directory is inconsistent");
        auto& message = cell.edit();
        message.owner = owner;
        const auto index = owners_.begin() + (previous - owners_.cbegin());
        std::rotate(index, index + 1, owners_.end());
        return message;
    }
private:
    static bool precedes(const Row& row, std::string_view name) noexcept { return row.first < name; }
    TextOwnerId owner_at(RowIndex position) const noexcept { return rows_[position].second.read().owner; }
    void require_new_owner(TextOwnerId owner) const {
        if (!owner || (!owners_.empty() && owner <= owner_at(owners_.back())))
            throw std::logic_error("named text owner identities must increase");
    }
    std::vector<RowIndex>::const_iterator owner_position(TextOwnerId owner) const noexcept {
        return std::lower_bound(owners_.cbegin(), owners_.cend(), owner,
            [this](RowIndex index, TextOwnerId id) { return owner_at(index) < id; });
    }
};
struct State {
    using Messages = NamedMessages;
    const Messages& messages() const noexcept { return *messages_; }
    Messages& edit_messages() {
        if (!messages_.unique()) messages_ = std::make_shared<Messages>(*messages_);
        return *messages_;
    }
private:
    // Selection, manager state and undo tokens can all retain the same named layouts.
    std::shared_ptr<Messages> messages_ = std::make_shared<Messages>();
public:
    std::map<TextOwnerId, MessageCell> retired;
    TextOwnerId next_owner = 1;
    std::string selected;
    std::optional<std::uint64_t> clock;
    std::uint64_t next_tween = 1;
    std::uint64_t next_delay_table = 1;
    std::uint64_t delay_random_state = UINT64_C(0x6a09e667f3bcc909);
};
struct Guard {
    bool& busy;
    explicit Guard(bool& value, bool reserved = false) : busy(value) {
        if (busy) throw std::logic_error("owned text mutation cannot reenter");
        if (reserved) throw std::logic_error("owned text mutation during staged clear is unsupported");
        busy = true;
    }
    ~Guard() { busy = false; }
};
std::size_t clone_ceiling(const OwnedTextLimits& limits, TextCloneAdmission admission) {
    if (admission.reserved_layout_payload_bytes > limits.max_payload_bytes)
        throw std::length_error("clone reserved layout payload exceeds the combined limit");
    return limits.max_payload_bytes - admission.reserved_layout_payload_bytes;
}
void opacity(double value) {
    if (!std::isfinite(value) || value < 0 || value > 1)
        throw std::invalid_argument("owned text opacity must be finite in 0..1");
}
void observed_opacity(double value) {
    if (!std::isfinite(value) || !std::isfinite(static_cast<float>(value)))
        throw std::invalid_argument("ordinary observed alpha must be finite binary32");
}
void prepared_valid(const PreparedTextGlyph& item, const TextCharacterState* checked = nullptr) {
    validate_affine(item.layout);
    const auto& birth = item.birth_character;
    if (!checked || birth.left != checked->left || birth.top != checked->top
        || birth.scale_x != checked->scale_x || birth.scale_y != checked->scale_y
        || birth.rotate != checked->rotate)
        (void)text_character_transform(birth, item.glyph);
    if (item.tween_ordinal && (!std::isfinite(*item.tween_ordinal) || *item.tween_ordinal < 0
        || *item.tween_ordinal > 2048)) throw std::invalid_argument("text tween ordinal exceeds finite character bounds");
    if (item.emphasis_glyph) {
        if (item.advance_only || item.missing_font || item.emphasis_solid)
            throw std::invalid_argument("color emphasis requires an ordinary glyph and no square");
        const auto& alternate = *item.emphasis_glyph;
        (void)detail::validated_glyph_placement(alternate, item.pen, item.emphasis_tint, item.sampling);
        const auto& original = item.glyph;
        if (alternate.bearing_x != original.bearing_x || alternate.bearing_y != original.bearing_y
            || alternate.advance != original.advance || alternate.source.width != original.source.width
            || alternate.source.height != original.source.height)
            throw std::invalid_argument("color emphasis must preserve the actual glyph geometry");
    }
    if (item.emphasis_solid) {
        const auto& r = *item.emphasis_solid;
        if (item.missing_font || !std::isfinite(r.x) || !std::isfinite(r.y) || !std::isfinite(r.width)
            || !std::isfinite(r.height) || r.width <= 0 || r.height <= 0
            || r.width > 1000000 || r.height > 1000000)
            throw std::invalid_argument("square emphasis requires real bounded cell dimensions");
        validate_color(item.emphasis_tint);
    }
    if (item.missing_font) {
        const auto& g = item.glyph;
        if (item.advance_only || g.image || g.advance != 0 || g.bearing_x != 0 || g.bearing_y != 0
            || g.source.x || g.source.y || g.source.width || g.source.height
            || !std::isfinite(item.pen.x) || !std::isfinite(item.pen.y))
            throw std::invalid_argument("owned text missing-font character requires exact zero metrics and no image");
        validate_color(item.tint); validate_sampling(item.sampling);
        return;
    }
    if (!item.advance_only) {
        (void)detail::validated_glyph_placement(item.glyph, item.pen, item.tint, item.sampling);
        return;
    }
    if (item.glyph.image || !std::isfinite(item.glyph.advance) || item.glyph.advance <= 0
        || item.glyph.advance > 1000000 || !std::isfinite(item.pen.x) || !std::isfinite(item.pen.y))
        throw std::invalid_argument("owned text advance-only requires real finite metrics and no image");
    validate_color(item.tint); validate_sampling(item.sampling);
}
void missing_block_valid(const std::optional<MissingFontBlockMetrics>& metrics) {
    if (metrics && (metrics->width != 0 || !std::isfinite(metrics->height)
        || metrics->height <= 0 || metrics->height > 1000000))
        throw std::invalid_argument("owned text missing-font block requires zero width and bounded positive height");
}
void name(std::string_view value, const OwnedTextLimits& limits) {
    if (value.size() > limits.max_name_bytes)
        throw std::length_error("owned text message name budget exceeded");
    if (value.find('\0') != std::string_view::npos)
        throw std::invalid_argument("owned text message name contains NUL");
}
void add(std::size_t& total, std::size_t amount, std::size_t budget, const char* error) {
    if (total > budget || amount > budget - total) throw std::length_error(error);
    total += amount;
}
std::uint64_t deadline(std::uint64_t start, std::uint64_t delay) {
    if (delay > std::numeric_limits<std::uint64_t>::max() - start)
        throw std::overflow_error("owned text clock deadline overflow");
    return start + delay;
}
void validate_limits(const OwnedTextLimits& limits) {
    if (!limits.max_messages || limits.max_messages > FontState::maximum_messages || limits.max_name_bytes > 256
        || limits.max_blocks > 1024 || limits.max_glyphs > 2048 || limits.max_tweens > 2048
        || limits.max_atlases > 2048 || limits.max_image_bytes > 128 * 1024 * 1024
        || limits.max_payload_bytes > OwnedTextTimeline::maximum_payload_bytes)
        throw std::invalid_argument("owned text limits exceed project maximums");
}
template<class Page> Glyph& glyph(Page& message, std::uint32_t id) {
    for (auto& block : message.blocks)
        for (auto& target : block.glyphs)
            if (target.id == id) return target;
    throw std::logic_error("owned text tween target is missing");
}
double property(const Glyph& glyph, TextTweenProperty field) {
    switch (field) {
    case TextTweenProperty::alpha: return glyph.opacity;
    case TextTweenProperty::left: return glyph.character.left;
    case TextTweenProperty::top: return glyph.character.top;
    case TextTweenProperty::scale_x: return glyph.character.scale_x;
    case TextTweenProperty::scale_y: return glyph.character.scale_y;
    case TextTweenProperty::rotate: return glyph.character.rotate;
    }
    throw std::invalid_argument("unknown text tween property");
}
void property(Glyph& glyph, TextTweenProperty field, double value) {
    if (!std::isfinite(value) || std::abs(value) > 1000000)
        throw std::invalid_argument("text tween value exceeds finite project bounds");
    switch (field) {
    case TextTweenProperty::alpha: glyph.opacity = value; return;
    case TextTweenProperty::left: glyph.character.left = value; return;
    case TextTweenProperty::top: glyph.character.top = value; return;
    case TextTweenProperty::scale_x: glyph.character.scale_x = value; return;
    case TextTweenProperty::scale_y: glyph.character.scale_y = value; return;
    case TextTweenProperty::rotate: glyph.character.rotate = value; return;
    }
    throw std::invalid_argument("unknown text tween property");
}
template<class Page> auto& actual_block(Page& page, std::uint32_t id) {
    for (auto& block : page.actual_blocks) if (block.layout.id == id) return block;
    throw std::logic_error("text tween actual Block target is absent");
}
double property(const ActualBlock& block, TextTweenProperty field) {
    switch (field) {
    case TextTweenProperty::alpha: return block.opacity;
    case TextTweenProperty::left: return block.character.left;
    case TextTweenProperty::top: return block.character.top;
    case TextTweenProperty::scale_x: return block.character.scale_x;
    case TextTweenProperty::scale_y: return block.character.scale_y;
    case TextTweenProperty::rotate: return block.character.rotate;
    }
    throw std::invalid_argument("unknown text Block property");
}
void property(ActualBlock& block, TextTweenProperty field, double value) {
    if (!std::isfinite(value) || std::abs(value) > 1000000)
        throw std::invalid_argument("text Block property exceeds bounded finite values");
    switch (field) {
    case TextTweenProperty::alpha: block.opacity = value; return;
    case TextTweenProperty::left: block.character.left = value; return;
    case TextTweenProperty::top: block.character.top = value; return;
    case TextTweenProperty::scale_x: block.character.scale_x = value; return;
    case TextTweenProperty::scale_y: block.character.scale_y = value; return;
    case TextTweenProperty::rotate: block.character.rotate = value; return;
    }
    throw std::invalid_argument("unknown text Block property");
}
template<class Page> void tween_property(Page& page, const Tween& tween, double value) {
    if (tween.target_kind == TextTweenTargetKind::block) property(actual_block(page, tween.glyph), tween.property, value);
    else property(glyph(page, tween.glyph), tween.property, value);
}
template<class Page> const ActualBlock* glyph_block(const Page& page, std::uint32_t id) {
    for (const auto& block : page.actual_blocks)
        if (std::find(block.layout.characters.begin(), block.layout.characters.end(), id) != block.layout.characters.end())
            return &block;
    return nullptr;
}
Affine2D block_delta(const ActualBlock& block) {
    auto local = text_block_transform(block.character);
    local.tx -= block.layout.origin.x; local.ty -= block.layout.origin.y;
    const auto origin = block.layout.absolute_origin;
    return compose_affine({1, 0, 0, 1, origin.x, origin.y},
        compose_affine(local, {1, 0, 0, 1, -origin.x, -origin.y}));
}
bool same_block_layout(const TextBlockLayout& a, const TextBlockLayout& b) {
    return a.id == b.id && a.characters == b.characters && a.origin.x == b.origin.x && a.origin.y == b.origin.y
        && a.absolute_origin.x == b.absolute_origin.x && a.absolute_origin.y == b.absolute_origin.y
        && a.width == b.width && a.height == b.height;
}
template<class Page> std::vector<ActualBlock> prepare_actual_block_values(
        const Page& page, const std::vector<TextBlockLayout>& layouts) {
    if (layouts.size() > 1024) throw std::length_error("actual Block receiver budget exceeded");
    // Glyph IDs are consecutive in both live pages and validated imports.
    // Missing-font blocks can contain no glyphs and leave that sequence intact.
    std::size_t count = 0;
    for (const auto& batch : page.blocks) count += batch.glyphs.size();
    std::bitset<2048> assigned;
    std::bitset<1024> ids;
    std::vector<ActualBlock> candidate; candidate.reserve(layouts.size());
    for (const auto& layout : layouts) {
        if (layout.id >= ids.size() || ids.test(layout.id) || layout.characters.size() > assigned.size())
            throw std::invalid_argument("actual Block identities/membership exceed bounds");
        ids.set(layout.id);
        for (double value : {layout.origin.x, layout.origin.y, layout.absolute_origin.x, layout.absolute_origin.y,
                             layout.width, layout.height})
            if (!std::isfinite(value) || std::abs(value) > 1000000 || value != double(static_cast<float>(value)))
                throw std::invalid_argument("actual Block Ready requires binary32 geometry");
        if (layout.width < 0 || layout.height < 0) throw std::invalid_argument("negative actual Block extent");
        for (const auto id : layout.characters) {
            if (id >= count || assigned.test(id))
                throw std::invalid_argument("actual Block has absent/duplicate character membership");
            assigned.set(id);
        }
        ActualBlock copy{layout}; copy.character.left = layout.origin.x; copy.character.top = layout.origin.y;
        const auto old = std::find_if(page.actual_blocks.begin(), page.actual_blocks.end(),
            [&](const auto& block) { return block.layout.id == layout.id; });
        if (old != page.actual_blocks.end()) {
            if (same_block_layout(old->layout, layout)) { copy.opacity = old->opacity; copy.character = old->character; }
            else {
                const auto& c = old->character;
                const bool modified = old->opacity != 1 || c.left != old->layout.origin.x || c.top != old->layout.origin.y
                    || c.scale_x != 1 || c.scale_y != 1 || c.rotate != 0;
                const bool active = std::any_of(page.tweens.begin(), page.tweens.end(), [&](const auto& work) {
                    return work.target_kind == TextTweenTargetKind::block && work.glyph == old->layout.id;
                });
                if (modified || active) throw std::logic_error("reflow of a modified or registered actual Block is unsupported");
            }
        }
        candidate.push_back(std::move(copy));
    }
    if (assigned.count() != count) throw std::invalid_argument("Ready actual Blocks omit current characters");
    for (const auto& work : page.tweens) if (work.target_kind == TextTweenTargetKind::block
            && (work.glyph >= ids.size() || !ids.test(work.glyph)))
        throw std::logic_error("Ready cannot retire a registered actual Block");
    return candidate;
}
template<class Page> void prepare_actual_blocks(Page& page, const std::vector<TextBlockLayout>& layouts) {
    page.actual_blocks = prepare_actual_block_values(page, layouts);
    page.actual_blocks_dirty = false;
}
template<class S> auto& owner_cell(S& state, TextOwnerId owner) {
    const auto named = state.messages().find_owner(owner);
    if (named != state.messages().end()) {
        if constexpr (std::is_const_v<S>) return named->second;
        else return state.edit_messages().at(named->first);
    }
    const auto found = state.retired.find(owner);
    if (found != state.retired.end()) return found->second;
    throw std::invalid_argument("unknown owned text identity");
}
const Message& owner_message(const State& state, TextOwnerId owner) {
    return owner_cell(state, owner).read();
}
Message& edit_owner_message(State& state, TextOwnerId owner) {
    return owner_cell(state, owner).edit();
}
bool uses_observed_alpha(const Message& message) {
    for (const auto& block : message.blocks) for (const auto& target : block.glyphs)
        if (target.observed_alpha) return true;
    return false;
}
void ready_message(Message& message, bool observed) {
    if (observed && std::fegetround() != FE_TONEAREST)
        throw std::invalid_argument("ordinary observed alpha requires nearest-even rounding");
    if (message.prepared) return;
    if (observed) {
        for (auto& block : message.blocks) for (auto& target : block.glyphs) {
            target.opacity = static_cast<float>(target.input.opacity);
            target.observed_alpha = true;
            target.character = target.input.birth_character;
        }
    }
    message.prepared = true;
}
std::size_t inventory_child_sites(const State& state) noexcept {
    std::size_t count = 0;
    const auto page = [&](const auto& value) {
        for (const auto& block : value.blocks) for (const auto& glyph : block.glyphs)
            count += bool(glyph.children.ordinary) + bool(glyph.children.extra);
    };
    const auto message = [&](const auto& value) { page(value); if (value.outgoing) page(*value.outgoing); };
    for (const auto& value : state.messages()) message(value.second.read());
    for (const auto& value : state.retired) message(value.second.read());
    return count;
}
TextRetainedInventoryBound inventory_bound(const State& state) noexcept {
    TextRetainedInventoryBound result;
    const auto page = [&](const auto& value) {
        for (const auto& block : value.blocks) for (const auto& glyph : block.glyphs) {
            result.image_lease_slots += bool(glyph.input.glyph.image);
            result.image_lease_slots += glyph.input.emphasis_glyph && bool(glyph.input.emphasis_glyph->image);
            // Each real retained child has at most two admitted immutable
            // foreground/cache reference sites in this CPU inventory domain.
            result.image_lease_slots += 2 * (bool(glyph.children.ordinary) + bool(glyph.children.extra));
        }
    };
    const auto message = [&](const auto& value) { page(value); if (value.outgoing) page(*value.outgoing); };
    for (const auto& value : state.messages()) message(value.second.read());
    for (const auto& value : state.retired) message(value.second.read());
    result.transient_metadata_upper_bound = sizeof(TextRetainedInventory)
        + result.image_lease_slots * sizeof(std::shared_ptr<const RgbaImage>)
        + sizeof(std::vector<const LayerOwnedChild*>)
        + inventory_child_sites(state) * sizeof(const LayerOwnedChild*)
        + sizeof(std::set<const RgbaImage*>) + sizeof(std::set<const LayerOwnedChild*>);
    return result;
}
const SceneNode& glyph_node_from(const LayerPropertyView& property) {
    const auto* value = property.value_readonly();
    if (!value) throw std::logic_error("empty property view");
    return value->node;
}
// A selection retains the same characters and allocations. The accepted
// budget can be kept while its live external dependencies are unchanged.
struct RetainedTextResources {
    struct Atlas {
        const RgbaImage* image;
        unsigned width, height;
        std::size_t size, capacity;
    };
    const LayerPropertyOwners* properties;
    OwnedMetadataVersion version;
    std::vector<Atlas> atlases;
    bool supported = true, uses_properties = false;

    explicit RetainedTextResources(const LayerPropertyOwners& owner)
        : properties(&owner), version(owner.owned_value_version()) {}

    void observe_image(const RgbaImage& image) {
        if (supported)
            atlases.push_back({&image, image.width, image.height, image.pixels.size(), image.pixels.capacity()});
    }

    void observe_properties(const LayerPropertyOwners* owner) noexcept {
        if (!owner) return;
        uses_properties = true;
        if (owner != properties) supported = false;
    }

    bool unchanged() const noexcept {
        if (!supported || std::fegetround() != FE_TONEAREST
            || (uses_properties && !version.same_as(properties->owned_value_version())))
            return false;
        for (const auto& atlas : atlases) {
            if (atlas.image->width != atlas.width || atlas.image->height != atlas.height
                || atlas.image->pixels.size() != atlas.size || atlas.image->pixels.capacity() != atlas.capacity)
                return false;
        }
        return true;
    }
};
struct TextBudgetIdentities {
    detail::BorrowedPointerSet atlases, children;
    RetainedTextResources* resources = nullptr;

    bool charge_atlas(const RgbaImage* image) {
        if (!atlases.insert(image)) return false;
        if (resources) resources->observe_image(*image);
        return true;
    }
};
struct MessageBudget {
    struct SelectedScene {
        std::weak_ptr<const unsigned char> timeline;
        std::shared_ptr<const Scene> graph;
        std::uint64_t glyph_revision;
        std::size_t bytes;
    };
    std::optional<SelectedScene> selected_scene;
    struct Atlas {
        const RgbaImage* image;
        unsigned width, height;
        std::size_t bytes;
    };
    struct Child {
        const TextGlyphOwner* owner;
        const RgbaImage* image;
    };
    std::vector<Atlas> atlases;
    std::vector<Child> children;
    const LayerPropertyOwners* properties = nullptr;
    OwnedMetadataVersion property_version;
    std::size_t blocks = 0, glyphs = 0, tweens = 0, metadata = 0, image_bytes = 0;
    std::size_t block_limit = 0, tween_limit = 0;

    static std::shared_ptr<MessageBudget> capture(const Message& message) {
        auto result = std::make_shared<MessageBudget>();
        detail::BorrowedPointerSet images, children;
        const auto image = [&](const std::shared_ptr<const RgbaImage>& value) {
            if (value && images.insert(value.get())) {
                if (value->pixels.size() > std::numeric_limits<std::size_t>::max() - result->image_bytes)
                    return false;
                result->atlases.push_back({value.get(),value->width,value->height,value->pixels.size()});
                result->image_bytes += value->pixels.size();
            }
            return true;
        };
        const auto page = [&](const auto& p) {
            for (const auto& block : p.blocks) for (const auto& glyph : block.glyphs) {
                const auto& main = glyph.input.glyph.image;
                const auto* emphasis = glyph.input.emphasis_glyph ? glyph.input.emphasis_glyph->image.get() : nullptr;
                if (!image(main) || (glyph.input.emphasis_glyph && !image(glyph.input.emphasis_glyph->image)))
                    return false;
                for (const auto& child : {glyph.children.ordinary,glyph.children.extra}) {
                    if (!child || !children.insert(child.get())) continue;
                    const auto* cpu = dynamic_cast<const TextGlyphOwner*>(child.get());
                    if (!cpu || (result->properties && result->properties != &cpu->property_owners())) return false;
                    const auto view = cpu->property(false);
                    const auto* held = view.value_readonly();
                    if (!held) return false;
                    const auto* actual = held->node.image.get();
                    // All borrowed image pointers in a receipt must remain
                    // owned directly by this message even if a child is edited.
                    if (actual && actual != main.get() && actual != emphasis) return false;
                    result->properties = &cpu->property_owners();
                    result->children.push_back({cpu,actual});
                }
            }
            return true;
        };
        if (!page(message) || (message.outgoing && !page(*message.outgoing))) return {};
        if (result->properties) result->property_version = result->properties->owned_value_version();
        return result;
    }
    bool add_if_current(OwnedTextStats& total, TextBudgetIdentities& ids, const OwnedTextLimits& limits) {
        const auto fits = [](std::size_t used,std::size_t amount,std::size_t limit) {
            return used <= limit && amount <= limit-used;
        };
        // A bound may double count resources held by another message. Near
        // a limit run the ordered original walk without modifying its prefix.
        const auto resource_metadata = children.size()*sizeof(TextGlyphOwner) + atlases.size()*sizeof(RgbaImage);
        if (limits.max_blocks < block_limit || limits.max_tweens < tween_limit
            || !fits(total.blocks,blocks,limits.max_blocks) || !fits(total.glyphs,glyphs,limits.max_glyphs)
            || !fits(total.tweens,tweens,limits.max_tweens) || !fits(total.atlases,atlases.size(),limits.max_atlases)
            || !fits(total.image_bytes,image_bytes,limits.max_image_bytes)
            || !fits(total.payload_bytes,metadata,limits.max_payload_bytes)
            || !fits(total.payload_bytes+metadata,resource_metadata,limits.max_payload_bytes)
            || !fits(total.payload_bytes+metadata+resource_metadata,image_bytes,limits.max_payload_bytes)) return false;
        for (const auto& atlas : atlases) {
            if (atlas.width != atlas.image->width || atlas.height != atlas.image->height
                || atlas.bytes != atlas.image->pixels.size()) return false;
        }
        if (properties) {
            const auto now = properties->owned_value_version();
            if (!now.same_as(property_version)) {
                for (const auto& child : children) {
                    const auto view = child.owner->property(false);
                    const auto* held = view.value_readonly();
                    if (!held || held->node.image.get() != child.image) return false;
                }
                property_version = now;
            }
        }
        total.blocks += blocks; total.glyphs += glyphs; total.tweens += tweens;
        total.payload_bytes += metadata;
        for (const auto& atlas : atlases) if (ids.charge_atlas(atlas.image)) {
            ++total.atlases; total.image_bytes += atlas.bytes;
            total.payload_bytes += sizeof(RgbaImage) + atlas.bytes;
        }
        for (const auto& child : children) if (ids.children.insert(static_cast<const LayerOwnedChild*>(child.owner)))
            total.payload_bytes += sizeof(TextGlyphOwner);
        return true;
    }
};
OwnedTextStats count_retained_text(const State& state, const OwnedTextLimits& limits,
        TextRetainedInventory* inventory, TextBudgetIdentities* ordinary, bool remember = false) {
    OwnedTextStats result;
    std::vector<const LayerOwnedChild*> retained_children;
    if (inventory) {
        const auto bound = inventory_bound(state);
        inventory->images.reserve(bound.image_lease_slots);
        retained_children.reserve(inventory_child_sites(state));
        if (inventory->images.capacity() > bound.image_lease_slots
            || retained_children.capacity() > inventory_child_sites(state))
            throw std::length_error("inventory allocation exceeds precredited lease bound");
        inventory->transient_metadata_bytes = sizeof(TextRetainedInventory)
            + inventory->images.capacity() * sizeof(std::shared_ptr<const RgbaImage>)
            + sizeof(retained_children) + retained_children.capacity() * sizeof(const LayerOwnedChild*)
            + sizeof(std::set<const RgbaImage*>) + sizeof(std::set<const LayerOwnedChild*>);
    }
    const auto charge_payload = [&](std::size_t amount, const char* reason) {
        add(result.payload_bytes, amount, limits.max_payload_bytes, reason);
        if (inventory) add(inventory->metadata_payload_bytes, amount, limits.max_payload_bytes, reason);
    };
    const bool reusable = ordinary && std::fegetround() == FE_TONEAREST;
    const auto count_message = [&](std::string_view key, const MessageCell& cell) {
        const auto& message = cell.read();
        name(key, limits);
        add(result.messages, 1, limits.max_messages, "owned text message budget exceeded");
        charge_payload( sizeof(Message) + key.size(),
            "owned text payload budget exceeded");
        if (reusable && cell.budget && cell.budget->add_if_current(result,*ordinary,limits)) {
            if (ordinary->resources) ordinary->resources->observe_properties(cell.budget->properties);
            return;
        }
        const auto before = result;
        std::size_t charged_children = 0;
        const auto count_page = [&](const auto& page) {
            if (page.actual_blocks.size() > limits.max_blocks)
                throw std::length_error("actual text Block receiver budget exceeded");
            charge_payload( page.actual_blocks.size() * sizeof(ActualBlock),
                "actual text Block receiver payload exceeded");
            for (const auto& actual : page.actual_blocks) {
                observed_opacity(actual.opacity);
                if (!actual.character.is_identity()) (void)text_block_transform(actual.character);
                charge_payload( actual.layout.characters.size() * sizeof(std::uint32_t),
                    "actual text Block membership payload exceeded");
            }
            if (page.delay_tables.size() > limits.max_tweens)
                throw std::length_error("text assignment table count exceeded");
            charge_payload( page.delay_tables.size() * sizeof(TextTweenDelayTables),
                "text assignment table payload exceeded");
            for (const auto& table : page.delay_tables) {
                const auto words = table.main_targets.size() + table.main_ranks.size() + table.ruby_targets.size()
                    + table.ruby_ranks.size() + table.block_targets.size() + table.block_ranks.size() + table.selected_blocks.size();
                if (table.main_targets.size() > 2048 || table.ruby_targets.size() > 2048 || table.block_targets.size() > 1024
                    || table.registrations.size() > limits.max_tweens)
                    throw std::length_error("text assignment table membership exceeded");
                charge_payload( words * 4 + table.registrations.size() * sizeof(std::uint64_t),
                    "text assignment table array payload exceeded");
            }
            add(result.blocks, page.blocks.size(), limits.max_blocks, "owned text block budget exceeded");
            add(result.tweens, page.tweens.size(), limits.max_tweens, "owned text tween budget exceeded");
            charge_payload(page.blocks.size() * sizeof(Block) + page.tweens.size() * sizeof(Tween),
                "owned text payload budget exceeded");
            for (const auto& block : page.blocks) {
                missing_block_valid(block.missing_font);
                add(result.glyphs, block.glyphs.size(), limits.max_glyphs, "owned text glyph budget exceeded");
                charge_payload( block.glyphs.size() * sizeof(Glyph),
                    "owned text payload budget exceeded");
                for (const auto& target : block.glyphs) {
                    // Identity yields a finite unit affine for every integer glyph crop.
                    // Only this discarded validation result is elided; drawing keeps the actual arithmetic.
                    if (!target.character.is_identity()) (void)text_character_transform(target.character, target.input.glyph);
                    if (target.observed_alpha) observed_opacity(target.opacity);
                    else opacity(target.opacity);
                    prepared_valid(target.input, &target.character);
                    if (block.missing_font && !target.input.missing_font)
                        throw std::invalid_argument("owned text missing-font block contains an ordinary character");
                    opacity(target.square_alpha);
                    const auto count_image = [&](const std::shared_ptr<const RgbaImage>& image) {
                        if (!image) return;
                        const bool fresh = inventory
                            ? std::none_of(inventory->images.begin(), inventory->images.end(),
                                [&](const auto& held) { return held.get() == image.get(); })
                            : ordinary->charge_atlas(image.get());
                        if (!fresh) return;
                        if (inventory) inventory->images.push_back(image);
                        add(result.atlases, 1, limits.max_atlases, "owned text atlas budget exceeded");
                        add(result.image_bytes, image->pixels.size(), limits.max_image_bytes,
                            "owned text image byte budget exceeded");
                        // Image object/pixels belong to the common caller catalog,
                        // never the non-image metadata subtotal above.
                        add(result.payload_bytes, sizeof(RgbaImage) + image->pixels.size(), limits.max_payload_bytes,
                            "owned text payload budget exceeded");
                    };
                    count_image(target.input.glyph.image);
                    if (target.input.emphasis_glyph) count_image(target.input.emphasis_glyph->image);
                    for (const auto& child : {target.children.ordinary, target.children.extra}) {
                        if (!child) continue;
                        const bool fresh = inventory
                            ? std::find(retained_children.begin(), retained_children.end(), child.get()) == retained_children.end()
                            : ordinary->children.insert(child.get());
                        if (!fresh) continue;
                        if (!inventory) {
                            ++charged_children;
                            charge_payload(sizeof(TextGlyphOwner), "owned text actual child descriptor budget exceeded");
                            count_image(glyph_node_from(child->property(false)).image);
                            continue;
                        }
                        retained_children.push_back(child.get());
                        const auto* cpu = dynamic_cast<const TextGlyphOwner*>(child.get());
                        if (!cpu) { ++inventory->unobserved_children; continue; }
                        charge_payload(sizeof(TextGlyphOwner), "owned text actual child descriptor budget exceeded");
                        // Explicit final-class qualification suppresses virtual
                        // dispatch. surface/cache are direct stored alias copies,
                        // with no deep value snapshot or foreign image getter.
                        const auto property = cpu->TextGlyphOwner::property(false);
                        const auto foreground = property.surface();
                        const auto cache = property.cache();
                        count_image(foreground.image); count_image(cache.image);
                        if (foreground.source_owner || cache.source_owner) ++inventory->unobserved_children;
                    }
                }
            }
        };
        count_page(message);
        if (message.outgoing) count_page(*message.outgoing);
        if (reusable && remember && result.glyphs != before.glyphs) {
            auto receipt = MessageBudget::capture(message);
            if (receipt) {
                receipt->blocks = result.blocks-before.blocks;
                receipt->glyphs = result.glyphs-before.glyphs;
                receipt->tweens = result.tweens-before.tweens;
                receipt->metadata = result.payload_bytes-before.payload_bytes
                    - (result.atlases-before.atlases)*sizeof(RgbaImage) - (result.image_bytes-before.image_bytes)
                    - charged_children*sizeof(TextGlyphOwner);
                receipt->block_limit = limits.max_blocks;
                receipt->tween_limit = limits.max_tweens;
            }
            if (ordinary->resources) {
                // The message receipt proves each child is known to a
                // versioned property factory and its image is still owned
                // by the message. Foreign children require the live walk.
                if (receipt) ordinary->resources->observe_properties(receipt->properties);
                else ordinary->resources->supported = false;
            }
            cell.budget = std::move(receipt);
        }
    };
    for (const auto& pair : state.messages()) count_message(pair.first, pair.second);
    for (const auto& pair : state.retired) count_message({}, pair.second);
    result.retired_owners = state.retired.size();
    return result;
}
OwnedTextStats statistics(const State& state, const OwnedTextLimits& limits,
        TextRetainedInventory* inventory = nullptr, bool remember = false,
        RetainedTextResources* resources = nullptr) {
    if (inventory) return count_retained_text(state, limits, inventory, nullptr);
    TextBudgetIdentities identities;
    if (std::fegetround() == FE_TONEAREST) identities.resources = resources;
    else if (resources) resources->supported = false;
    return count_retained_text(state, limits, nullptr, &identities,remember);
}
SceneNode character_node(const Glyph& target, bool link_hit = false, const ActualBlock* block = nullptr) {
    const bool alternate = (link_hit || target.emphasized) && bool(target.input.emphasis_glyph);
    const auto& actual = alternate ? *target.input.emphasis_glyph : target.input.glyph;
    const auto child = alternate ? target.children.extra : target.children.ordinary;
    auto node = child ? glyph_node_from(child->property(false))
        : font_glyph_node(actual, {}, alternate ? target.input.emphasis_tint : target.input.tint, target.input.sampling);
    auto character = text_character_transform(target.character, target.input.glyph);
    character.tx += target.input.pen.x; character.ty += target.input.pen.y;
    auto affine = compose_affine(character, node.properties.transform);
    if (block) affine = compose_affine(block_delta(*block), affine);
    node.properties.transform = compose_affine(target.input.layout, affine);
    node.properties.opacity *= target.observed_alpha ? std::clamp(target.opacity, 0.0, 1.0) : target.opacity;
    if (block) node.properties.opacity *= std::clamp(block->opacity, 0.0, 1.0);
    return node;
}
SceneNode square_node(const Glyph& target, const ActualBlock* block = nullptr) {
    SceneNode node;
    if (target.children.extra) node = glyph_node_from(target.children.extra->property(false));
    else { node.kind = SceneNodeKind::solid; node.bounds = *target.input.emphasis_solid;
        node.properties.tint = target.input.emphasis_tint; node.style.mode = LayerBlendMode::additive; }
    auto character = text_character_transform(target.character, target.input.glyph);
    character.tx += target.input.pen.x; character.ty += target.input.pen.y;
    auto affine = compose_affine(character, node.properties.transform);
    if (block) affine = compose_affine(block_delta(*block), affine);
    node.properties.transform = compose_affine(target.input.layout, affine);
    node.properties.opacity *= std::clamp(target.opacity, 0.0, 1.0) * target.square_alpha;
    if (block) node.properties.opacity *= std::clamp(block->opacity, 0.0, 1.0);
    return node;
}
std::unique_ptr<Scene> message_scene(const Message& message, const OwnedTextLimits& limits) {
    SceneLimits scene_limits;
    scene_limits.max_nodes = 2 + limits.max_blocks + limits.max_glyphs * 2;
    scene_limits.max_depth = 3;
    auto scene = std::make_unique<Scene>(scene_limits);
    SceneNode line;
    line.bounds = {0, 0, 0, 0};
    std::vector<SceneNewNode> nodes;
    SceneNodeId next = 1;
    const auto page_scene = [&](const auto& page) {
        const auto root = next++;
        auto page_line = line;
        page_line.properties.clip = page.clip;
        nodes.push_back({root, std::move(page_line), scene_root});
        for (const auto& block : page.blocks) {
            const auto parent = next++;
            nodes.push_back({parent, line, root});
            for (const auto& target : block.glyphs) {
                const auto receiver = glyph_block(page, target.id);
                if (receiver && (receiver->character.scale_x <= 0 || receiver->character.scale_y <= 0)) continue;
                if (target.character.scale_x <= 0 || target.character.scale_y <= 0) continue;
                // CPU Scene accepts normalized opacity. Keep the observed scalar
                // untouched; final native GPU treatment of other values is unverified.
                if (!target.input.advance_only && !target.input.missing_font)
                    nodes.push_back({next++, character_node(target, false, receiver), parent});
                if (target.input.emphasis_solid)
                    nodes.push_back({next++, square_node(target, receiver), parent});
            }
        }
    };
    if (message.outgoing) page_scene(*message.outgoing);
    page_scene(message);
    // The text owner admits the complete page before publishing it. Validate
    // the staged graph once, in the same page/Block/Character order.
    std::move(*scene).edit_unpublished_tree({}, std::move(nodes));
    return scene;
}
TextOwnerId new_owner(State& state) {
    if (state.next_owner == std::numeric_limits<TextOwnerId>::max())
        throw std::length_error("owned text identity space exhausted");
    return state.next_owner++;
}
void check_spec(const TextAlphaTween& spec) {
    if (std::uint32_t(spec.ease) > 31 || spec.yoyo < -1
        || (!spec.observed_float_alpha && (spec.ease != TextTweenEase::none || spec.yoyo
            || spec.entire_block || spec.random_delay)))
        throw std::invalid_argument("general Text tween fields require the observed contract");
    if (spec.property > TextTweenProperty::rotate
        || (spec.property != TextTweenProperty::alpha && !spec.observed_float_alpha))
        throw std::invalid_argument("character geometry tweens require an observed property contract");
    if (!std::isfinite(spec.delta) || (!spec.duration && !spec.observed_float_alpha)
        || spec.duration > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())
        || (spec.direction != TextAlphaDirection::from_offset && spec.direction != TextAlphaDirection::to_offset))
        throw std::invalid_argument("owned text requires finite delta, bounded duration and known direction; legacy duration must be positive");
    if (spec.observed_float_alpha && (spec.glyph_delay > std::uint32_t(INT32_MAX) || !std::isfinite(static_cast<float>(spec.delta))
        || std::fegetround() != FE_TONEAREST))
        throw std::invalid_argument("ordinary observed alpha requires finite binary32 delta and nonnegative int32 delay");
}
std::vector<OwnedTextBlockSnapshot> block_snapshots(const std::vector<Block>& blocks) {
    std::vector<OwnedTextBlockSnapshot> result;
    result.reserve(blocks.size());
    for (const auto& block : blocks) {
        OwnedTextBlockSnapshot copy{block.first, {}, block.missing_font};
        copy.glyphs.reserve(block.glyphs.size());
        for (const auto& target : block.glyphs)
            copy.glyphs.push_back({target.id, target.input, target.opacity, target.character, target.emphasized,
                                  target.square_alpha, bool(target.square_pulse)});
        result.push_back(std::move(copy));
    }
    return result;
}
template<class Page> std::size_t drawable_prefix(const Page& page, std::optional<std::uint32_t> last) {
    std::size_t count = 0;
    for (const auto& block : page.blocks) for (const auto& target : block.glyphs)
        if ((!last || target.id <= *last) && target.character.scale_x > 0 && target.character.scale_y > 0) {
            const auto receiver = glyph_block(page, target.id);
            if (receiver && (receiver->character.scale_x <= 0 || receiver->character.scale_y <= 0)) continue;
            if (!target.input.advance_only && !target.input.missing_font) ++count;
            if (target.input.emphasis_solid) ++count;
        }
    return count;
}
template<class Page> std::size_t finish_registered(Page& page) {
    std::size_t count = 0;
    for (auto& tween : page.tweens) if (!tween.finished) {
        tween_property(page, tween, tween.yoyo > 0 && (tween.yoyo & 1) ? tween.from : tween.to);
        tween.finished = true;
        ++count;
    }
    return count;
}
template<class Page> std::size_t ordinary_query_count(const Page& page) {
    // Resolved query membership only: compact storage does not retain dangling
    // native query IDs after their manager work has been removed.
    return std::size_t(std::count_if(page.tweens.begin(), page.tweens.end(),
        [](const auto& work) { return work.ordinary_query_owned; }));
}
template<class Page> std::size_t finish_ordinary(Page& page) {
    std::size_t count = 0;
    for (auto& work : page.tweens) if (work.ordinary_query_owned) {
        if (!work.finished) {
            tween_property(page, work, work.yoyo > 0 && (work.yoyo & 1) ? work.from : work.to);
            work.finished = true;
            ++count;
        }
        work.ordinary_query_owned = false;
    }
    return count;
}
bool has_outgoing(const State& state) noexcept {
    for (const auto& row : state.messages()) if (row.second.read().outgoing) return true;
    for (const auto& row : state.retired) if (row.second.read().outgoing) return true;
    return false;
}
std::uint64_t random_delay_word(std::uint64_t& state) noexcept {
    auto value = state += UINT64_C(0x9e3779b97f4a7c15);
    value = (value ^ (value >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    value = (value ^ (value >> 27)) * UINT64_C(0x94d049bb133111eb);
    return value ^ (value >> 31);
}
template<class T> void shuffle_delays(std::vector<T>& ranks, std::uint64_t& state) {
    // Project-owned stream, separate from Script RNG and the native hidden
    // libc++ stream. The observed forward shrinking-window shuffle is retained.
    for (std::size_t i = 0; i + 1 < ranks.size(); ++i) {
        const auto range = std::uint64_t(ranks.size() - i);
        const auto threshold = (std::uint64_t(0) - range) % range;
        std::uint64_t value; do { value = random_delay_word(state); } while (value < threshold);
        std::swap(ranks[i], ranks[i + value % range]);
    }
}
std::uint64_t register_tween(State& state) {
    if (!state.next_tween || state.next_tween == UINT64_MAX)
        throw std::overflow_error("text tween registration space exhausted");
    return state.next_tween++;
}
template<class Page> std::uint64_t schedule_tween(State& state, Page& page, TextTweenTargetKind kind,
        std::uint32_t id, float rank, bool ruby, const TextAlphaTween& spec) {
    double current = kind == TextTweenTargetKind::block ? property(actual_block(page, id), spec.property)
        : property(glyph(page, id), spec.property);
    const auto baseline = spec.observed_float_alpha ? double(static_cast<float>(current)) : current;
    const auto shifted = spec.observed_float_alpha
        ? double(static_cast<float>(static_cast<float>(baseline) + static_cast<float>(spec.delta))) : baseline + spec.delta;
    if (spec.property == TextTweenProperty::alpha) {
        if (spec.observed_float_alpha) observed_opacity(shifted); else opacity(shifted);
    } else if (!std::isfinite(shifted) || std::abs(shifted) > 1000000)
        throw std::invalid_argument("text property endpoint exceeds finite bounds");
    // Main and Block table values multiply as integers; Ruby uses the actual
    // binary32 table and multiplication before the unsigned truncation.
    const auto delayed = spec.observed_float_alpha && ruby
        ? double(static_cast<float>(rank * static_cast<float>(spec.glyph_delay)))
        : double(rank) * spec.glyph_delay;
    if (!std::isfinite(delayed) || delayed < 0 || delayed > UINT32_MAX)
        throw std::overflow_error("text resolved delay exceeds uint32 bounds");
    const bool from = spec.direction == TextAlphaDirection::from_offset;
    Tween work{id, from ? shifted : baseline, from ? baseline : shifted, spec.duration,
        std::uint32_t(delayed), {}, spec.observed_float_alpha, false, spec.property};
    work.ease = spec.ease; work.yoyo = spec.yoyo; work.target_kind = kind;
    work.registration = register_tween(state); work.delay_rank = rank;
    if (!spec.observed_float_alpha || from) tween_property(page, work, work.from);
    if (kind == TextTweenTargetKind::glyph && spec.property == TextTweenProperty::alpha)
        glyph(page, id).observed_alpha = spec.observed_float_alpha;
    const auto registration = work.registration;
    page.tweens.push_back(std::move(work)); return registration;
}
template<class Page> TextAssignResult assign_page(State& state, Page& message,
        const std::vector<TextAlphaTween>& specs, std::uint32_t first,
        const OwnedTextLimits& limits, std::size_t live_tweens) {
    TextAssignResult result;
    struct Target { std::uint32_t id; bool ruby; std::size_t table_index; };
    std::vector<Target> targets;
    std::vector<std::uint32_t> block_targets, main_ranks, block_ranks;
    std::vector<float> ruby_ranks;
    std::uint32_t main_count = 0, all_main_count = 0;
    if (!message.actual_blocks.empty()) {
        for (const auto& block : message.actual_blocks) {
            block_ranks.push_back(all_main_count);
            std::size_t main_size = 0, ruby_size = 0;
            for (const auto id : block.layout.characters)
                if (glyph(message, id).input.ruby_annotation) ++ruby_size; else ++main_size;
            all_main_count += std::uint32_t(main_size);
            if (!block.layout.characters.empty() && block.layout.characters.front() < first) continue;
            block_targets.push_back(block.layout.id);
            const auto block_start = main_count;
            auto ruby_rank = float(block_start);
            const auto ruby_step = ruby_size ? float(main_size) / float(ruby_size) : 0.f;
            for (const auto id : block.layout.characters) {
                const auto& target = glyph(message, id);
                const bool ruby = target.input.ruby_annotation;
                targets.push_back({id, ruby, ruby ? ruby_ranks.size() : main_ranks.size()});
                if (ruby) { ruby_ranks.push_back(ruby_rank); ruby_rank = float(ruby_rank + ruby_step); }
                else main_ranks.push_back(main_count++);
            }
        }
    } else {
        // Explicit embedding pages have no observed logical Blocks. Their
        // existing per-character contract remains usable, never guessed Blocks.
        std::optional<float> first_ordinal;
        for (const auto& batch : message.blocks) if (batch.first >= first)
            for (const auto& target : batch.glyphs) {
                const auto ordinal = target.input.tween_ordinal.value_or(float(targets.size()));
                if (!first_ordinal) first_ordinal = ordinal;
                const auto rank = float(ordinal - *first_ordinal);
                const bool ruby = target.input.ruby_annotation;
                targets.push_back({target.id, ruby, ruby ? ruby_ranks.size() : main_ranks.size()});
                if (ruby) ruby_ranks.push_back(rank);
                else {
                    if (rank != float(std::uint32_t(rank))) throw std::invalid_argument("main delay ordinal is not integral");
                    main_ranks.push_back(std::uint32_t(rank));
                }
            }
    }
    result.accepted_glyphs = targets.size();
    const auto charge = [&] {
        if (result.scheduled_tweens >= limits.max_tweens - live_tweens)
            throw std::length_error("owned text tween budget exceeded");
        ++result.scheduled_tweens;
    };
    for (std::size_t configuration_index = 0; configuration_index < specs.size(); ++configuration_index) {
        const auto& spec = specs[configuration_index];
        auto main_delays = main_ranks, block_delays = block_ranks;
        auto ruby_delays = ruby_ranks;
        if (spec.random_delay) {
            if (spec.entire_block) shuffle_delays(block_delays, state.delay_random_state);
            else { shuffle_delays(main_delays, state.delay_random_state); shuffle_delays(ruby_delays, state.delay_random_state); }
        }
        TextTweenDelayTables table;
        if (!state.next_delay_table || state.next_delay_table == UINT64_MAX)
            throw std::overflow_error("text assignment table identity exhausted");
        table.id = state.next_delay_table++; table.configuration_index = std::uint32_t(configuration_index);
        table.cursor = first; table.configuration = spec; table.main_ranks = std::move(main_delays);
        table.ruby_ranks = std::move(ruby_delays); table.block_ranks = std::move(block_delays);
        table.selected_blocks = block_targets;
        for (const auto& entry : targets)
            (entry.ruby ? table.ruby_targets : table.main_targets).push_back(entry.id);
        for (const auto& block : message.actual_blocks) table.block_targets.push_back(block.layout.id);
        if (spec.entire_block) {
            if (!message.blocks.empty() && message.actual_blocks.empty())
                throw std::logic_error("whole-Block animation requires actual observed Ready receivers");
            for (std::size_t i = 0; i < block_targets.size(); ++i) {
                charge(); table.registrations.push_back(schedule_tween(state, message, TextTweenTargetKind::block,
                    block_targets[i], float(table.block_ranks.at(i)), false, spec));
            }
        } else for (const auto& entry : targets) {
            const auto& target = glyph(message, entry.id);
            if (target.input.missing_font || (spec.observed_float_alpha && target.input.advance_only)) continue;
            if (!spec.observed_float_alpha && std::any_of(message.tweens.begin(), message.tweens.end(), [&](const auto& work) {
                return work.target_kind == TextTweenTargetKind::glyph && work.glyph == entry.id && work.property == spec.property;
            })) throw std::logic_error("legacy overlapping active property target is unsupported");
            const auto rank = entry.ruby ? table.ruby_ranks.at(entry.table_index) : float(table.main_ranks.at(entry.table_index));
            charge(); table.registrations.push_back(schedule_tween(state, message, TextTweenTargetKind::glyph,
                entry.id, rank, entry.ruby, spec));
        }
        if (!table.registrations.empty()) message.delay_tables.push_back(std::move(table));
    }
    return result;
}
template<class Page> void prune_delay_tables(Page& page) {
    for (auto& table : page.delay_tables) {
        table.registrations.erase(std::remove_if(table.registrations.begin(), table.registrations.end(), [&](auto id) {
            return std::none_of(page.tweens.begin(), page.tweens.end(), [&](const auto& work) { return work.registration == id; });
        }), table.registrations.end());
    }
    page.delay_tables.erase(std::remove_if(page.delay_tables.begin(), page.delay_tables.end(),
        [](const auto& table) { return table.registrations.empty(); }), page.delay_tables.end());
}
void retire_current_work(State& state, Message& source, std::vector<TextRetiredPage>& rows) {
    const auto moved = [](const auto& work) {
        return work.observed_alpha && work.finished && !work.ordinary_query_owned;
    };
    if (std::none_of(source.tweens.begin(), source.tweens.end(), moved)) return;
    // A real configuration table is moved as one identity. Native/Project
    // producers do not mix released and owned work inside one table. Refuse an
    // unsupported imported mixture rather than duplicate or invent a table ID.
    for (const auto& table : source.delay_tables) {
        std::size_t transferred = 0;
        for (const auto id : table.registrations) {
            const auto work = std::find_if(source.tweens.begin(), source.tweens.end(),
                [id](const auto& entry) { return entry.registration == id; });
            if (work != source.tweens.end() && moved(*work)) ++transferred;
        }
        if (transferred && transferred != table.registrations.size())
            throw std::logic_error("retirement of a partially query-released delay table is unsupported");
    }
    Message retained = source;
    retained.owner = new_owner(state);
    retained.outgoing.reset();
    retained.tweens.erase(std::remove_if(retained.tweens.begin(), retained.tweens.end(),
        [&](const auto& work) { return !moved(work); }), retained.tweens.end());
    prune_delay_tables(retained);
    // Actual receiver values and actual shared child/image leases are copied.
    // The completed work performs no further setters; manager advance removes
    // its registrations without reanchoring or touching the new visible page.
    const auto owner = retained.owner, original = source.owner;
    state.retired.emplace(owner, std::move(retained));
    source.tweens.erase(std::remove_if(source.tweens.begin(), source.tweens.end(), moved), source.tweens.end());
    prune_delay_tables(source);
    rows.push_back({owner, original, TextPagePhase::current});
}
void retire_outgoing_work(State& state, Message& source, std::vector<TextRetiredPage>& rows) {
    if (!source.outgoing || source.outgoing->tweens.empty()) return;
    if (std::any_of(source.outgoing->tweens.begin(), source.outgoing->tweens.end(),
        [](const auto& work) { return !work.finished || !work.ordinary_query_owned; }))
        throw std::logic_error("outgoing retirement needs completed clear work with its separate query identity");
    Message retained;
    retained.owner = new_owner(state);
    retained.generation = source.generation; // Preserve actual current/outgoing epoch relation.
    retained.outgoing = std::move(source.outgoing);
    const auto owner = retained.owner;
    state.retired.emplace(owner, std::move(retained));
    source.outgoing.reset();
    rows.push_back({owner, source.owner, TextPagePhase::outgoing});
}
template<class Page> void advance_registered(Page& page, std::uint64_t now, TextAdvanceResult& result) {
    for (auto& tween : page.tweens) {
        if (tween.finished) continue;
        if (tween.observed_alpha && (std::fegetround() != FE_TONEAREST || !now || now > UINT32_MAX
            || (!tween.start && now + tween.delay + tween.duration > UINT32_MAX)))
            throw std::invalid_argument("observed text clock requires positive uint32 without wrap");
        if (!tween.start) tween.start = deadline(now, tween.delay);
        tween.reserved = false;
        const auto end = deadline(*tween.start, tween.duration);
        auto value = tween.from;
        if (now >= end && (!tween.observed_alpha || now > *tween.start)) {
            if (!tween.yoyo) { value = tween.to; tween.finished = true; }
            else {
                if (tween.yoyo > 0) --tween.yoyo;
                std::swap(tween.from, tween.to); tween.reverse = !tween.reverse;
                // One restart for this manager tick. Native Text-created work
                // has loopDelay0; resolved first-delay is not reapplied.
                tween.start = now - end < tween.duration ? end : now;
                if (tween.observed_alpha && deadline(*tween.start, tween.duration) > UINT32_MAX)
                    throw std::invalid_argument("observed text yoyo restart clock overflow");
                value = tween.from;
            }
        }
        if (!tween.finished && now > *tween.start) {
            value = tween.observed_alpha
                ? double(static_cast<float>(evaluate_general_ease(tween.ease, double(now - *tween.start), tween.from,
                    tween.to - tween.from, double(tween.duration))))
                : std::clamp(tween.from + (tween.to - tween.from) * (double(now - *tween.start) / tween.duration), 0.0, 1.0);
        }
        tween_property(page, tween, value); ++result.updated_glyphs;
    }
    const auto before = page.tweens.size();
    page.tweens.erase(std::remove_if(page.tweens.begin(), page.tweens.end(),
        [](const auto& tween) { return tween.finished; }), page.tweens.end());
    result.finished_tweens += before - page.tweens.size(); prune_delay_tables(page);
}
} // namespace

Affine2D text_character_transform(const TextCharacterState& state, const FontGlyph& glyph) {
    for (const auto value : {state.left, state.top, state.scale_x, state.scale_y, state.rotate})
        if (!std::isfinite(value) || std::abs(value) > 1000000)
            throw std::invalid_argument("character transform exceeds finite project bounds");
    const auto angle = state.rotate * (3.14159265358979323846 / 180.0);
    const auto sine = std::sin(angle), cosine = std::cos(angle);
    const double anchor_x = glyph.source.width * 0.5, anchor_y = glyph.source.height * 0.5;
    Affine2D result{cosine * state.scale_x, sine * state.scale_x,
                   -sine * state.scale_y, cosine * state.scale_y, 0, 0};
    result.tx = state.left + anchor_x - result.a * anchor_x - result.c * anchor_y;
    result.ty = state.top + anchor_y - result.b * anchor_x - result.d * anchor_y;
    validate_affine(result); return result;
}
Affine2D text_block_transform(const TextCharacterState& state) {
    for (const auto value : {state.left, state.top, state.scale_x, state.scale_y, state.rotate})
        if (!std::isfinite(value) || std::abs(value) > 1000000)
            throw std::invalid_argument("Block transform exceeds finite project bounds");
    const auto angle = state.rotate * (3.14159265358979323846 / 180.0);
    const auto sine = std::sin(angle), cosine = std::cos(angle);
    Affine2D result{cosine * state.scale_x, sine * state.scale_x,
        -sine * state.scale_y, cosine * state.scale_y, state.left, state.top};
    validate_affine(result); return result;
}

struct OwnedTextCheckpoint::Data { State state; };
struct OwnedTextRollback::Data {
    std::unique_ptr<State> state;
    const State* selection_state = nullptr;
    std::string selected;
    std::shared_ptr<const Scene> scene;
};
OwnedTextRollback::OwnedTextRollback() = default;
OwnedTextRollback::OwnedTextRollback(OwnedTextRollback&&) noexcept = default;
OwnedTextRollback& OwnedTextRollback::operator=(OwnedTextRollback&&) noexcept = default;
OwnedTextRollback::~OwnedTextRollback() = default;
struct OwnedTextClear::Data {
    std::string message;
    std::unique_ptr<State> state;
    std::shared_ptr<const Scene> scene;
    std::size_t payload_bytes = 0;
    std::vector<TextRetiredPage> retired;
};
struct OwnedTextReadyEdit::Data {
    std::unique_ptr<State> state;
    std::shared_ptr<const Scene> scene;
    std::size_t payload_bytes = 0;
};
std::string_view OwnedTextClear::message() const noexcept {
    return data_ ? std::string_view(data_->message) : std::string_view{};
}
std::size_t OwnedTextClear::candidate_payload_bytes() const noexcept {
    return data_ ? data_->payload_bytes : 0;
}
std::size_t OwnedTextReadyEdit::candidate_payload_bytes() const noexcept {
    return data_ ? data_->payload_bytes : 0;
}
const std::vector<TextRetiredPage>& OwnedTextClear::retired_pages() const noexcept {
    static const std::vector<TextRetiredPage> empty;
    return data_ ? data_->retired : empty;
}
struct OwnedTextTimeline::Impl {
    std::uint64_t layout_revision=1;
    void revise_layout() noexcept {
        if (layout_revision!=std::numeric_limits<std::uint64_t>::max()) ++layout_revision;
    }
    OwnedTextLimits limits;
    std::shared_ptr<LayerPropertyOwners> properties;
    std::unique_ptr<State> state;
    std::shared_ptr<const Scene> scene;
    std::optional<RetainedTextResources> retained_resources;
    struct SelectedSceneAdmission {
        std::weak_ptr<const Scene> scene;
        std::weak_ptr<const MessageBudget> layout;
        OwnedMetadataVersion glyph_properties;
    } selected_scene_admission;
    // The cache holds only weak references to page receipts. A retired or
    // edited page releases its own graph when its last actual lease goes away.
    std::array<std::weak_ptr<MessageBudget>, 32> prepared_layouts;
    std::shared_ptr<const unsigned char> owner = std::make_shared<const unsigned char>(0);
    std::weak_ptr<OwnedTextClear::Data> pending_clear;
    std::weak_ptr<OwnedTextReadyEdit::Data> pending_ready;
    bool busy = false;
    explicit Impl(OwnedTextLimits value, std::shared_ptr<LayerPropertyOwners> factory) : limits(value),
        properties(factory ? std::move(factory) : std::make_shared<LayerPropertyOwners>(1)) {
        validate_limits(limits);
        auto initial = std::make_unique<State>();
        Message message; message.owner = new_owner(*initial);
        initial->edit_messages().emplace("", std::move(message));
        publish(std::move(initial));
    }
    ~Impl() {
        for (const auto& layout : prepared_layouts)
            if (const auto retained = layout.lock(); retained && retained->selected_scene
                && retained->selected_scene->timeline.lock() == owner) retained->selected_scene.reset();
    }
    // This private admitted Scene is only retained by the timeline and undo
    // tokens. An empty, unclipped page contains exactly its original line root.
    std::shared_ptr<const Scene> empty_scene;
    std::shared_ptr<const Scene> prepared_scene(const Message& message) {
        if (!message.blocks.empty() || message.outgoing || message.clip)
            return message_scene(message, limits);
        if (!empty_scene) empty_scene = message_scene(message, limits);
        return empty_scene;
    }
    std::shared_ptr<const Scene> prepared_scene(const State& source) {
        return prepared_scene(source.messages().at(source.selected).read());
    }
    bool reusable_selected_graph(const MessageBudget& layout) const {
        for (const auto& child : layout.children) {
            const auto property = child.owner->property(false);
            const auto* held = property.value_readonly();
            if (!held || held->node.image.get() != child.image) return false;
            const auto& node = held->node;
            if (node.intermediate.enabled || node.intermediate.mask || node.intermediate_allocation
                || node.shader || node.ordinary_mask || node.ordinary_mask_transition
                || node.logical_envelope || node.source_owner || node.surface_layer_use)
                return false;
        }
        return true;
    }
    enum class PreparedSceneUse { selection, display };
    bool reusable_layout(const MessageCell& selected, std::uint64_t revision) const {
        const auto& layout = selected.budget;
        return revision && layout && std::fegetround() == FE_TONEAREST
            && (!layout->properties || layout->properties == properties.get()) && !selected.read().outgoing;
    }
    bool matches_layout(const MessageBudget& layout, std::uint64_t revision) const {
        return layout.selected_scene && layout.selected_scene->timeline.lock() == owner
            && layout.selected_scene->glyph_revision == revision;
    }
    // Ready and a clock-only advance can read an already admitted page. The
    // caller still checks the complete text budget. Do not publish a new
    // selection receipt before Ready's caller-supplied admission succeeds.
    std::shared_ptr<const Scene> rechecked_scene(const State& source) {
        const auto& cell = source.messages().at(source.selected);
        const auto revision = properties->glyph_revision();
        if (reusable_layout(cell, revision) && matches_layout(*cell.budget, revision)) {
            const auto& retained = cell.budget->selected_scene->graph;
            retained->validate_retained_metadata();
            return retained;
        }
        return prepared_scene(cell.read());
    }
    std::shared_ptr<const Scene> prepared_selected_scene(const MessageCell& selected, bool reuse = false,
            PreparedSceneUse use = PreparedSceneUse::selection) {
        const bool selecting = use == PreparedSceneUse::selection;
        const auto version = properties->owned_value_version();
        const auto& layout = selected.budget;
        const auto glyph_revision = reuse ? properties->glyph_revision() : 0;
        const bool can_reuse = reusable_layout(selected, glyph_revision);
        if (can_reuse && matches_layout(*layout, glyph_revision)) {
            const auto& scene = layout->selected_scene->graph;
            // Flatten validates the live atlas budget during display.
            // A selection also needs synchronous admission before returning.
            if (selecting) {
                scene->validate_retained_metadata();
                selected_scene_admission = {scene, layout, version};
            }
            return scene;
        }
        auto prepared = prepared_scene(selected.read());
        if (selecting && layout && (!layout->properties || layout->properties == properties.get())
            && version.same_as(properties->owned_value_version()))
            selected_scene_admission = {prepared, layout, version};
        if (can_reuse && prepared->size() <= 128 && reusable_selected_graph(*layout)
            && glyph_revision == properties->glyph_revision()) {
            const auto cap = std::min<std::size_t>(256u * 1024, limits.max_payload_bytes / 16);
            std::size_t remaining = cap;
            std::weak_ptr<MessageBudget>* vacant = nullptr;
            for (auto& slot : prepared_layouts) {
                const auto recorded = slot.lock();
                if (!recorded || !recorded->selected_scene || recorded->selected_scene->timeline.lock() != owner) {
                    slot.reset();
                } else if (recorded->selected_scene->glyph_revision != glyph_revision) {
                    recorded->selected_scene.reset();
                    slot.reset();
                } else {
                    const auto bytes = recorded->selected_scene->bytes;
                    remaining -= std::min(remaining, bytes);
                }
                if (!vacant && slot.expired()) vacant = &slot;
            }
            std::size_t bytes;
            try {
                bytes = prepared->declared_graph_storage_bytes();
            } catch (const std::bad_alloc&) {
                return prepared;
            } catch (const std::length_error&) {
                return prepared;
            }
            if (bytes > remaining || sizeof(MessageBudget::SelectedScene) > remaining - bytes) return prepared;
            bytes += sizeof(MessageBudget::SelectedScene);
            if (vacant) {
                layout->selected_scene = MessageBudget::SelectedScene{owner, prepared, glyph_revision, bytes};
                *vacant = layout;
            }
        }
        return prepared;
    }
    DrawList draw_page(const MessageCell& selected, unsigned width, unsigned height, Color clear) {
        const auto& page = selected.read();
        if (page.blocks.empty() && !page.outgoing && !page.clip) {
            DrawList result{width, height, clear, {}};
            validate_draw_list(result);
            return result;
        }
        if (!page.outgoing && std::fegetround() == FE_TONEAREST && same_published_scene(selected)
            && reusable_selected_graph(*selected.budget))
            return scene->flatten(width, height, clear);
        return prepared_selected_scene(selected, true, PreparedSceneUse::display)->flatten(width, height, clear);
    }
    bool same_published_scene(const MessageCell& selected) const {
        const auto& admission = selected_scene_admission;
        // Detaching a writable MessageCell invalidates the geometry receipt.
        return selected.budget && admission.layout.lock() == selected.budget
            && admission.scene.lock() == scene
            && admission.glyph_properties.same_as(properties->owned_value_version());
    }
    std::shared_ptr<const Scene> prepared_rollback_scene(const State& source) {
        const auto& selected = source.messages().at(source.selected);
        if (same_published_scene(selected)) {
            scene->validate_retained_metadata();
            return scene;
        }
        return prepared_scene(selected.read());
    }
    void publish(std::unique_ptr<State> next, std::optional<std::size_t> payload_ceiling = {}) {
        RetainedTextResources resources(*properties);
        const auto actual = statistics(*next, limits, nullptr, true, &resources);
        if (payload_ceiling && actual.payload_bytes > *payload_ceiling)
            throw std::length_error("actual clone payload exceeds reserved combined layout budget");
        auto staged_scene = prepared_selected_scene(next->messages().at(next->selected));
        revise_layout();
        retained_resources.reset();
        state.swap(next);
        scene.swap(staged_scene);
        if (resources.supported) retained_resources.emplace(std::move(resources));
    }
    Message clone_value(TextOwnerId source_owner, bool copy_state,
        const CloneBlockOrder& block_order,
        const std::function<void(TextPagePhase, std::size_t)>& after_block,
        std::size_t source_ceiling) {
        Message result = copy_state ? owner_message(*state, source_owner) : Message{};
        result.owner = 0; result.tweens.clear();
        result.delay_tables.clear();
        if (result.outgoing) { result.outgoing->tweens.clear(); result.outgoing->delay_tables.clear(); }
        using Position = std::pair<std::size_t, std::size_t>;
        using Order = std::vector<std::vector<Position>>;
        const auto prepare_order = [&](const auto& page, TextPagePhase phase) {
            Order order;
            const auto requested = block_order.find(phase);
            if (requested == block_order.end()) {
                order.resize(page.blocks.size());
                for (std::size_t b = 0; b < page.blocks.size(); ++b)
                    for (std::size_t g = 0; g < page.blocks[b].glyphs.size(); ++g)
                        order[b].emplace_back(b, g);
                return order;
            }
            // Resolve all actual layout membership before any effectful child
            // copy. An append batch may span several native Block receivers.
            std::map<std::uint32_t, Position> remaining;
            for (std::size_t b = 0; b < page.blocks.size(); ++b)
                for (std::size_t g = 0; g < page.blocks[b].glyphs.size(); ++g)
                    if (!remaining.emplace(page.blocks[b].glyphs[g].id, Position{b,g}).second)
                        throw std::logic_error("clone source contains duplicate actual character identities");
            order.reserve(requested->second.size());
            for (const auto& block : requested->second) {
                order.emplace_back(); order.back().reserve(block.size());
                for (const auto id : block) {
                    const auto found = remaining.find(id);
                    if (found == remaining.end())
                        throw std::logic_error("clone layout contains an absent or repeated actual character");
                    order.back().push_back(found->second); remaining.erase(found);
                }
            }
            if (!remaining.empty()) throw std::logic_error("clone layout omits actual characters");
            return order;
        };
        Order current, outgoing;
        if (copy_state) {
            current = prepare_order(result, TextPagePhase::current);
            if (result.outgoing) outgoing = prepare_order(*result.outgoing, TextPagePhase::outgoing);
        }
        const auto clone_page = [&](auto& page, TextPagePhase phase, const Order& order) {
            for (std::size_t block = 0; block < order.size(); ++block) {
                for (const auto& position : order[block]) {
                    const auto b = position.first, g = position.second;
                    auto& target = page.blocks[b].glyphs[g];
                    if (target.link_character) {
                        // LinkChar returns its earlier child leases and changes the
                        // source child. Publish every completed source transfer, so
                        // later child-copy failure cannot rewind earlier transfers.
                        auto next = this->copy(); auto& message = edit_owner_message(*next, source_owner);
                        auto& original = phase == TextPagePhase::current ? message.blocks[b].glyphs[g]
                            : message.outgoing->blocks[b].glyphs[g];
                        if (original.children.ordinary) original.children.ordinary = original.children.ordinary->clone_owner(true);
                        original.children.extra.reset(); original.input.emphasis_glyph.reset(); original.input.emphasis_solid.reset();
                        original.square_pulse.reset();
                        publish(std::move(next), source_ceiling);
                    } else if (target.children.ordinary) target.children.ordinary = target.children.ordinary->clone_owner(true);
                }
                if (after_block) after_block(phase, block);
            }
        };
        if (copy_state) {
            clone_page(result, TextPagePhase::current, current);
            if (result.outgoing) clone_page(*result.outgoing, TextPagePhase::outgoing, outgoing);
        }
        return result;
    }
    struct RootClone {
        std::unique_ptr<State> state;
        std::size_t payload;
    };
    RootClone plan_root_clone(std::string_view id) const {
        const auto found = state->messages().find(id);
        if (found == state->messages().end()) throw std::invalid_argument("clone preflight source is absent");
        auto planned = copy();
        // The old placement keeps the original immutable message value.
        // The new named owner detaches its value and receives a new identity.
        planned->retired.emplace(found->second.read().owner, found->second);
        auto& target = planned->edit_messages().assign_new_owner(id, new_owner(*planned));
        // CTextLayer::Clone clears the clone's query handles. If the source
        // still has display work, only the clone's Ready flag is invalidated.
        if (ordinary_query_count(target) != 0) target.prepared = false;
        target.tweens.clear(); target.delay_tables.clear();
        auto payload = statistics(*planned, limits).payload_bytes;
        for (const auto& block : target.blocks) for (const auto& glyph : block.glyphs)
            if (glyph.children.ordinary) add(payload, sizeof(TextGlyphOwner), limits.max_payload_bytes,
                "clone planned glyph-child payload budget exceeded");
        return {std::move(planned), payload};
    }
    std::unique_ptr<State> copy() const { return std::make_unique<State>(*state); }
    Message& selected(State& value) const { return value.edit_messages().at(value.selected).edit(); }
    const Message& selected() const { return state->messages().at(state->selected).read(); }
    std::size_t finish(bool cancel, std::vector<TextRetiredPage>* retired = nullptr) {
        Guard guard(busy, !pending_clear.expired() || !pending_ready.expired());
        auto next = copy();
        auto& message = selected(*next);
        const auto count = finish_ordinary(message);
        std::vector<TextRetiredPage> created;
        if (cancel) {
            retire_current_work(*next, message, created);
            message.tweens.clear(); message.delay_tables.clear(); message.prepared = false;
        }
        else {
            message.tweens.erase(std::remove_if(message.tweens.begin(), message.tweens.end(),
                [](const auto& work) { return !work.observed_alpha; }), message.tweens.end());
            prune_delay_tables(message);
        }
        publish(std::move(next));
        if (retired) *retired = std::move(created);
        return count;
    }
};
OwnedTextTimeline::OwnedTextTimeline(OwnedTextLimits limits, std::shared_ptr<LayerPropertyOwners> properties)
    : impl_(std::make_unique<Impl>(limits, std::move(properties))) {}
OwnedTextTimeline::~OwnedTextTimeline() = default;
void OwnedTextTimeline::visit_draw_pages(const std::function<void(std::string_view,TextOwnerId,bool)>& visitor) const {
    if (!visitor) throw std::invalid_argument("text page enumeration requires a visitor");
    for (const auto& item:impl_->state->messages()) {
        const auto& page=item.second.read();
        visitor(item.first,page.owner,page.next || bool(page.outgoing));
    }
}
std::string_view OwnedTextTimeline::selected_message() const noexcept { return impl_->state->selected; }
std::optional<OwnedTextTimeline::OwnerPageInfo> OwnedTextTimeline::owner_page_info(TextOwnerId owner) const noexcept {
    const auto named = impl_->state->messages().find_owner(owner);
    if (named != impl_->state->messages().end()) {
        const auto& message = named->second.read();
        return OwnerPageInfo{named->first, message.next, message.prepared};
    }
    const auto found = impl_->state->retired.find(owner);
    if (found == impl_->state->retired.end()) return std::nullopt;
    const auto& message = found->second.read();
    return OwnerPageInfo{std::nullopt, message.next, message.prepared};
}
std::optional<std::string_view> OwnedTextTimeline::owner_name(TextOwnerId owner) const noexcept {
    const auto named = impl_->state->messages().find_owner(owner);
    if (named != impl_->state->messages().end()) return named->first;
    return std::nullopt;
}
std::uint32_t OwnedTextTimeline::owner_text_count(TextOwnerId owner) const {
    return owner_message(*impl_->state, owner).next;
}
void OwnedTextTimeline::create_message(std::string_view id) {
    Guard guard(impl_->busy, has_staged_update());
    name(id, impl_->limits);
    if (impl_->state->messages().find(id) != impl_->state->messages().end())
        throw std::invalid_argument("owned text message already exists");
    auto next = impl_->copy();
    Message message; message.owner = new_owner(*next);
    next->edit_messages().emplace(std::string(id), std::move(message));
    impl_->publish(std::move(next));
}
void OwnedTextTimeline::select_message(std::string_view id) {
    Guard guard(impl_->busy, has_staged_update());
    name(id, impl_->limits);
    const auto found = impl_->state->messages().find(id);
    if (found == impl_->state->messages().end())
        throw std::invalid_argument("owned text message is missing");
    // The text budget is common to both selections. Recheck the properties
    // and distinct atlas shapes before borrowing its last admission.
    std::string selected(id);
    std::optional<RetainedTextResources> resources;
    if (!impl_->retained_resources || !impl_->retained_resources->unchanged()) {
        resources.emplace(*impl_->properties);
        (void)statistics(*impl_->state, impl_->limits, nullptr, true, &*resources);
    }
    auto scene = impl_->prepared_selected_scene(found->second, true);
    impl_->revise_layout();
    impl_->state->selected.swap(selected);
    impl_->scene.swap(scene);
    if (resources) {
        impl_->retained_resources.reset();
        if (resources->supported) impl_->retained_resources.emplace(std::move(*resources));
    }
}
TextOwnerId OwnedTextTimeline::message_owner(std::string_view id) const {
    const auto found = impl_->state->messages().find(id);
    if (found == impl_->state->messages().end()) throw std::invalid_argument("owned text message is missing");
    return found->second.read().owner;
}
std::size_t OwnedTextTimeline::clone_message_payload_bytes(std::string_view id) const {
    if (impl_->busy || has_staged_update()) throw std::logic_error("clone preflight during mutation is unsupported");
    return impl_->plan_root_clone(id).payload;
}
std::size_t OwnedTextTimeline::clone_message_payload_bytes(std::string_view source,
        std::string_view destination, bool copy) const {
    if (impl_->busy || has_staged_update()) throw std::logic_error("clone preflight during mutation is unsupported");
    name(source, impl_->limits); name(destination, impl_->limits);
    const auto found = impl_->state->messages().find(source);
    if (found == impl_->state->messages().end() || impl_->state->messages().count(destination))
        throw std::invalid_argument("clone preflight source/destination is invalid");
    auto planned = impl_->copy();
    Message target = copy ? found->second.read() : Message{};
    target.owner = new_owner(*planned); target.tweens.clear(); target.delay_tables.clear();
    if (target.outgoing) { target.outgoing->tweens.clear(); target.outgoing->delay_tables.clear(); }
    auto inserted = planned->edit_messages().emplace(std::string(destination), std::move(target));
    auto payload = statistics(*planned, impl_->limits).payload_bytes;
    const auto child_charge = [&](const auto& page) {
        for (const auto& block : page.blocks) for (const auto& glyph : block.glyphs)
            if (glyph.children.ordinary) add(payload, sizeof(TextGlyphOwner), impl_->limits.max_payload_bytes,
                "clone planned glyph-child payload budget exceeded");
    };
    if (copy) {
        child_charge(inserted.first->second.read());
        if (inserted.first->second.read().outgoing) child_charge(*inserted.first->second.read().outgoing);
    }
    return payload;
}
void OwnedTextTimeline::clone_message(std::string_view id, TextCloneAdmission admission) {
    // Validate an external fixed reservation before touching the named owner.
    (void)clone_ceiling(impl_->limits, admission);
    clone_message_with_layout(id, [admission](std::size_t) { return admission.reserved_layout_payload_bytes; });
}
void OwnedTextTimeline::clone_message_with_layout(std::string_view id,
        const std::function<std::size_t(std::size_t)>& reserve_layout, ClonedRootSelection selection) {
    if (impl_->busy || has_staged_update()) throw std::logic_error("clone preflight during mutation is unsupported");
    auto planned = impl_->plan_root_clone(id);
    TextCloneAdmission admission;
    admission.reserved_layout_payload_bytes = reserve_layout(planned.payload);
    const auto ceiling = clone_ceiling(impl_->limits, admission);
    if (planned.payload > ceiling)
        throw std::length_error("planned clone payload exceeds reserved combined layout budget");
    Guard guard(impl_->busy, has_staged_update());
    const auto found = impl_->state->messages().find(id);
    if (found == impl_->state->messages().end()) throw std::invalid_argument("owned text message is missing");
    if (found->second.read().outgoing)
        throw std::logic_error("message root conversion with an outgoing page is unsupported");
    for (const auto& block : found->second.read().blocks) for (const auto& target : block.glyphs)
        if (target.square_pulse)
            throw std::logic_error("message root cloning with an active square pulse is outside the verified clone domain");
    // Use the exact candidate admitted above. Effectful child cloning and the
    // final actual-payload check still precede the same atomic publication.
    auto next = std::move(planned.state);
    auto& message = next->edit_messages().at(std::string(id)).edit();
    auto& source = next->retired.at(found->second.read().owner);
    for (std::size_t b = 0; b < message.blocks.size(); ++b)
        for (std::size_t g = 0; g < message.blocks[b].glyphs.size(); ++g) {
            auto& target = message.blocks[b].glyphs[g];
            if (target.link_character) {
                auto& original = source.edit().blocks[b].glyphs[g];
                if (original.children.ordinary) original.children.ordinary = original.children.ordinary->clone_owner(true);
                original.children.extra.reset(); original.input.emphasis_glyph.reset(); original.input.emphasis_solid.reset();
                original.square_pulse.reset();
            } else if (target.children.ordinary) target.children.ordinary = target.children.ordinary->clone_owner(true);
        }
    // Child cloning has finished with the original selection in effect.
    // Admit and prepare the clone's selected Scene in the same publication.
    if (selection == ClonedRootSelection::select) next->selected = id;
    impl_->publish(std::move(next), ceiling);
}
TextOwnerId OwnedTextTimeline::clone_message(std::string_view source_id, std::string_view destination,
        bool copy, TextCloneAdmission admission) {
    return clone_message_impl(source_id, destination, copy, {}, {}, admission);
}
TextOwnerId OwnedTextTimeline::clone_message_impl(std::string_view source_id, std::string_view destination, bool copy,
    const CloneBlockOrder& blocks, const std::function<void(TextPagePhase, std::size_t)>& after_block,
    TextCloneAdmission admission) {
    const auto ceiling = clone_ceiling(impl_->limits, admission);
    if (clone_message_payload_bytes(source_id, destination, copy) > ceiling)
        throw std::length_error("planned clone payload exceeds reserved combined layout budget");
    Guard guard(impl_->busy, has_staged_update());
    name(source_id, impl_->limits); name(destination, impl_->limits);
    const auto found = impl_->state->messages().find(source_id);
    if (found == impl_->state->messages().end()) throw std::invalid_argument("text clone source is missing");
    if (impl_->state->messages().count(destination)) throw std::invalid_argument("text clone destination already exists");
    if (statistics(*impl_->state, impl_->limits).messages >= impl_->limits.max_messages)
        throw std::length_error("text clone owner budget exceeded");
    // A native new Text receiver has independent work ID maps, while copied
    // glyph values/pages retain their then-current state. Source work continues.
    Message result = impl_->clone_value(found->second.read().owner, copy, blocks, after_block, ceiling);
    auto next = impl_->copy(); result.owner = new_owner(*next); const auto owner = result.owner;
    next->edit_messages().emplace(std::string(destination), std::move(result));
    impl_->publish(std::move(next), ceiling); return owner;
}
std::size_t OwnedTextTimeline::clone_owner_payload_bytes_to(const OwnedTextTimeline& destination,
        TextOwnerId source) const {
    if (&destination == this || impl_->properties != destination.impl_->properties)
        throw std::invalid_argument("owner fork requires distinct containers with one actual property authority");
    if (impl_->busy || destination.impl_->busy || has_staged_update() || destination.has_staged_update())
        throw std::logic_error("owner fork preflight during mutation is unsupported");
    const auto& initial = *destination.impl_->state;
    if (initial.messages().size() != 1 || !initial.retired.empty() || !initial.selected.empty()
        || initial.messages().begin()->first != "" || initial.messages().begin()->second.read().next
        || initial.messages().begin()->second.read().outgoing || !initial.messages().begin()->second.read().tweens.empty())
        throw std::logic_error("owner fork destination is not a fresh isolated Text");
    auto next = destination.impl_->copy();
    auto value = owner_message(*impl_->state, source);
    value.owner = next->messages().at("").read().owner;
    value.tweens.clear(); value.delay_tables.clear();
    if (value.outgoing) { value.outgoing->tweens.clear(); value.outgoing->delay_tables.clear(); }
    next->edit_messages().at("") = MessageCell(std::move(value));
    auto payload = statistics(*next, destination.impl_->limits).payload_bytes;
    const auto children = [&](const auto& page) {
        for (const auto& block : page.blocks) for (const auto& glyph : block.glyphs)
            if (glyph.children.ordinary) add(payload, sizeof(TextGlyphOwner), destination.impl_->limits.max_payload_bytes,
                "owner fork planned child payload budget exceeded");
    };
    children(next->messages().at("").read());
    if (next->messages().at("").read().outgoing) children(*next->messages().at("").read().outgoing);
    return payload;
}
TextOwnerId OwnedTextTimeline::clone_owner_to(OwnedTextTimeline& destination, TextOwnerId source,
        const CloneBlockOrder& blocks, const std::function<void(TextPagePhase, std::size_t)>& after_block,
        TextCloneAdmission source_admission, TextCloneAdmission destination_admission) {
    const auto source_ceiling = clone_ceiling(impl_->limits, source_admission);
    const auto destination_ceiling = clone_ceiling(destination.impl_->limits, destination_admission);
    if (statistics(*impl_->state, impl_->limits).payload_bytes > source_ceiling
        || clone_owner_payload_bytes_to(destination, source) > destination_ceiling)
        throw std::length_error("planned owner fork exceeds actual combined layout budget");
    Guard source_guard(impl_->busy, has_staged_update());
    Guard destination_guard(destination.impl_->busy, destination.has_staged_update());
    // The map node and both reservations exist before any real child/target
    // copies. Already completed source Link transfers remain on later failure.
    auto next = destination.impl_->copy();
    const auto owner = next->messages().at("").read().owner;
    auto value = impl_->clone_value(source, true, blocks, after_block, source_ceiling);
    value.owner = owner; next->edit_messages().at("") = MessageCell(std::move(value));
    next->clock = impl_->state->clock;
    destination.impl_->publish(std::move(next), destination_ceiling);
    return owner;
}
TextGlyphChildren OwnedTextTimeline::owner_glyph_children(TextOwnerId owner, std::uint32_t character,
    TextPagePhase phase) const {
    if (impl_->busy) throw std::logic_error("glyph child query during text mutation is unsupported");
    const auto& message = owner_message(*impl_->state, owner);
    const auto* blocks = &message.blocks;
    if (phase == TextPagePhase::outgoing) {
        if (!message.outgoing) throw std::invalid_argument("glyph child outgoing page is absent");
        blocks = &message.outgoing->blocks;
    } else if (phase != TextPagePhase::current) throw std::invalid_argument("unknown glyph child page phase");
    for (const auto& block : *blocks) for (const auto& glyph : block.glyphs)
        if (glyph.id == character) return glyph.children;
    throw std::invalid_argument("glyph child character is absent");
}
std::shared_ptr<LayerPropertyOwners> OwnedTextTimeline::property_factory() const noexcept { return impl_->properties; }
void OwnedTextTimeline::collect_retired(const std::vector<TextOwnerId>& retained) noexcept {
    collect_retired(retained.data(), retained.size());
}
void OwnedTextTimeline::collect_retired(const TextOwnerId* retained, std::size_t count) noexcept {
    if (impl_->busy || has_staged_update()) std::terminate();
    for (auto it = impl_->state->retired.begin(); it != impl_->state->retired.end();) {
        bool keep = false;
        for (std::size_t index = 0; index < count; ++index) if (retained[index] == it->first) { keep = true; break; }
        // The global manager owns retained work independently of a Scene lease
        // and of normal/clear query membership. Only advance removes its IDs.
        const auto& message = it->second.read();
        if (!message.tweens.empty() || (message.outgoing && !message.outgoing->tweens.empty())) keep = true;
        if (keep) ++it;
        else {
            impl_->retained_resources.reset();
            impl_->revise_layout();
            it = impl_->state->retired.erase(it);
        }
    }
}
bool OwnedTextTimeline::contains_owner(TextOwnerId owner) const noexcept {
    return impl_->state->messages().find_owner(owner) != impl_->state->messages().end()
        || impl_->state->retired.count(owner);
}
bool OwnedTextTimeline::owner_prepared(TextOwnerId owner) const {
    return owner_message(*impl_->state, owner).prepared;
}
bool OwnedTextTimeline::owner_has_outgoing_page(TextOwnerId owner) const noexcept {
    const auto named = impl_->state->messages().find_owner(owner);
    if (named != impl_->state->messages().end()) return bool(named->second.read().outgoing);
    const auto found = impl_->state->retired.find(owner);
    return found != impl_->state->retired.end() && bool(found->second.read().outgoing);
}
std::optional<std::uint64_t> OwnedTextTimeline::owner_page_generation(TextOwnerId owner,
        TextPagePhase phase) const noexcept {
    const Message* actual = nullptr;
    const auto named = impl_->state->messages().find_owner(owner);
    if (named != impl_->state->messages().end()) actual = &named->second.read();
    if (!actual) {
        const auto found = impl_->state->retired.find(owner);
        if (found != impl_->state->retired.end()) actual = &found->second.read();
    }
    if (!actual) return std::nullopt;
    if (phase == TextPagePhase::current) return actual->generation;
    if (phase == TextPagePhase::outgoing && actual->outgoing) return actual->outgoing->generation;
    return std::nullopt;
}
std::vector<OwnedTextBlockSnapshot> OwnedTextTimeline::owner_current_blocks(TextOwnerId owner) const {
    if (impl_->busy) throw std::logic_error("owned text glyph query during mutation is unsupported");
    return block_snapshots(owner_message(*impl_->state, owner).blocks);
}
std::vector<TextBlockReceiverSnapshot> OwnedTextTimeline::owner_actual_blocks(TextOwnerId owner, TextPagePhase phase) const {
    if (impl_->busy) throw std::logic_error("actual Block snapshot during text mutation");
    const auto& message = owner_message(*impl_->state, owner);
    if (phase == TextPagePhase::current) return message.actual_blocks;
    if (phase != TextPagePhase::outgoing || !message.outgoing) throw std::invalid_argument("actual Block page phase is absent");
    return message.outgoing->actual_blocks;
}
std::vector<TextBlockReceiverSnapshot> OwnedTextTimeline::preview_actual_blocks(TextOwnerId owner,
        const std::vector<TextBlockLayout>& layouts) const {
    if (impl_->busy || has_staged_update()) throw std::logic_error("actual Block preview during text mutation");
    return prepare_actual_block_values(owner_message(*impl_->state, owner), layouts);
}
void OwnedTextTimeline::recheck_display_ready(const std::function<void(std::size_t)>& admit) {
    Guard guard(impl_->busy,has_staged_update());
    if (!impl_->selected().prepared || !admit) throw std::logic_error("display admission requires a prepared selected message");
    const auto checked=statistics(*impl_->state,impl_->limits);
    auto scene=impl_->rechecked_scene(*impl_->state);
    admit(checked.payload_bytes);
    impl_->scene.swap(scene);
}
std::uint64_t OwnedTextTimeline::preview_layout_revision() const noexcept {
    const auto revision=impl_->layout_revision;
    return revision==std::numeric_limits<std::uint64_t>::max() ? 0 : revision;
}
std::uint64_t OwnedTextTimeline::preview_glyph_revision() const noexcept {
    return impl_->properties->glyph_revision();
}
std::shared_ptr<const void> OwnedTextTimeline::preview_state_key(TextOwnerId owner) const {
    return owner_cell(std::as_const(*impl_->state),owner).preview_key();
}
namespace {
template<class Visitor>
bool visit_factory_child_geometry(const Message& message,Visitor&& visit) {
    std::size_t index=0;
    for (const auto& block:message.blocks) for (const auto& glyph:block.glyphs) {
        // A foreign child may execute code when queried. Let the ordinary
        // preview own its exact call order and error behavior.
        const auto* child=dynamic_cast<const TextGlyphOwner*>(glyph.children.ordinary.get());
        if (!child || glyph.id!=index) return false;
        const auto view=child->property(false);
        const auto* held=view.value_readonly();
        if (!held || !visit(index++,OwnedTextTimeline::ChildGeometry{held->node.logical_bounds(),held->node.properties.transform},*child,held->node))
            return false;
    }
    return index==message.next;
}
}
namespace {
bool fixed_child_geometry(const TextGlyphOwner& child,const SceneNode& node,const LayerPropertyOwners& factory) {
    if (&child.property_owners()!=&factory) return false;
    if (node.kind==SceneNodeKind::solid) return true;
    const auto crop=node.logical_clip_rectangle();
    return crop && crop->width && crop->height;
}
bool same_preview_children(const Message& message,const std::vector<OwnedTextTimeline::ChildGeometry>& expected,
                           const LayerPropertyOwners* factory=nullptr,bool* fixed=nullptr) {
    if (message.next!=expected.size()) return false;
    return visit_factory_child_geometry(message,[&](std::size_t i,const OwnedTextTimeline::ChildGeometry& value,const TextGlyphOwner& child,const SceneNode& node) {
        if (fixed && *fixed) *fixed=fixed_child_geometry(child,node,*factory);
        static_assert(sizeof(FloatRect)==4*sizeof(double) && sizeof(Affine2D)==6*sizeof(double));
        return std::memcmp(&value.bounds,&expected[i].bounds,sizeof(value.bounds))==0
            && std::memcmp(&value.transform,&expected[i].transform,sizeof(value.transform))==0;
    });
 }
}
bool OwnedTextTimeline::preview_children_match(TextOwnerId owner,const std::vector<ChildGeometry>& expected) const {
    return same_preview_children(owner_message(*impl_->state,owner),expected);
}
bool OwnedTextTimeline::matches_preview(TextOwnerId owner,const std::optional<std::string>& name,
        const std::shared_ptr<const void>& key,const std::vector<ChildGeometry>& children) const {
    bool ignored=false;
    return matches_preview(owner,name,key,children,ignored);
}
bool OwnedTextTimeline::matches_preview(TextOwnerId owner,const std::optional<std::string>& name,
        const std::shared_ptr<const void>& key,const std::vector<ChildGeometry>& children,bool& fixed) const {
    fixed=true;
    const auto& state=*impl_->state;
    const MessageCell* cell=nullptr;
    if (name) {
        const auto row=state.messages().find(*name);
        if (row!=state.messages().end()) cell=&row->second;
    } else {
        const auto row=state.retired.find(owner);
        if (row!=state.retired.end()) cell=&row->second;
    }
    return cell && cell->read().owner==owner && cell->has_preview_key(key)
        && same_preview_children(cell->read(),children,impl_->properties.get(),&fixed);
}
bool OwnedTextTimeline::capture_preview_children(TextOwnerId owner,std::vector<ChildGeometry>& out) const {
    bool ignored=false;
    return capture_preview_children(owner,out,ignored);
}
bool OwnedTextTimeline::capture_preview_children(TextOwnerId owner,std::vector<ChildGeometry>& out,bool& fixed) const {
    const auto& message=owner_message(*impl_->state,owner);
    out.clear();out.reserve(message.next);
    fixed=true;
    return visit_factory_child_geometry(message,[&](std::size_t,const ChildGeometry& value,
            const TextGlyphOwner& child,const SceneNode& node) {
        fixed=fixed && fixed_child_geometry(child,node,*impl_->properties);
        out.push_back(value);return true;
    });
}
std::vector<OwnedTextTimeline::LogicalCharacter> OwnedTextTimeline::borrow_logical_characters(TextOwnerId owner) const {
    if (impl_->busy || has_staged_update()) throw std::logic_error("logical characters queried during text mutation");
    const auto& message = owner_message(*impl_->state, owner);
    std::vector<LogicalCharacter> characters;
    characters.reserve(message.next);
    for (const auto& block : message.blocks) for (const auto& target : block.glyphs) {
        if (target.id != characters.size()) throw std::logic_error("logical character IDs are not contiguous");
        characters.push_back({&target.input, &target.character, target.children.ordinary.get()});
    }
    return characters;
}
std::vector<TextCharacterGeometry> OwnedTextTimeline::owner_character_geometry(TextOwnerId owner) const {
    const auto& message = owner_message(*impl_->state, owner);
    if (!message.prepared) throw std::logic_error("character geometry requires its actual Ready owner");
    std::vector<TextCharacterGeometry> result;
    for (const auto& block : message.blocks) for (const auto& target : block.glyphs) {
        if ((target.input.advance_only || target.input.missing_font) && !target.input.emphasis_solid) continue;
        const auto receiver = glyph_block(message, target.id);
        const auto node = target.input.emphasis_solid ? square_node(target, receiver) : character_node(target, false, receiver);
        DrawQuad quad; quad.image = node.image; quad.transform = node.properties.transform;
        quad.bounds = node.bounds; quad.source = node.source; quad.tint = node.properties.tint;
        quad.tint.a *= node.properties.opacity; quad.clip = message.clip; quad.sampling = node.sampling;
        quad.style = node.style;
        const auto hit = target.input.emphasis_solid ? square_node(target, receiver) : character_node(target, true, receiver);
        DrawQuad hit_quad; hit_quad.image = hit.image; hit_quad.transform = hit.properties.transform;
        hit_quad.bounds = hit.bounds; hit_quad.source = hit.source; hit_quad.clip = message.clip;
        hit_quad.sampling = hit.sampling; hit_quad.tint = Color{}; hit_quad.style = hit.style;
        result.push_back({target.id, target.input.ruby_annotation,
            target.character.scale_x > 0 && target.character.scale_y > 0
                && (!receiver || (receiver->character.scale_x > 0 && receiver->character.scale_y > 0)),
            std::move(quad), std::move(hit_quad), 0});
    }
    return result;
}
void OwnedTextTimeline::set_character_emphasis(TextOwnerId owner,
        const std::vector<std::uint32_t>& ids, bool enabled, double square_alpha) {
    Guard guard(impl_->busy, has_staged_update()); opacity(square_alpha);
    auto next = impl_->copy(); auto& message = edit_owner_message(*next, owner);
    std::set<std::uint32_t> unique;
    for (const auto id : ids) {
        if (!unique.insert(id).second) throw std::invalid_argument("duplicate emphasis character identity");
        auto& target = glyph(message, id);
        if (target.input.emphasis_glyph) target.emphasized = enabled;
        if (target.input.emphasis_solid) target.square_alpha = square_alpha;
    }
    impl_->publish(std::move(next));
}
void OwnedTextTimeline::change_square_emphasis(TextOwnerId owner,
        const std::vector<std::uint32_t>& ids, TextSquareEmphasis action) {
    Guard guard(impl_->busy, has_staged_update());
    if (action != TextSquareEmphasis::begin && action != TextSquareEmphasis::end
        && action != TextSquareEmphasis::cancel)
        throw std::invalid_argument("unknown square emphasis action");
    auto next = impl_->copy(); auto& message = edit_owner_message(*next, owner);
    std::set<std::uint32_t> unique;
    for (const auto id : ids) {
        if (!unique.insert(id).second) throw std::invalid_argument("duplicate square character identity");
        auto& target = glyph(message, id);
        if (!target.input.emphasis_solid) continue; // Native absent UI child has no pulse target.
        if (action == TextSquareEmphasis::begin) target.square_pulse = SquareLinkPulse{};
        else if (action == TextSquareEmphasis::end) {
            if (target.square_pulse) target.square_pulse->yoyo = target.square_pulse->reverse ? 0 : 1;
        } else { target.square_pulse.reset(); target.square_alpha = 0; }
    }
    impl_->publish(std::move(next));
}
std::optional<PixelRect> OwnedTextTimeline::owner_clip(TextOwnerId owner, TextPagePhase phase) const {
    const auto& message = owner_message(*impl_->state, owner);
    if (phase == TextPagePhase::current) return message.clip;
    if (phase != TextPagePhase::outgoing) throw std::invalid_argument("unknown text page phase");
    if (!message.outgoing) throw std::logic_error("text owner has no outgoing page");
    return message.outgoing->clip;
}
std::size_t OwnedTextTimeline::owner_drawable_prefix(TextOwnerId owner,
        std::optional<std::uint32_t> last_character, TextPagePhase phase) const {
    const auto& message = owner_message(*impl_->state, owner);
    if (phase == TextPagePhase::outgoing) {
        if (!message.outgoing) throw std::logic_error("text owner has no outgoing page");
        return last_character ? drawable_prefix(*message.outgoing, last_character) : 0;
    }
    if (phase != TextPagePhase::current) throw std::invalid_argument("unknown text page phase");
    return (message.outgoing ? drawable_prefix(*message.outgoing, {}) : 0)
        + (last_character ? drawable_prefix(message, last_character) : 0);
}
OwnedTextReadyEdit OwnedTextTimeline::stage_prepare_owner(TextOwnerId owner,
        const std::vector<TextGlyphPosition>& positions, TextReadyPolicy policy,
        const std::vector<TextBlockLayout>& actual_blocks) {
    Guard guard(impl_->busy, has_staged_update());
    if (policy != TextReadyPolicy::ordinary && policy != TextReadyPolicy::ordinary_observed
        && policy != TextReadyPolicy::geometry_only
        && policy != TextReadyPolicy::invalidate)
        throw std::invalid_argument("unknown owned text Ready policy");
    if (policy == TextReadyPolicy::invalidate && !positions.empty())
        throw std::invalid_argument("text invalidation cannot replace glyph positions");
    auto data = std::make_shared<OwnedTextReadyEdit::Data>();
    data->state = impl_->copy();
    auto& message = edit_owner_message(*data->state, owner);
    std::set<std::uint32_t> moved;
    for (const auto& position : positions) {
        if (!moved.insert(position.id).second) throw std::invalid_argument("duplicate text position target");
        auto& target = glyph(message, position.id);
        target.input.pen = position.pen;
        target.input.layout = position.layout;
        prepared_valid(target.input);
    }
    if (policy == TextReadyPolicy::invalidate) message.prepared = false;
    else if (policy == TextReadyPolicy::geometry_only) message.prepared = true;
    else {
        if (!positions.empty()) message.prepared = false;
        ready_message(message, policy == TextReadyPolicy::ordinary_observed || uses_observed_alpha(message));
    }
    if (!actual_blocks.empty() || (policy != TextReadyPolicy::invalidate && message.next == 0))
        prepare_actual_blocks(message, actual_blocks);
    data->payload_bytes = statistics(*data->state, impl_->limits).payload_bytes;
    data->scene = impl_->prepared_scene(*data->state);
    OwnedTextReadyEdit result;
    result.owner_ = impl_->owner;
    result.data_ = std::move(data);
    impl_->pending_ready = result.data_;
    return result;
}
bool OwnedTextTimeline::can_commit_prepare_owner(const OwnedTextReadyEdit& edit) const noexcept {
    return !impl_->busy && edit.valid() && edit.owner_ == impl_->owner
        && impl_->pending_ready.lock() == edit.data_;
}
bool OwnedTextTimeline::commit_prepare_owner(OwnedTextReadyEdit&& edit) noexcept {
    if (!can_commit_prepare_owner(edit)) return false;
    impl_->retained_resources.reset();
    impl_->revise_layout();
    impl_->state.swap(edit.data_->state);
    impl_->scene.swap(edit.data_->scene);
    impl_->pending_ready.reset();
    edit.data_.reset(); edit.owner_.reset();
    return true;
}
void OwnedTextTimeline::prepare_owner(TextOwnerId owner, const std::vector<TextGlyphPosition>& positions,
                                      bool observed_float_alpha) {
    Guard guard(impl_->busy, has_staged_update());
    const auto& current = owner_message(*impl_->state, owner);
    const bool observed = observed_float_alpha || uses_observed_alpha(current);
    if (observed && std::fegetround() != FE_TONEAREST)
        throw std::invalid_argument("ordinary observed alpha requires nearest-even rounding");
    if (current.prepared && positions.empty()) return;
    auto next = impl_->copy();
    auto& message = edit_owner_message(*next, owner);
    std::set<std::uint32_t> moved;
    for (const auto& position : positions) {
        if (!moved.insert(position.id).second) throw std::invalid_argument("duplicate text position target");
        auto& target = glyph(message, position.id);
        target.input.pen = position.pen;
        target.input.layout = position.layout;
        prepared_valid(target.input);
    }
    if (!positions.empty()) message.prepared = false;
    ready_message(message, observed);
    impl_->publish(std::move(next));
}
DrawList OwnedTextTimeline::owner_draw_list(TextOwnerId owner, unsigned width, unsigned height) const {
    const auto& selected = owner_cell(std::as_const(*impl_->state), owner);
    const auto& message = selected.read();
    if (message.next && !message.prepared)
        throw std::logic_error("owned text root requires preparation");
    return impl_->draw_page(selected, width, height, {0, 0, 0, 0});
}
void OwnedTextTimeline::append_prepared_block(const PreparedTextBlock& input,
                                             const std::vector<TextGlyphPosition>& positions) {
    Guard guard(impl_->busy, has_staged_update());
    const auto current = statistics(*impl_->state, impl_->limits);
    missing_block_valid(input.missing_font);
    if (input.glyphs.empty() && positions.empty() && !input.missing_font)
        throw std::invalid_argument("owned text cannot append an unclassified empty block");
    if (((!input.glyphs.empty() || input.missing_font) && current.blocks >= impl_->limits.max_blocks)
        || input.glyphs.size() > impl_->limits.max_glyphs - current.glyphs)
        throw std::length_error("owned text append block/glyph budget exceeded");
    auto next = impl_->copy();
    auto& message = impl_->selected(*next);
    if (input.page_clip) message.clip = input.page_clip;
    std::set<std::uint32_t> moved;
    for (const auto& position : positions) {
        if (!moved.insert(position.id).second) throw std::invalid_argument("duplicate text position target");
        auto& target = glyph(message, position.id);
        target.input.pen = position.pen;
        target.input.layout = position.layout;
        prepared_valid(target.input);
    }
    if (input.glyphs.size() > std::numeric_limits<std::uint32_t>::max() - message.next)
        throw std::overflow_error("owned text character ID overflow");
    Block block{message.next, {}, input.missing_font};
    auto payload_bytes = current.payload_bytes;
    add(payload_bytes, sizeof(Block) + input.glyphs.size() * sizeof(Glyph), impl_->limits.max_payload_bytes,
        "owned text append payload budget exceeded");
    block.glyphs.reserve(input.glyphs.size());
    std::map<const RgbaImage*, std::shared_ptr<const RgbaImage>> copied;
    auto image_bytes = current.image_bytes;
    auto atlas_count = current.atlases;
    const auto copy_image = [&](std::shared_ptr<const RgbaImage>& target) {
        const auto* image = target.get();
        auto found = copied.find(image);
        if (found == copied.end()) {
            add(atlas_count, 1, impl_->limits.max_atlases, "owned text atlas budget exceeded");
            add(image_bytes, image->pixels.size(), impl_->limits.max_image_bytes, "owned text image byte budget exceeded");
            add(payload_bytes, sizeof(RgbaImage) + image->pixels.size(), impl_->limits.max_payload_bytes,
                "owned text append payload budget exceeded");
            found = copied.emplace(image, seal_immutable_rgba(std::make_shared<const RgbaImage>(*image))).first;
        }
        target = found->second;
    };
    for (const auto& incoming : input.glyphs) {
        opacity(incoming.opacity);
        prepared_valid(incoming);
        auto prepared = incoming;
        if (incoming.advance_only || incoming.missing_font) {
            block.glyphs.push_back({message.next++, std::move(prepared), incoming.opacity, false, incoming.birth_character});
            block.glyphs.back().children = make_glyph_children(block.glyphs.back().input, impl_->properties);
            block.glyphs.back().link_character = bool(incoming.emphasis_glyph || incoming.emphasis_solid);
            continue;
        }
        copy_image(prepared.glyph.image);
        if (prepared.emphasis_glyph) copy_image(prepared.emphasis_glyph->image);
        block.glyphs.push_back({message.next++, std::move(prepared), incoming.opacity, false, incoming.birth_character});
        block.glyphs.back().children = make_glyph_children(block.glyphs.back().input, impl_->properties);
        block.glyphs.back().link_character = bool(incoming.emphasis_glyph || incoming.emphasis_solid);
    }
    if (!block.glyphs.empty() || block.missing_font) message.blocks.push_back(std::move(block));
    message.prepared = false;
    message.actual_blocks_dirty = true;
    impl_->publish(std::move(next));
}
OwnedTextRollback OwnedTextTimeline::stage_rollback() const {
    return stage_rollback(UndoScope::contents);
}
bool OwnedTextTimeline::has_empty_rollback_scene() const noexcept {
    return impl_->empty_scene && impl_->scene == impl_->empty_scene;
}
OwnedTextRollback OwnedTextTimeline::stage_rollback(UndoScope scope) const {
    if (impl_->busy || has_staged_update()) throw std::logic_error("owned text undo during mutation/clear");
    OwnedTextRollback result;
    result.data_ = std::make_unique<OwnedTextRollback::Data>();
    auto& undo = *result.data_;
    if (scope == UndoScope::contents) undo.state = impl_->copy();
    else {
        undo.selection_state = impl_->state.get();
        undo.selected = impl_->state->selected;
    }
    // Borrowed glyphs still go through the original synchronous admission.
    undo.scene = impl_->prepared_rollback_scene(undo.state ? *undo.state : *impl_->state);
    result.owner_ = impl_->owner;
    return result;
}
bool OwnedTextTimeline::rollback(OwnedTextRollback&& token) noexcept {
    if (impl_->busy || has_staged_update() || !token.data_ || token.owner_ != impl_->owner) return false;
    auto& undo = *token.data_;
    if (undo.state) {
        impl_->retained_resources.reset();
        impl_->state.swap(undo.state);
    }
    else {
        if (undo.selection_state != impl_->state.get()) return false;
        impl_->state->selected.swap(undo.selected);
    }
    impl_->revise_layout();
    impl_->scene.swap(undo.scene);
    token.data_.reset(); token.owner_.reset();
    return true;
}
void OwnedTextTimeline::prepare() {
    Guard guard(impl_->busy, has_staged_update());
    auto next = impl_->copy();
    impl_->selected(*next).prepared = true;
    impl_->publish(std::move(next));
}
void OwnedTextTimeline::prepare_observed_alpha() {
    Guard guard(impl_->busy, has_staged_update());
    if (std::fegetround() != FE_TONEAREST) throw std::invalid_argument("ordinary observed alpha requires nearest-even rounding");
    auto next = impl_->copy();
    auto& message = impl_->selected(*next);
    ready_message(message, true);
    impl_->publish(std::move(next));
}
TextAssignResult OwnedTextTimeline::assign_tweens(const std::vector<TextAlphaTween>& specs, bool preserve_cursor) {
    Guard guard(impl_->busy, has_staged_update());
    if (specs.size() > 8) throw std::length_error("owned text configuration budget exceeded");
    for (const auto& spec : specs) check_spec(spec);
    std::set<TextTweenProperty> requested_properties;
    for (const auto& spec : specs)
        if (!spec.observed_float_alpha && !requested_properties.insert(spec.property).second)
            throw std::invalid_argument("overlapping text specifications for the same property are unsupported");
    const auto live_tweens = statistics(*impl_->state, impl_->limits).tweens;
    auto next = impl_->copy();
    auto& message = impl_->selected(*next);
    const auto first = preserve_cursor ? message.cursor : 0;
    TextAssignResult result{message.cursor, message.next, 0, 0, !message.prepared};
    if (std::any_of(specs.begin(), specs.end(), [](const auto& spec) { return spec.observed_float_alpha; })
        || uses_observed_alpha(message))
        ready_message(message, true);
    const auto assigned = assign_page(*next, message, specs, first, impl_->limits, live_tweens);
    result.accepted_glyphs = assigned.accepted_glyphs; result.scheduled_tweens = assigned.scheduled_tweens;
    message.prepared = true;
    message.cursor = message.next;
    impl_->publish(std::move(next));
    return result;
}
TextAdvanceResult OwnedTextTimeline::advance(std::uint64_t now) {
    Guard guard(impl_->busy, has_staged_update());
    if (impl_->state->clock && now < *impl_->state->clock)
        throw std::invalid_argument("owned text clock decreased");
    const auto has_work = [](const auto& page) {
        if (!page.tweens.empty() || !page.delay_tables.empty()) return true;
        for (const auto& block : page.blocks)
            for (const auto& glyph : block.glyphs)
                if (glyph.square_pulse) return true;
        return false;
    };
    const auto active=[&](const auto& row) {
        const auto& message=row.second.read();
        return has_work(message) || (message.outgoing && has_work(*message.outgoing));
    };
    const bool named=std::any_of(impl_->state->messages().begin(),impl_->state->messages().end(),active);
    if (!named && std::none_of(impl_->state->retired.begin(),impl_->state->retired.end(),active)) {
        // Only the clock changes. Keep external image/owner validation and
        // the selected private Scene preparation ahead of its publication.
        (void)statistics(*impl_->state,impl_->limits,nullptr,true);
        auto scene=impl_->rechecked_scene(*impl_->state);
        impl_->revise_layout();
        impl_->state->clock=now;
        impl_->scene.swap(scene);
        return {};
    }
    auto next = impl_->copy();
    TextAdvanceResult result;
    const auto advance_page = [&](auto& page) {
        for (auto& block : page.blocks) for (auto& target : block.glyphs) {
            if (!target.square_pulse) continue;
            if (std::fegetround() != FE_TONEAREST || !now || now > UINT32_MAX - 500)
                throw std::invalid_argument("square emphasis clock requires positive uint32 without wrap");
            auto& pulse = *target.square_pulse;
            if (!pulse.start) pulse.start = now;
            const auto end = *pulse.start + 500;
            bool finished = false;
            if (now >= end) {
                if (!pulse.yoyo) { target.square_alpha = pulse.to; finished = true; }
                else {
                    if (pulse.yoyo > 0) --pulse.yoyo;
                    std::swap(pulse.from, pulse.to); pulse.reverse = !pulse.reverse;
                    pulse.start = now - end >= 500 ? now : end;
                }
            }
            if (!finished) {
                const auto elapsed = now > *pulse.start ? now - *pulse.start : 0;
                target.square_alpha = static_cast<float>(std::fma((pulse.to - pulse.from) / 500.0,
                    double(elapsed), pulse.from));
            }
            if (finished) target.square_pulse.reset();
            ++result.updated_glyphs;
        }
        advance_registered(page, now, result);
    };
    const auto advance_message = [&](MessageCell& cell) {
        const auto& previous = cell.read();
        if (!has_work(previous) && (!previous.outgoing || !has_work(*previous.outgoing))) return;
        auto& message = cell.edit();
        if (message.outgoing) advance_page(*message.outgoing);
        advance_page(message);
    };
    if (named) for (auto& pair : next->edit_messages()) advance_message(pair.second);
    for (auto& pair : next->retired) advance_message(pair.second);
    next->clock = now;
    impl_->publish(std::move(next));
    return result;
}
bool OwnedTextTimeline::was_tween_finished() const {
    // Finish releases ordinary query ownership while real manager work stays
    // registered. Otherwise a retained owned handle resolves even if finished.
    return ordinary_query_count(impl_->selected()) == 0;
}
bool OwnedTextTimeline::was_clear_tween_finished() const {
    if (impl_->busy) throw std::logic_error("owned text clear query during mutation is unsupported");
    const auto& message = impl_->selected();
    return !message.outgoing || message.outgoing->tweens.empty();
}
std::size_t OwnedTextTimeline::finish_tweens() { return impl_->finish(false); }
std::size_t OwnedTextTimeline::cancel_tweens(std::vector<TextRetiredPage>* retired) {
    return impl_->finish(true, retired);
}
std::size_t OwnedTextTimeline::finish_clear_tweens() {
    Guard guard(impl_->busy, has_staged_update());
    if (!impl_->selected().outgoing) return 0;
    auto next = impl_->copy();
    const auto count = finish_registered(*impl_->selected(*next).outgoing);
    impl_->publish(std::move(next));
    return count;
}
OwnedTextClear OwnedTextTimeline::stage_clear_selected(const std::vector<TextAlphaTween>& clear_specs,
        const TextClearPreparation& preparation) {
    Guard guard(impl_->busy, has_staged_update());
    const auto& current = impl_->selected();
    const bool nonempty = preparation.logical_current_nonempty.value_or(current.next != 0 || !current.blocks.empty());
    OwnedTextClear result;
    result.result_ = {current.cursor, nonempty ? current.next : 0,
                      nonempty ? current.blocks.size() : 0, nonempty ? current.tweens.size() : 0, !nonempty};
    auto data = std::make_shared<OwnedTextClear::Data>();
    data->message = impl_->state->selected;
    if (!result.result_.already_empty) {
        if (clear_specs.size() > 8) throw std::length_error("owned text out configuration budget exceeded");
        for (const auto& spec : clear_specs) {
            check_spec(spec);
            if (!spec.observed_float_alpha || spec.direction != TextAlphaDirection::to_offset)
                throw std::invalid_argument("ordinary text out requires observed properties and to-offset");
        }
        if (preparation.ready_policy != TextReadyPolicy::ordinary
            && preparation.ready_policy != TextReadyPolicy::ordinary_observed)
            throw std::invalid_argument("text clear preparation requires an ordinary Ready policy");
        data->state = impl_->copy();
        auto& message = impl_->selected(*data->state);
        (void)finish_ordinary(message);
        retire_current_work(*data->state, message, data->retired);
        message.tweens.clear(); message.delay_tables.clear();
        if (message.outgoing) (void)finish_registered(*message.outgoing);
        retire_outgoing_work(*data->state, message, data->retired);
        message.outgoing.reset();
        if (message.generation == UINT64_MAX) throw std::overflow_error("text page generation exhausted");
        const auto generation = message.generation;
        std::optional<OutgoingPage> outgoing;
        if (!clear_specs.empty()) {
            if (!message.prepared) {
                std::set<std::uint32_t> moved;
                for (const auto& position : preparation.ready_positions) {
                    if (!moved.insert(position.id).second) throw std::invalid_argument("duplicate text clear Ready target");
                    auto& target = glyph(message, position.id);
                    target.input.pen = position.pen;
                    target.input.layout = position.layout;
                    prepared_valid(target.input);
                }
                ready_message(message, preparation.ready_policy == TextReadyPolicy::ordinary_observed
                    || clear_specs.front().observed_float_alpha || uses_observed_alpha(message));
            }
            if (!preparation.actual_blocks.empty() || message.next == 0)
                prepare_actual_blocks(message, preparation.actual_blocks);
            OutgoingPage page{message.prepared, generation, std::move(message.blocks), {}, message.clip};
            page.actual_blocks = std::move(message.actual_blocks); page.actual_blocks_dirty = message.actual_blocks_dirty;
            (void)assign_page(*data->state, page, clear_specs, 0, impl_->limits, statistics(*data->state, impl_->limits).tweens);
            outgoing = std::move(page);
        }
        const auto owner = message.owner;
        message = Message{};
        message.owner = owner;
        message.generation = generation + 1;
        message.outgoing = std::move(outgoing);
        data->payload_bytes = statistics(*data->state, impl_->limits).payload_bytes;
        data->scene = impl_->prepared_scene(*data->state);
    } else data->payload_bytes = statistics(*impl_->state, impl_->limits).payload_bytes;
    result.owner_ = impl_->owner;
    result.data_ = std::move(data);
    impl_->pending_clear = result.data_;
    return result;
}
bool OwnedTextTimeline::has_staged_clear() const noexcept { return !impl_->pending_clear.expired(); }
bool OwnedTextTimeline::has_staged_update() const noexcept {
    return has_staged_clear() || !impl_->pending_ready.expired();
}
bool OwnedTextTimeline::can_commit_clear(const OwnedTextClear& clear) const noexcept {
    return !impl_->busy && clear.valid() && clear.owner_ == impl_->owner
        && impl_->pending_clear.lock() == clear.data_;
}
bool OwnedTextTimeline::commit_clear(OwnedTextClear&& clear) noexcept {
    if (!can_commit_clear(clear)) return false;
    if (!clear.result_.already_empty) {
        impl_->retained_resources.reset();
        impl_->revise_layout();
        impl_->state.swap(clear.data_->state);
        impl_->scene.swap(clear.data_->scene);
    }
    impl_->pending_clear.reset();
    clear.data_.reset();
    clear.owner_.reset();
    return true;
}
DrawList OwnedTextTimeline::draw_list(unsigned width, unsigned height, Color clear) const {
    if (!impl_->selected().prepared) throw std::logic_error("owned text selected message requires preparation");
    return impl_->draw_page(impl_->state->messages().at(impl_->state->selected), width, height, clear);
}
OwnedTextStats OwnedTextTimeline::stats() const { return statistics(*impl_->state, impl_->limits); }
bool OwnedTextTimeline::has_manager_activity() const noexcept {
    const auto page = [](const auto& value) {
        if (!value.tweens.empty()) return true;
        for (const auto& block : value.blocks) if (!block.glyphs.empty()) return true;
        return false;
    };
    const auto message = [&](const auto& value) { return page(value) || (value.outgoing && page(*value.outgoing)); };
    for (const auto& value : impl_->state->messages()) if (message(value.second.read())) return true;
    for (const auto& value : impl_->state->retired) if (message(value.second.read())) return true;
    return false;
}
std::optional<std::uint64_t> OwnedTextTimeline::manager_clock() const noexcept {
    return impl_->state->clock;
}
TextRetainedInventoryBound OwnedTextTimeline::retained_inventory_bound() const noexcept {
    return inventory_bound(*impl_->state);
}
TextRetainedInventory OwnedTextTimeline::retained_inventory() const {
    if (impl_->busy || has_staged_update())
        throw std::logic_error("retained inventory requires idle committed Text values");
    TextRetainedInventory result;
    result.counts = statistics(*impl_->state, impl_->limits, &result);
    return result;
}
SelectedTextLayout OwnedTextTimeline::selected_layout() const {
    // These queries retain the payload and externally held glyph checks of snapshot().
    (void)stats();
    const auto& message = impl_->selected();
    return {impl_->state->selected, message.owner, message.prepared, message.cursor, message.next,
            message.blocks.size(), ordinary_query_count(message)};
}
OwnedTextSnapshot OwnedTextTimeline::snapshot() const {
    OwnedTextSnapshot result{impl_->state->selected, impl_->state->clock, stats(), impl_->scene->size(), {}};
    for (const auto& pair : impl_->state->messages()) {
        const auto& source = pair.second.read();
        OwnedTextMessageSnapshot message{};
        message.id = pair.first; message.prepared = source.prepared;
        message.cursor = source.cursor; message.next_glyph_id = source.next;
        message.active_tweens = ordinary_query_count(source);
        message.owner_id = source.owner;
        message.blocks = block_snapshots(source.blocks);
        if (source.outgoing) message.outgoing = OwnedTextOutgoingSnapshot{source.outgoing->prepared,
            source.outgoing->generation, source.outgoing->tweens.size(), block_snapshots(source.outgoing->blocks)};
        result.messages.push_back(std::move(message));
    }
    return result;
}
OwnedTextCheckpoint OwnedTextTimeline::export_checkpoint(std::size_t maximum_payload) const {
    if (impl_->busy) throw std::logic_error("owned text checkpoint during mutation is unsupported");
    if (has_outgoing(*impl_->state)) throw std::logic_error("checkpoint with an outgoing text page is unsupported");
    if (stats().payload_bytes > maximum_payload) throw std::length_error("owned text checkpoint payload budget exceeded");
    OwnedTextCheckpoint result;
    result.owner_ = impl_->owner;
    result.data_ = std::make_shared<const OwnedTextCheckpoint::Data>(OwnedTextCheckpoint::Data{*impl_->state});
    return result;
}
void OwnedTextTimeline::restore_checkpoint(const OwnedTextCheckpoint& checkpoint, std::size_t maximum_payload) {
    Guard guard(impl_->busy, has_staged_update());
    if (!checkpoint.valid() || checkpoint.owner_ != impl_->owner)
        throw std::invalid_argument("owned text checkpoint belongs to another owner or is invalid");
    if (has_outgoing(*impl_->state) || has_outgoing(checkpoint.data_->state))
        throw std::logic_error("checkpoint restoration with an outgoing text page is unsupported");
    const auto restored = statistics(checkpoint.data_->state, impl_->limits);
    if (restored.payload_bytes > maximum_payload) throw std::length_error("owned text restore payload budget exceeded");
    auto next = std::make_unique<State>(checkpoint.data_->state);
    next->next_owner = std::max(next->next_owner, impl_->state->next_owner);
    next->next_tween = std::max(next->next_tween, impl_->state->next_tween);
    next->next_delay_table = std::max(next->next_delay_table, impl_->state->next_delay_table);
    impl_->publish(std::move(next));
}
PortableOwnedTextState OwnedTextTimeline::export_portable_state(
        PortableImageCapture& images, PortableTextCaptureBindings& captured) const {
    Guard guard(impl_->busy,has_staged_update());
    (void)statistics(*impl_->state,impl_->limits);
    PortableOwnedTextState result; result.selected = impl_->state->selected; result.clock = impl_->state->clock;
    result.next_tween = impl_->state->next_tween; result.next_delay_table = impl_->state->next_delay_table;
    result.delay_random_state = impl_->state->delay_random_state;
    const auto page = [&](const auto& source, auto& copy) {
        if (std::any_of(source.tweens.begin(), source.tweens.end(), [](const auto& work) { return !work.registration; }))
            throw std::logic_error("Text4 capture cannot invent registrations for imported legacy active work; complete its manager phase first");
        copy.prepared = source.prepared; copy.generation = source.generation; copy.clip = source.clip;
        copy.actual_blocks_dirty = source.actual_blocks_dirty;
        for (const auto& block : source.actual_blocks)
            copy.actual_blocks.push_back({block.layout, block.opacity, block.character});
        copy.delay_tables = source.delay_tables;
        for (const auto& block : source.blocks) {
            PortableTextBlock target; target.first_id = block.first; target.missing_font = block.missing_font;
            for (const auto& glyph : block.glyphs) {
                const auto& input = glyph.input; const auto& metrics = input.glyph;
                if (glyph.link_character != bool(input.emphasis_glyph || input.emphasis_solid))
                    throw std::logic_error("portable Text does not encode a Link character whose secondary owner was transferred");
                if (!input.advance_only && !input.missing_font)
                    portable_child(glyph.children.ordinary, font_glyph_node(metrics, {}, input.tint, input.sampling));
                if (input.emphasis_glyph)
                    portable_child(glyph.children.extra, font_glyph_node(*input.emphasis_glyph, {}, input.emphasis_tint, input.sampling));
                else if (input.emphasis_solid) {
                    SceneNode expected; expected.kind = SceneNodeKind::solid; expected.bounds = *input.emphasis_solid;
                    expected.properties.tint = input.emphasis_tint; expected.style.mode = LayerBlendMode::additive;
                    portable_child(glyph.children.extra, std::move(expected));
                }
                PortableTextGlyph item{glyph.id,metrics.image ? images.add(metrics.image) : 0,
                    metrics.bearing_x,metrics.bearing_y,metrics.advance,metrics.source,input.pen,input.tint,
                    input.sampling,input.opacity,glyph.opacity,input.advance_only,input.missing_font,glyph.observed_alpha};
                item.birth_character = input.birth_character; item.character = glyph.character; item.layout = input.layout;
                item.tween_ordinal = input.tween_ordinal; item.ruby_annotation = input.ruby_annotation;
                if (input.emphasis_glyph) {
                    const auto& e = *input.emphasis_glyph;
                    item.emphasis_glyph = PortableTextFontGlyph{images.add(e.image),e.bearing_x,e.bearing_y,e.advance,e.source};
                }
                item.emphasis_tint = input.emphasis_tint; item.emphasis_solid = input.emphasis_solid;
                item.emphasized = glyph.emphasized; item.square_alpha = glyph.square_alpha;
                if (glyph.square_pulse) {
                    const auto& p = *glyph.square_pulse;
                    item.square_pulse = PortableTextSquarePulse{p.from,p.to,p.start,p.yoyo,p.reverse};
                }
                target.glyphs.push_back(std::move(item));
            }
            copy.blocks.push_back(std::move(target));
        }
        for (const auto& t : source.tweens) {
            PortableTextTween tween{t.glyph,t.from,t.to,t.duration,t.delay,t.start,t.observed_alpha,t.property,t.finished};
            tween.target_kind = t.target_kind; tween.ease = t.ease; tween.yoyo = t.yoyo; tween.reverse = t.reverse;
            tween.registration = t.registration; tween.delay_rank = t.delay_rank; tween.reserved = t.reserved;
            tween.ordinary_query_owned = t.ordinary_query_owned;
            copy.tweens.push_back(std::move(tween));
        }
    };
    const auto message = [&](const Message& source, std::optional<std::string> id) {
        PortableTextMessage copy; copy.owner = result.messages.size() + 1; copy.name = std::move(id);
        copy.cursor = source.cursor; copy.next_glyph_id = source.next; page(source,copy);
        if (source.outgoing) { copy.outgoing.emplace(); page(*source.outgoing,*copy.outgoing); }
        captured.owners.emplace(source.owner,copy.owner); result.messages.push_back(std::move(copy));
    };
    for (const auto& source : impl_->state->messages()) message(source.second.read(),source.first);
    for (const auto& source : impl_->state->retired) message(source.second.read(),{});
    return result;
}
std::map<std::uint64_t, TextOwnerId> OwnedTextTimeline::import_portable_state(
        const PortableOwnedTextState& state, const PortableImageBindings& images, std::uint32_t archive_version) {
    Guard guard(impl_->busy,has_staged_update());
    if (has_outgoing(*impl_->state)) throw std::logic_error("portable restoration into an active outgoing owner is unsupported");
    (void)portable_owned_text_payload_bytes(state,images,impl_->limits,archive_version);
    auto next = std::make_unique<State>(); next->next_owner = impl_->state->next_owner;
    next->selected = state.selected; next->clock = state.clock;
    next->next_tween = state.next_tween; next->next_delay_table = state.next_delay_table;
    next->delay_random_state = state.delay_random_state;
    std::map<std::uint64_t,TextOwnerId> owners;
    const auto page = [&](const auto& source, auto& copy) {
        copy.prepared = source.prepared; copy.generation = source.generation; copy.clip = source.clip;
        copy.actual_blocks_dirty = source.actual_blocks_dirty || (archive_version < 4 && !source.blocks.empty());
        for (const auto& block : source.actual_blocks)
            copy.actual_blocks.push_back({block.layout, block.opacity, block.character});
        copy.delay_tables = source.delay_tables;
        for (const auto& block : source.blocks) {
            Block target{block.first_id,{},block.missing_font};
            for (const auto& item : block.glyphs) {
                PreparedTextGlyph input;
                input.glyph = {item.image ? images.at(item.image) : nullptr,item.bearing_x,item.bearing_y,item.advance,item.source};
                input.pen = item.pen; input.tint = item.tint; input.sampling = item.sampling; input.opacity = item.birth_opacity;
                input.advance_only = item.advance_only; input.missing_font = item.missing_font;
                input.birth_character = item.birth_character; input.layout = item.layout; input.tween_ordinal = item.tween_ordinal;
                input.ruby_annotation = item.ruby_annotation; input.emphasis_tint = item.emphasis_tint;
                input.emphasis_solid = item.emphasis_solid;
                if (item.emphasis_glyph) {
                    const auto& e = *item.emphasis_glyph;
                    input.emphasis_glyph = FontGlyph{images.at(e.image),e.bearing_x,e.bearing_y,e.advance,e.source};
                }
                prepared_valid(input);
                Glyph glyph{item.id,std::move(input),item.opacity,item.observed_alpha,item.character,item.emphasized,item.square_alpha,{}};
                if (item.square_pulse) {
                    const auto& p = *item.square_pulse;
                    glyph.square_pulse = SquareLinkPulse{p.from,p.to,p.start,p.yoyo,p.reverse};
                }
                glyph.children = make_glyph_children(glyph.input, impl_->properties);
                glyph.link_character = bool(glyph.input.emphasis_glyph || glyph.input.emphasis_solid);
                target.glyphs.push_back(std::move(glyph));
            }
            copy.blocks.push_back(std::move(target));
        }
        for (const auto& t : source.tweens) {
            Tween tween{t.glyph,t.from,t.to,t.duration,t.delay,t.start,t.observed_alpha,t.finished,t.property};
            tween.target_kind = t.target_kind; tween.ease = t.ease; tween.yoyo = t.yoyo; tween.reverse = t.reverse;
            tween.registration = t.registration; tween.delay_rank = t.delay_rank;
            tween.reserved = archive_version >= 4 ? t.reserved : !t.start;
            // Earlier archives never carried membership. Finished is not a
            // substitute for the missing query field, and reg0 remains reg0.
            tween.ordinary_query_owned = archive_version >= 5 ? t.ordinary_query_owned : true;
            copy.tweens.push_back(std::move(tween));
        }
    };
    for (const auto& source : state.messages) {
        Message copy; copy.owner = new_owner(*next); copy.cursor = source.cursor; copy.next = source.next_glyph_id;
        page(source,copy);
        if (source.outgoing) { copy.outgoing.emplace(); page(*source.outgoing,*copy.outgoing); }
        owners.emplace(source.owner,copy.owner);
        if (source.name) next->edit_messages().emplace(*source.name,std::move(copy));
        else next->retired.emplace(copy.owner,std::move(copy));
    }
    impl_->publish(std::move(next)); return owners;
}
} // namespace selenis
