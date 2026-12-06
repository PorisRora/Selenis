// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/portable_text.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <set>
#include <stdexcept>

namespace selenis {
namespace {
struct Charge {
    std::size_t bytes = 0, maximum;
    explicit Charge(std::size_t limit) : maximum(limit) {}
    void add(std::size_t value) {
        if (value > maximum - bytes) throw std::length_error("portable text aggregate budget exceeded");
        bytes += value;
    }
};
void name(std::string_view value, std::size_t maximum = 256) {
    if (value.size() > maximum || value.find('\0') != value.npos)
        throw std::invalid_argument("portable text name is outside its bounded contract");
}
void metric(double value, bool nonnegative = false) {
    if (!std::isfinite(value) || value < (nonnegative ? 0 : -1000000) || value > 1000000)
        throw std::invalid_argument("portable text metric is outside its finite bound");
}
void alpha(double value, bool observed) {
    if (!std::isfinite(value) || (observed ? !std::isfinite(static_cast<float>(value)) : (value < 0 || value > 1)))
        throw std::invalid_argument("portable text alpha is invalid");
}
void limits_valid(const OwnedTextLimits& l) {
    if (!l.max_messages || l.max_messages > FontState::maximum_messages || l.max_name_bytes > 256 || l.max_blocks > 1024
        || l.max_glyphs > 2048 || l.max_tweens > 2048 || l.max_atlases > 2048
        || l.max_image_bytes > 128 * 1024 * 1024 || l.max_payload_bytes > 144 * 1024 * 1024)
        throw std::invalid_argument("portable text limits exceed owner maximums");
}
struct ImageView { unsigned width, height; std::size_t pixel_bytes; };
ImageView image_view(const PortableImageBindings& images, PortableImageId id) {
    const auto& image = images.at(id);
    if (!image) throw std::invalid_argument("portable text has a null actual image binding");
    return {image->width,image->height,image->pixels.size()};
}
ImageView image_view(const PortableImages& catalog, PortableImageId id) {
    for (const auto& image : catalog.images) if (image.id == id)
        return {image.width,image.height,std::size_t(image.width) * image.height * 4};
    throw std::invalid_argument("portable text image ID is absent from the shared catalog");
}
void character_valid(const TextCharacterState& value) {
    for (double v : {value.left, value.top, value.scale_x, value.scale_y, value.rotate}) metric(v);
}
void binary32_metric(double value, bool nonnegative = false) {
    metric(value, nonnegative);
    if (value != double(static_cast<float>(value)))
        throw std::invalid_argument("portable actual Block metric is not widened binary32");
}
bool legacy_tween_fields(const PortableTextTween& tween) noexcept {
    return tween.target_kind == TextTweenTargetKind::glyph && tween.ease == TextTweenEase::none
        && !tween.yoyo && !tween.reverse && !tween.registration && !tween.delay_rank && tween.reserved;
}
void assignment_configuration_valid(const TextAlphaTween& spec) {
    metric(spec.delta);
    if (spec.property > TextTweenProperty::rotate || spec.direction > TextAlphaDirection::to_offset
        || static_cast<std::uint32_t>(spec.ease) > 31 || spec.yoyo < -1 || spec.duration > INT32_MAX
        || (!spec.duration && !spec.observed_float_alpha)
        || (!spec.observed_float_alpha && (spec.property != TextTweenProperty::alpha
            || spec.ease != TextTweenEase::none || spec.yoyo || spec.entire_block || spec.random_delay))
        || (spec.observed_float_alpha && spec.glyph_delay > INT32_MAX))
        throw std::invalid_argument("portable actual assignment configuration is invalid");
}
bool identity_layout(const Affine2D& value) noexcept {
    return value.a == 1 && value.b == 0 && value.c == 0 && value.d == 1 && value.tx == 0 && value.ty == 0;
}
template<class Images> void glyph_valid(const PortableTextGlyph& g, const Images& images, std::uint32_t version) {
    if (version < 3 && (!g.birth_character.is_identity() || !g.character.is_identity()
        || !identity_layout(g.layout) || g.tween_ordinal || g.ruby_annotation || g.emphasis_glyph
        || g.emphasis_solid || g.emphasized || g.square_alpha || g.square_pulse
        || g.emphasis_tint.r != 1 || g.emphasis_tint.g != 1 || g.emphasis_tint.b != 1 || g.emphasis_tint.a != 1))
        throw std::invalid_argument("legacy portable text cannot retain character/layout/ruby fields");
    character_valid(g.birth_character); character_valid(g.character); validate_affine(g.layout);
    if (g.tween_ordinal && (!std::isfinite(*g.tween_ordinal) || *g.tween_ordinal < 0 || *g.tween_ordinal > 2048))
        throw std::invalid_argument("portable text has an invalid actual delay ordinal");
    alpha(g.birth_opacity, false); alpha(g.opacity, g.observed_alpha);
    metric(g.pen.x); metric(g.pen.y); validate_color(g.tint); validate_sampling(g.sampling);
    validate_color(g.emphasis_tint); alpha(g.square_alpha,false);
    if (g.emphasis_solid) {
        const auto& r = *g.emphasis_solid; metric(r.x); metric(r.y); metric(r.width,true); metric(r.height,true);
        if (!r.width || !r.height || g.missing_font) throw std::invalid_argument("portable square emphasis lacks actual cell geometry");
    }
    if (g.square_pulse && !g.emphasis_solid) throw std::invalid_argument("portable square pulse lacks its owning square");
    if (g.emphasis_glyph) {
        const auto& e = *g.emphasis_glyph;
        if (g.advance_only || g.missing_font || g.emphasis_solid || !e.image
            || e.bearing_x != g.bearing_x || e.bearing_y != g.bearing_y || e.advance != g.advance
            || e.source.width != g.source.width || e.source.height != g.source.height)
            throw std::invalid_argument("portable color emphasis differs from its actual glyph geometry");
        const auto image = image_view(images,e.image); const auto& crop = e.source;
        if (crop.x < 0 || crop.y < 0 || crop.width <= 0 || crop.height <= 0
            || std::uint64_t(crop.x) + unsigned(crop.width) > image.width
            || std::uint64_t(crop.y) + unsigned(crop.height) > image.height)
            throw std::invalid_argument("portable emphasis crop exceeds its actual atlas");
        if (image.pixel_bytes != std::uint64_t(image.width) * image.height * 4)
            throw std::invalid_argument("portable emphasis atlas has an invalid RGBA extent");
    }
    if (g.missing_font) {
        if (g.image || g.advance_only || g.advance || g.bearing_x || g.bearing_y
            || g.source.x || g.source.y || g.source.width || g.source.height)
            throw std::invalid_argument("portable missing-font glyph lost its exact zero metrics");
    } else if (g.advance_only) {
        if (g.image || !std::isfinite(g.advance) || g.advance <= 0 || g.advance > 1000000)
            throw std::invalid_argument("portable whitespace requires real positive advance without image");
        metric(g.bearing_x); metric(g.bearing_y);
    } else {
        if (!g.image) throw std::invalid_argument("portable drawable glyph lacks an atlas");
        const auto image = image_view(images,g.image); const auto& crop = g.source;
        // Same owning FontGlyph crop/metric/affine boundary, without loading a
        // resource just to validate its archive dimensions and expected bytes.
        if (!image.width || !image.height || crop.x < 0 || crop.y < 0 || crop.width <= 0 || crop.height <= 0
            || std::uint64_t(crop.x) + unsigned(crop.width) > image.width
            || std::uint64_t(crop.y) + unsigned(crop.height) > image.height)
            throw std::invalid_argument("portable drawable glyph requires an in-bounds atlas crop");
        const auto pixels = std::uint64_t(image.width) * image.height;
        if (pixels > std::numeric_limits<std::size_t>::max() / 4 || image.pixel_bytes != pixels * 4)
            throw std::invalid_argument("portable text atlas RGBA extent is invalid");
        metric(g.bearing_x); metric(g.bearing_y); metric(g.advance);
        Affine2D transform; transform.tx = g.pen.x + g.bearing_x; transform.ty = g.pen.y + g.bearing_y;
        validate_affine(transform);
    }
}
std::size_t page_bytes(const PortableContinuousTextPage& page, std::uint32_t glyphs,
                       const FontStyle& font, const TextPageGeometry& geometry, bool continuous,
                       std::uint32_t version) {
    if (page.lines.empty() || page.lines.size() > 1024)
        throw std::invalid_argument("portable continuous text lacks a bounded current line");
    Charge charge(16 * 1024 * 1024); charge.add(16);
    std::set<std::uint32_t> plain_ids;
    for (const auto& line : page.lines) {
        metric(line.width, true); metric(line.height, true); charge.add(24);
        if (line.cells.size() > 2048) throw std::length_error("portable text line cell budget exceeded");
        for (const auto& cell : line.cells) {
            metric(cell.x); metric(cell.height, true); charge.add(24);
            if (cell.id >= glyphs || !plain_ids.insert(cell.id).second)
                throw std::invalid_argument("portable plain layout has a bad glyph reference");
        }
    }
    if (!page.observed) {
        if (continuous && plain_ids.size() != glyphs)
            throw std::invalid_argument("portable plain layout differs from its actual glyph owner");
        return charge.bytes;
    }
    const auto& observed = *page.observed;
    if (observed.lines.empty() || observed.lines.size() > 1024)
        throw std::invalid_argument("portable observed layout lacks its bounded current line");
    charge.add(64);
    const auto scalars = [&](const auto& values) {
        if (values.size() > 2048) throw std::length_error("portable observed configuration budget exceeded");
        charge.add(4 * values.size());
    };
    scalars(observed.indent_closers); scalars(observed.wordparts); scalars(observed.head); scalars(observed.foot);
    scalars(observed.indent_widths); scalars(observed.indent_pairs); charge.add(4 * observed.indent_pairs.size());
    if (observed.indent_widths.size() != observed.indent_closers.size())
        throw std::invalid_argument("portable indent stacks disagree");
    std::size_t blocks = 0, cells = 0;
    for (const auto& line : observed.lines) {
        if (version == 1 && line.ready_origin_known)
            throw std::invalid_argument("portable text v1 cannot retain a known Ready line origin");
        metric(line.ready_x); metric(line.ready_y);
        if (version < 3 && (line.vertical || line.ready_anchor_x || line.ready_anchor_y))
            throw std::invalid_argument("legacy portable text cannot retain vertical Line metadata");
        metric(line.ready_anchor_x); metric(line.ready_anchor_y);
        charge.add(36 + (version >= 3 ? 9 : 0)); // The actual Line origin carrier, including its known flag.
        if (line.blocks.size() > 2048 - blocks) throw std::length_error("portable observed block budget exceeded");
        blocks += line.blocks.size();
        for (const auto& block : line.blocks) {
            charge.add(48 + (version >= 3 ? 4 : 0));
            if (version < 3 && (!block.ruby_cells.empty() || block.ruby_y))
                throw std::invalid_argument("legacy portable text cannot retain ruby block metadata");
            metric(block.ruby_y);
            for (const auto* list : {&block.cells,&block.ruby_cells}) {
                if (list->size() > 2048 - cells) throw std::length_error("portable observed cell budget exceeded");
                cells += list->size(); charge.add(12 * list->size());
            }
        }
    }
    if (cells != glyphs) throw std::invalid_argument("portable observed layout differs from its actual glyph owner");
    // Reuse the established pure layout validator on a private value. Ready's
    // derived positions are discarded; the archived Ready flag/value stays exact.
    auto checked = observed; (void)ready_observed_text(checked, font, geometry);
    return charge.bytes;
}
}
namespace {
void assignment_tables_valid(const std::vector<TextTweenDelayTables>& tables,
        const std::vector<PortableTextTween>& actual_tweens,
        const std::vector<const PortableTextGlyph*>& targets,
        const std::map<std::uint32_t,const PortableTextActualBlock*>& block_targets,
        std::uint32_t glyph_count, std::uint64_t next_delay_table,
        std::set<std::uint64_t>& table_ids, Charge& charge) {
    if (tables.size() > actual_tweens.size())
        throw std::invalid_argument("portable assignment table lacks owning registered work");
    std::set<std::uint64_t> linked;
    std::uint64_t previous_table = 0;
    for (const auto& table : tables) {
        if (!table.id || table.id <= previous_table || table.id >= next_delay_table || !table_ids.insert(table.id).second
            || table.configuration_index >= 8 || table.cursor > glyph_count || table.registrations.empty())
            throw std::invalid_argument("portable assignment table identity/cursor is invalid");
        previous_table = table.id;
        assignment_configuration_valid(table.configuration);
        if (table.main_targets.size() != table.main_ranks.size()
            || table.ruby_targets.size() != table.ruby_ranks.size()
            || table.block_targets.size() != table.block_ranks.size()
            || table.main_targets.size() > 2048 || table.ruby_targets.size() > 2048
            || table.block_targets.size() > 1024 || table.selected_blocks.size() > 1024
            || table.registrations.size() > actual_tweens.size())
            throw std::invalid_argument("portable assignment table cardinalities are invalid");
        std::set<std::uint32_t> table_characters, table_blocks, selected_blocks;
        for (std::size_t i = 0; i < table.main_targets.size(); ++i) {
            const auto id = table.main_targets[i];
            if (id >= glyph_count || targets[id]->ruby_annotation || !table_characters.insert(id).second
                || table.main_ranks[i] > 2048)
                throw std::invalid_argument("portable main delay table target/rank is invalid");
        }
        for (std::size_t i = 0; i < table.ruby_targets.size(); ++i) {
            const auto id = table.ruby_targets[i]; const auto rank = table.ruby_ranks[i];
            if (id >= glyph_count || !targets[id]->ruby_annotation || !table_characters.insert(id).second
                || !std::isfinite(rank) || rank < 0 || rank > 2048)
                throw std::invalid_argument("portable Ruby delay table target/rank is invalid");
        }
        for (std::size_t i = 0; i < table.block_targets.size(); ++i)
            if (!block_targets.count(table.block_targets[i]) || !table_blocks.insert(table.block_targets[i]).second
                || table.block_ranks[i] > 2048)
                throw std::invalid_argument("portable Block delay table target/rank is invalid");
        for (const auto id : table.selected_blocks)
            if (!table_blocks.count(id) || !selected_blocks.insert(id).second)
                throw std::invalid_argument("portable selected Block delay table target is invalid");
        std::size_t previous = 0; bool first = true;
        for (const auto registration : table.registrations) {
            const auto work = std::find_if(actual_tweens.begin(),actual_tweens.end(),
                [&](const auto& tween) { return tween.registration == registration; });
            if (work == actual_tweens.end() || !linked.insert(registration).second)
                throw std::invalid_argument("portable assignment registration has an absent/shared page owner");
            const auto index = std::size_t(work - actual_tweens.begin());
            if (!first && index <= previous)
                throw std::invalid_argument("portable assignment registration order differs from the actual manager");
            first = false; previous = index;
            const auto& spec = table.configuration;
            if (work->property != spec.property || work->duration != spec.duration
                || work->observed_alpha != spec.observed_float_alpha || work->ease != spec.ease
                || (work->target_kind == TextTweenTargetKind::block) != spec.entire_block
                || (spec.yoyo == -1 ? work->yoyo != -1 : work->yoyo < 0 || work->yoyo > spec.yoyo
                    || work->reverse != bool((spec.yoyo - work->yoyo) & 1)))
                throw std::invalid_argument("portable assignment configuration differs from its registered work");
            float rank = 0; bool ruby = false;
            if (spec.entire_block) {
                const auto target = std::find(table.selected_blocks.begin(),table.selected_blocks.end(),work->glyph);
                if (target == table.selected_blocks.end()) throw std::invalid_argument("portable Block work is not selected by its table");
                const auto ordinal = std::size_t(target - table.selected_blocks.begin());
                if (ordinal >= table.block_ranks.size()) throw std::invalid_argument("portable Block delay prefix is absent");
                rank = float(table.block_ranks[ordinal]);
            } else {
                const auto target = std::find(table.main_targets.begin(),table.main_targets.end(),work->glyph);
                if (target != table.main_targets.end()) rank = float(table.main_ranks[std::size_t(target - table.main_targets.begin())]);
                else {
                    const auto annotation = std::find(table.ruby_targets.begin(),table.ruby_targets.end(),work->glyph);
                    if (annotation == table.ruby_targets.end()) throw std::invalid_argument("portable glyph work is absent from its owning delay tables");
                    ruby = true; rank = table.ruby_ranks[std::size_t(annotation - table.ruby_targets.begin())];
                }
            }
            const auto resolved = spec.observed_float_alpha && ruby
                ? double(float(rank * float(spec.glyph_delay))) : double(rank) * spec.glyph_delay;
            if (rank != work->delay_rank || !std::isfinite(resolved) || resolved < 0 || resolved > UINT32_MAX
                || std::uint32_t(resolved) != work->delay)
                throw std::invalid_argument("portable resolved delay differs from its actual selected table");
        }
        charge.add(96 + 8 * table.main_targets.size() + 8 * table.ruby_targets.size()
            + 8 * table.block_targets.size() + 4 * table.selected_blocks.size() + 8 * table.registrations.size());
    }
    if (linked.size() != actual_tweens.size())
        throw std::invalid_argument("portable registered work lacks its owning assignment table");
}
template<class Images> std::size_t owned_text_bytes(const PortableOwnedTextState& state,
        const Images& images, OwnedTextLimits limits, std::uint32_t version = PortableTextState::current_version) {
    limits_valid(limits); name(state.selected, limits.max_name_bytes);
    if (state.messages.empty() || state.messages.size() > limits.max_messages)
        throw std::invalid_argument("portable text lacks bounded message owners");
    if (version < 1 || version > PortableTextState::current_version)
        throw std::invalid_argument("unsupported portable owned text version");
    if (version < 4 && (state.next_tween != 1 || state.next_delay_table != 1
        || state.delay_random_state != UINT64_C(0x6a09e667f3bcc909)))
        throw std::invalid_argument("legacy portable text cannot retain registration or random state");
    if (version >= 4 && (!state.next_tween || !state.next_delay_table))
        throw std::invalid_argument("portable text registry/random high-water state is invalid");
    Charge charge(limits.max_payload_bytes); charge.add(16 + state.selected.size() + (version >= 4 ? 24 : 0));
    std::set<std::string> names; std::set<PortableImageId> atlases;
    std::set<std::uint64_t> registrations;
    std::set<std::uint64_t> table_ids;
    std::size_t blocks = 0, glyphs = 0, tweens = 0, pixel_bytes = 0;
    std::size_t receiver_count = 0;
    const auto atlas = [&](PortableImageId id) {
        if (!id || !atlases.insert(id).second) return;
        const auto image = image_view(images,id);
        if (atlases.size() > limits.max_atlases || image.pixel_bytes > limits.max_image_bytes - pixel_bytes)
            throw std::length_error("portable text atlas/pixel budget exceeded");
        pixel_bytes += image.pixel_bytes; charge.add(image.pixel_bytes);
    };
    const auto page = [&](const auto& actual_blocks, const auto& actual_tweens, const auto& clip,
                          const std::vector<PortableTextActualBlock>& receivers, bool receivers_dirty,
                          const std::vector<TextTweenDelayTables>& tables, bool outgoing) {
        if (clip && (clip->width < 0 || clip->height < 0))
            throw std::invalid_argument("portable text clip has negative extent");
        if (actual_blocks.size() > limits.max_blocks - blocks || actual_tweens.size() > limits.max_tweens - tweens)
            throw std::length_error("portable text block/tween count budget exceeded");
        blocks += actual_blocks.size(); tweens += actual_tweens.size();
        std::uint32_t next = 0; std::vector<const PortableTextGlyph*> targets;
        for (const auto& block : actual_blocks) {
            if (block.first_id != next || (block.glyphs.empty() && !block.missing_font))
                throw std::invalid_argument("portable text block boundary/empty producer is invalid");
            if (block.missing_font && (block.missing_font->width != 0 || !std::isfinite(block.missing_font->height)
                || block.missing_font->height <= 0 || block.missing_font->height > 1000000))
                throw std::invalid_argument("portable missing-font block metrics are invalid");
            charge.add(32);
            if (block.glyphs.size() > limits.max_glyphs - glyphs)
                throw std::length_error("portable text glyph count budget exceeded");
            glyphs += block.glyphs.size();
            for (const auto& g : block.glyphs) {
                if (g.id != next++ || (block.missing_font && !g.missing_font))
                    throw std::invalid_argument("portable text logical ID/missing block is inconsistent");
                glyph_valid(g, images, version); targets.push_back(&g); charge.add(128);
                if (version >= 3) {
                    charge.add(174 + (g.tween_ordinal ? 4 : 0) + (g.emphasis_glyph ? 48 : 0)
                        + (g.emphasis_solid ? 32 : 0) + (g.square_pulse ? 22 + (g.square_pulse->start ? 8 : 0) : 0));
                    if (g.square_pulse) {
                        const auto& pulse = *g.square_pulse; alpha(pulse.from,false); alpha(pulse.to,false);
                        if (pulse.yoyo < -1 || (pulse.start && (!state.clock || !*pulse.start
                            || *pulse.start > *state.clock || *pulse.start > UINT32_MAX - 500)))
                            throw std::invalid_argument("portable square pulse has an invalid cycle/clock anchor");
                    }
                }
                atlas(g.image); if (g.emphasis_glyph) atlas(g.emphasis_glyph->image);
            }
        }
        if (version < 4 && (!receivers.empty() || receivers_dirty || !tables.empty()))
            throw std::invalid_argument("legacy portable text cannot erase actual Block receivers");
        if (receivers.size() > limits.max_blocks - receiver_count)
            throw std::length_error("portable actual Block count budget exceeded");
        receiver_count += receivers.size();
        std::map<std::uint32_t, const PortableTextActualBlock*> block_targets;
        std::set<std::uint32_t> members;
        for (const auto& receiver : receivers) {
            const auto& layout = receiver.layout;
            if (layout.id >= 1024 || !block_targets.emplace(layout.id,&receiver).second
                || layout.characters.size() > 2048)
                throw std::invalid_argument("portable actual Block identities exceed bounds");
            for (double value : {layout.origin.x,layout.origin.y,layout.absolute_origin.x,layout.absolute_origin.y})
                binary32_metric(value);
            binary32_metric(layout.width,true); binary32_metric(layout.height,true);
            alpha(receiver.opacity,true);
            if (receiver.opacity != double(static_cast<float>(receiver.opacity)))
                throw std::invalid_argument("portable actual Block opacity is not widened binary32");
            character_valid(receiver.character);
            for (double value : {receiver.character.left,receiver.character.top,receiver.character.scale_x,
                                 receiver.character.scale_y,receiver.character.rotate}) binary32_metric(value);
            for (const auto id : layout.characters)
                if (id >= next || !members.insert(id).second)
                    throw std::invalid_argument("portable actual Block has absent/duplicate character members");
            charge.add(104 + 4 * layout.characters.size());
        }
        if (!receivers_dirty && !receivers.empty() && members.size() != next)
            throw std::invalid_argument("portable actual Block catalogue omits current characters");
        std::set<std::pair<std::uint32_t, TextTweenProperty>> animated;
        for (const auto& tween : actual_tweens) {
            if (!tween.ordinary_query_owned) {
                if (version < 5)
                    throw std::invalid_argument("legacy portable text cannot erase ordinary query membership");
                if (outgoing || !tween.observed_alpha || !tween.finished)
                    throw std::invalid_argument("released ordinary query requires finished observed normal work");
            }
            if (tween.property > TextTweenProperty::rotate || (version < 3 && (tween.property != TextTweenProperty::alpha || tween.finished))
                || (tween.property != TextTweenProperty::alpha && !tween.observed_alpha))
                throw std::invalid_argument("portable text tween property/phase is not supported by this version");
            if (version < 4 && !legacy_tween_fields(tween))
                throw std::invalid_argument("legacy portable text cannot erase GeneralEase registration fields");
            if (version >= 4 && (tween.target_kind > TextTweenTargetKind::block
                || static_cast<std::uint32_t>(tween.ease) > 31 || tween.yoyo < -1
                || !tween.registration || tween.registration >= state.next_tween
                || !registrations.insert(tween.registration).second
                || !std::isfinite(tween.delay_rank) || tween.delay_rank < 0 || tween.delay_rank > 2048
                || tween.reserved != !bool(tween.start)))
                throw std::invalid_argument("portable text registration/easing/phase is invalid");
            if (tween.property == TextTweenProperty::alpha) { alpha(tween.from,tween.observed_alpha); alpha(tween.to,tween.observed_alpha); }
            else { metric(tween.from); metric(tween.to); }
            const bool block_target = tween.target_kind == TextTweenTargetKind::block;
            if (block_target && (!block_targets.count(tween.glyph) || !tween.observed_alpha))
                throw std::invalid_argument("portable text tween references an absent actual Block receiver");
            if ((!block_target && (tween.glyph >= next || targets[tween.glyph]->missing_font
                || (tween.observed_alpha && targets[tween.glyph]->advance_only)
                || (tween.property == TextTweenProperty::alpha && targets[tween.glyph]->observed_alpha != tween.observed_alpha)))
                || (version < 4 && (!animated.emplace(tween.glyph,tween.property).second || tween.duration > INT32_MAX))
                || (!tween.duration && !tween.observed_alpha)
                || (version < 4 && tween.observed_alpha && tween.delay > INT32_MAX))
                throw std::invalid_argument("portable text handle/target is invalid");
            if (tween.start) {
                if (!state.clock || tween.duration > UINT64_MAX - *tween.start
                    || (tween.observed_alpha && (!*tween.start || *tween.start + tween.duration > UINT32_MAX)))
                    throw std::invalid_argument("portable text tween anchor is invalid");
                if (!tween.finished && (version < 4 || !tween.yoyo) && *state.clock >= *tween.start + tween.duration
                    && (!tween.observed_alpha || *state.clock > *tween.start))
                    throw std::invalid_argument("portable text retains an already retired handle");
            }
            charge.add(48 + (version >= 3 ? 2 : 0) + (version >= 4 ? 23 : 0) + (version >= 5 ? 1 : 0));
        }
        if (version >= 4) {
            charge.add(1);
            assignment_tables_valid(tables,actual_tweens,targets,block_targets,next,
                                    state.next_delay_table,table_ids,charge);
        }
        return next;
    };
    for (std::size_t i = 0; i < state.messages.size(); ++i) {
        const auto& message = state.messages[i];
        if (message.owner != i + 1 || message.cursor > message.next_glyph_id)
            throw std::invalid_argument("portable text owner ID/cursor is invalid");
        if (message.name) {
            name(*message.name,limits.max_name_bytes);
            if (!names.insert(*message.name).second) throw std::invalid_argument("duplicate portable message name");
        } else if (version < 3 && !message.tweens.empty())
            throw std::invalid_argument("legacy retained text cannot carry active handles");
        if (version < 3 && (message.generation || message.outgoing))
            throw std::invalid_argument("legacy portable text cannot retain page generations or outgoing state");
        charge.add(48 + (message.name ? message.name->size() : 0) + (version >= 3 ? 9 : 0));
        if (page(message.blocks,message.tweens,message.clip,message.actual_blocks,
                 message.actual_blocks_dirty,message.delay_tables,false) != message.next_glyph_id)
            throw std::invalid_argument("portable text end ID differs from its blocks");
        if (message.outgoing) {
            const auto& outgoing = *message.outgoing;
            if (message.generation == 0 || outgoing.generation + 1 != message.generation)
                throw std::invalid_argument("portable outgoing page lost its actual generation relationship");
            charge.add(16); (void)page(outgoing.blocks,outgoing.tweens,outgoing.clip,outgoing.actual_blocks,
                                       outgoing.actual_blocks_dirty,outgoing.delay_tables,true);
        }
    }
    if (!names.count(state.selected) || !names.count(""))
        throw std::invalid_argument("portable selected/default message owner is missing");
    return charge.bytes;
}
template<class Images> std::size_t text_bytes(const PortableTextState& state,
        const Images& images, TextLayersLimits limits) {
    if ((state.version < 1 || state.version > PortableTextState::current_version)
        || !limits.max_stack || limits.max_stack > 256
        || !limits.max_stack_bytes || limits.max_stack_bytes > 64 * 1024
        || state.layout_mode > PortableTextLayoutMode::selector)
        throw std::invalid_argument("unsupported portable text version/configuration");
    if (state.fonts.version != (state.version >= 3 ? 2u : 1u))
        throw std::invalid_argument("portable text/font versions do not describe the same style scope");
    if (state.version < 3 && !state.outgoing_layouts.empty())
        throw std::invalid_argument("legacy portable text cannot retain outgoing layout owners");
    Charge charge(288 * 1024 * 1024);
    charge.add(owned_text_bytes(state.text, images, limits.owned, state.version));
    charge.add(portable_font_state_bytes(state.fonts)); charge.add(portable_font_archive_bytes(state.font_archive));
    metric(state.geometry.width, true); metric(state.geometry.height, true);
    metric(state.geometry.line_spacing); metric(state.geometry.origin.x); metric(state.geometry.origin.y);
    if (!state.geometry.width || !state.geometry.height) throw std::invalid_argument("portable page geometry must be positive");
    charge.add(64);
    std::map<std::string, const PortableTextMessage*, std::less<>> named;
    std::map<PortableTextOwnerId, const PortableTextMessage*> retired;
    for (const auto& message : state.text.messages)
        if (message.name) named.emplace(*message.name, &message); else retired.emplace(message.owner, &message);
    if (named.size() != state.pages.size() || named.size() != state.fonts.messages.size()
        || named.size() != state.layered.size() || retired.size() != state.retained_layouts.size())
        throw std::invalid_argument("portable message/layout/font/root domains disagree");
    if (state.stack.size() > limits.max_stack) throw std::length_error("portable selection stack budget exceeded");
    std::size_t stack_bytes = 0;
    for (const auto& id : state.stack) {
        if (!named.count(id) || id.size() > limits.max_stack_bytes - stack_bytes)
            throw std::invalid_argument("portable selection stack refers to missing message or exceeds its budget");
        stack_bytes += id.size(); charge.add(4 + id.size());
    }
    const bool continuous = state.layout_mode == PortableTextLayoutMode::resolver || state.layout_mode == PortableTextLayoutMode::selector;
    // Layout generations count accepted layout mutations; message generations
    // count Clear epochs. Preserve both counters without comparing them.
    const auto receiver_admission = [&](const PortableContinuousTextPage& layout, const auto& message) {
        if (state.version >= 4 && layout.observed && message.next_glyph_id
            && !message.actual_blocks_dirty && message.actual_blocks.empty())
            throw std::invalid_argument("clean observed text lacks its actual Ready Block catalogue");
    };
    for (const auto& item : named) {
        const auto fonts = state.fonts.messages.find(item.first);
        const auto page = state.pages.find(item.first);
        if (fonts == state.fonts.messages.end() || page == state.pages.end() || !state.layered.count(item.first))
            throw std::invalid_argument("portable message lacks its font/page/layered state");
        charge.add(8 + item.first.size());
        charge.add(page_bytes(page->second, item.second->next_glyph_id, fonts->second.active.back(),
                              state.geometry, continuous, state.version));
        receiver_admission(page->second,*item.second);
    }
    for (const auto& item : state.retained_layouts) {
        const auto message = retired.find(item.first);
        if (message == retired.end()) throw std::invalid_argument("portable retained layout references a missing owner");
        validate_portable_font_style(item.second.font,state.fonts.version);
        charge.add(128 + item.second.font.face.size() + item.second.font.ruby_face.size() + (state.version >= 3 ? 17 : 0));
        charge.add(page_bytes(item.second.page, message->second->next_glyph_id, item.second.font,
                              state.geometry, continuous, state.version));
        receiver_admission(item.second.page,*message->second);
    }
    std::size_t outgoing_count = 0;
    for (const auto& message : state.text.messages) if (message.outgoing) {
        ++outgoing_count;
        const auto layout = state.outgoing_layouts.find(message.owner);
        if (layout == state.outgoing_layouts.end())
            throw std::invalid_argument("portable outgoing page lacks its owning layout");
        validate_portable_font_style(layout->second.font,state.fonts.version);
        std::uint32_t count = 0;
        for (const auto& block : message.outgoing->blocks) count += static_cast<std::uint32_t>(block.glyphs.size());
        charge.add(128 + layout->second.font.face.size() + layout->second.font.ruby_face.size() + 17);
        charge.add(page_bytes(layout->second.page,count,layout->second.font,state.geometry,continuous,state.version));
        if (state.version >= 4 && layout->second.page.observed && count
            && !message.outgoing->actual_blocks_dirty && message.outgoing->actual_blocks.empty())
            throw std::invalid_argument("clean outgoing observed text lacks its actual Ready Block catalogue");
    }
    if (outgoing_count != state.outgoing_layouts.size())
        throw std::invalid_argument("portable outgoing layout catalog has an absent owner");
    for (const auto& item : state.tween_configuration) {
        if (!named.count(item.first)) throw std::invalid_argument("portable tween configuration refers to missing message");
        charge.add(16 + item.first.size());
        for (std::size_t kind = 0; kind < 4; ++kind) {
            const auto& table = item.second[kind];
            if (table.size() > 8) throw std::length_error("portable scetween table budget exceeded");
            for (const auto& spec : table) {
                if (spec.property > TextTweenProperty::rotate || !spec.observed_float_alpha
                    || (state.version < 3 && (spec.property != TextTweenProperty::alpha || (spec.delta != 0 && spec.delta != -1)))
                    || spec.duration > INT32_MAX
                    || spec.glyph_delay > INT32_MAX || spec.direction != ((kind == 1 || kind == 3)
                        ? TextAlphaDirection::to_offset : TextAlphaDirection::from_offset))
                    throw std::invalid_argument("portable scetween configuration is unsupported");
                if (static_cast<std::uint32_t>(spec.ease) > 31 || spec.yoyo < -1
                    || (state.version < 4 && (spec.ease != TextTweenEase::none || spec.yoyo
                        || spec.entire_block || spec.random_delay)))
                    throw std::invalid_argument("portable scetween GeneralEase configuration is unsupported");
                metric(spec.delta); charge.add(24 + (state.version >= 3 ? 1 : 0) + (state.version >= 4 ? 10 : 0));
            }
        }
    }
    if (state.version < 6 && (!state.links.empty() || state.next_link != 1))
        throw std::invalid_argument("legacy portable Text cannot retain Link identities");
    if (!state.next_link || state.links.size() > limits.owned.max_messages)
        throw std::invalid_argument("portable Text Link catalogue/high water is invalid");
    Charge link_charge(2 * 1024 * 1024);
    std::set<TextLinkId> link_ids;
    for (const auto& entry : state.links) {
        const auto owner = std::find_if(state.text.messages.begin(), state.text.messages.end(),
            [&](const auto& value) { return value.owner == entry.first; });
        if (owner == state.text.messages.end() || entry.second.empty() || entry.second.size() > 256)
            throw std::invalid_argument("portable Link group has no actual Text owner or exceeds its bound");
        TextLinkId previous = 0;
        for (const auto& link : entry.second) {
            if (!link.id || link.id <= previous || link.id >= state.next_link || !link_ids.insert(link.id).second)
                throw std::invalid_argument("portable Link identity is duplicate, unordered or outside its high water");
            previous = link.id;
            if (link.event.name != "link" || link.event.loader_lua_complete || link.characters.size() > limits.owned.max_glyphs)
                throw std::invalid_argument("portable Link lacks its actual closed producer");
            const auto type = link.event.parameters.find("type");
            if (type != link.event.parameters.end() && type->second != "0" && type->second != "1")
                throw std::invalid_argument("portable Link type is unsupported");
            if (link.square != (type == link.event.parameters.end() || type->second == "0"))
                throw std::invalid_argument("portable Link kind disagrees with its producer");
            if (link.square && link.colors != std::array<std::uint32_t, 3>{})
                throw std::invalid_argument("square Link cannot retain color-link configuration");
            for (std::size_t i = 0; i < link.characters.size(); ++i)
                if (link.characters[i] >= owner->next_glyph_id || (i && link.characters[i] <= link.characters[i - 1]))
                    throw std::invalid_argument("portable Link has a stale or unordered CURRENT Character reference");
            link_charge.add(256 + validate_tag(link.event) + link.characters.size() * sizeof(std::uint32_t));
        }
    }
    charge.add(link_charge.bytes);
    if ((!state.backends.empty() || !state.font_archive.faces.empty()) && state.layout_mode != PortableTextLayoutMode::selector)
        throw std::invalid_argument("portable backend state requires its owning selector");
    if (state.layout_mode == PortableTextLayoutMode::selector && state.font_archive.backend_identity.empty())
        throw std::invalid_argument("portable selector requires its captured rasterizer configuration");
    std::set<std::uint32_t> used_fonts;
    for (const auto& item : state.backends) {
        if (!named.count(item.first)) throw std::invalid_argument("portable font backend refers to missing message");
        validate_portable_font_selection(item.second, state.font_archive);
        if (item.second.active_font) used_fonts.insert(item.second.active_font);
        charge.add(30 + item.first.size() + item.second.requested_face.size() + item.second.active_face.size());
    }
    if (used_fonts.size() != state.font_archive.faces.size())
        throw std::invalid_argument("portable font archive contains unreferenced faces");
    return charge.bytes;
}
} // namespace
std::size_t portable_owned_text_payload_bytes(const PortableOwnedTextState& state,
        const PortableImageBindings& images, OwnedTextLimits limits, std::uint32_t archive_version) {
    return owned_text_bytes(state,images,limits,archive_version);
}
std::size_t portable_text_payload_bytes(const PortableTextState& state,
        const PortableImageBindings& images, TextLayersLimits limits) {
    return text_bytes(state,images,limits);
}
std::size_t portable_owned_text_payload_bytes(const PortableOwnedTextState& state,
        const PortableImages& catalog, OwnedTextLimits limits, PortableImageLimits image_limits,
        std::uint32_t archive_version) {
    (void)portable_image_payload_bytes(catalog,image_limits);
    return owned_text_bytes(state,catalog,limits,archive_version);
}
std::size_t portable_text_payload_bytes(const PortableTextState& state,
        const PortableImages& catalog, TextLayersLimits limits, PortableImageLimits image_limits) {
    (void)portable_image_payload_bytes(catalog,image_limits);
    return text_bytes(state,catalog,limits);
}
} // namespace selenis
