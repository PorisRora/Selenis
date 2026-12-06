// SPDX-License-Identifier: GPL-3.0-or-later
#include "decimal_chars.hpp"
#include "selenis/command_policy.hpp"
#include "selenis/input_ui_commands.hpp"
#include "selenis/conditional_commands.hpp"
#include "selenis/layer_tree.hpp"
#include "selenis/sound_command.hpp"
#include "selenis/layer_hit.hpp"
#include "selenis/values.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace selenis {
namespace {
float margin(std::string_view text) {
    if (text.find('\0') != text.npos)
        throw std::invalid_argument("NUL backlog margin is outside the supported scope");
    for (const unsigned char byte : text) if (byte >= 0x80)
        throw std::invalid_argument("backlog margin locale parsing is unsupported");
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\n'
        || text.front() == '\r' || text.front() == '\f' || text.front() == '\v')) text.remove_prefix(1);
    if (!text.empty() && text.front() == '+') text.remove_prefix(1);
    double value = 0;
    const auto parsed = parse_decimal_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec == std::errc::invalid_argument) return 0;
    const float narrowed = static_cast<float>(value);
    if (parsed.ec != std::errc{} || !std::isfinite(narrowed) || std::abs(narrowed) > 1e6)
        throw std::invalid_argument("backlog margin requires bounded finite float");
    return narrowed;
}
FloatRect character_rectangle(const DrawQuad& quad) {
    const auto& b = quad.bounds;
    const auto& t = quad.transform;
    const std::array<Point, 4> corners{{{b.x,b.y},{b.x+b.width,b.y},
        {b.x,b.y+b.height},{b.x+b.width,b.y+b.height}}};
    double left = std::numeric_limits<double>::infinity(), top = left;
    double right = -left, bottom = -left;
    for (const auto p : corners) {
        const double x = t.a*p.x+t.c*p.y+t.tx, y = t.b*p.x+t.d*p.y+t.ty;
        left = std::min(left,x); top = std::min(top,y);
        right = std::max(right,x); bottom = std::max(bottom,y);
    }
    return {left,top,right-left,bottom-top};
}
}
BacklogMenuRequest parse_backlog_menu_request(const ScriptTag& tag) {
    validate_tag(tag);
    if (tag.name != "backlog") throw std::invalid_argument("backlog configuration requires backlog");
    BacklogMenuRequest result; result.store_configuration = tag;
    for (const auto& item : tag.parameters) {
        if (item.first == "allow" || item.first == "includefont" || item.first == "clear"
            || event_routing_field(tag,item.first)) continue;
        if (item.first == "messagelayer") {
            if (item.second.size() > 256 || item.second.find('\0') != item.second.npos)
                throw std::invalid_argument("backlog messagelayer exceeds the message-name domain");
            result.message_layer = item.second;
        } else if (item.first == "layer") {
            if (item.second.size() > 256 || item.second.find('\0') != item.second.npos)
                throw std::invalid_argument("backlog icon exceeds the layer-name domain");
            result.icon_layer = item.second;
        } else if (item.first == "hide") {
            result.hide_layers.emplace();
            engine_explode_append(tag.string_charset, item.second, ",", *result.hide_layers);
            for (const auto& name : *result.hide_layers)
                if (name.size() > 256) throw std::length_error("backlog hide layer name exceeds its bound");
            std::sort(result.hide_layers->begin(), result.hide_layers->end());
            result.hide_layers->erase(std::unique(result.hide_layers->begin(), result.hide_layers->end()), result.hide_layers->end());
        } else { if (!command_log_and_return) throw std::invalid_argument("unsupported backlog configuration field: " + item.first); }
        result.store_configuration.parameters.erase(item.first);
    }
    return result;
}
BacklogLayerRequest parse_backlog_layer_request(const ScriptTag& tag) {
    validate_tag(tag);
    if (tag.name != "backloglayer") throw std::invalid_argument("backlog layer requires backloglayer");
    BacklogLayerRequest result;
    for (const auto& item : tag.parameters) {
        const auto& key = item.first; const auto& value = item.second;
        if (key == "id") result.id = LayerPath::parse(value).name();
        // These three flags use empty-as-false in CommandBackloglayer. Ordinary
        // backlog configuration/writebacklog retain their separate contracts.
        else if (key == "write") result.write = value.empty() ? "0" : value;
        else if (key == "includefont") result.include_font = value.empty() ? "0" : value;
        else if (key == "bind") result.bind = !value.empty() && backlog_field_enabled(value);
        else if (key == "clear") result.clear = true; // Presence, gated by inactive display by the consumer.
        else if (key == "page") result.page = conditional_atoi(value);
        else if (key == "set_margin_top") result.margin_top = margin(value);
        else if (key == "set_margin_middle") result.margin_middle = margin(value);
        else if (key == "set_margin_bottom") result.margin_bottom = margin(value);
        else {
            std::optional<BacklogLayerQuery> query;
            if (key == "get_page_size") query = BacklogLayerQuery::page_size;
            else if (key == "get_display_page_min") query = BacklogLayerQuery::display_minimum;
            else if (key == "get_display_page_max") query = BacklogLayerQuery::display_maximum;
            else if (key == "get_scroll_max") query = BacklogLayerQuery::scroll_minimum;
            else if (key == "get_page_annotation") query = BacklogLayerQuery::page_annotation;
            else if (key == "get_page_offset") query = BacklogLayerQuery::page_offset;
            else if (!event_routing_field(tag,key))
                { if (!command_log_and_return) throw std::invalid_argument("unsupported backloglayer field: " + key); }
            if (query) { validate_variable_name(value); result.outputs.emplace(*query,value); }
        }
    }
    return result;
}
PreparedBacklogRecordedPage prepare_backlog_recorded_page(const BacklogPage& source,
        const FontStack& actual_selected_history_deque, bool include_font) {
    if (source.tags.size() > BacklogLimits{}.max_tags_per_page
        || (include_font && actual_selected_history_deque.size() > FontState::maximum_stack))
        throw std::length_error("backlog actual script/font input exceeds its bounded domain");
    PreparedBacklogRecordedPage result;
    result.page = source; // Existing Project start-font metadata stays separate.
    result.page.tags.clear(); result.page.tags.reserve(source.tags.size());
    result.page.native_fonts.emplace(); // One actual per-page baseline authority.
    std::size_t opens = 0, unmatched_closes = 0;
    for (const auto& tag : source.tags) {
        validate_tag(tag);
        if (!include_font && (tag.name == "font" || tag.name == "/font" || tag.name == "fontinit")) continue;
        result.page.tags.push_back(tag);
        if (include_font) {
            if (tag.name == "font") ++opens;
            else if (tag.name == "/font") {
                if (opens) --opens; else ++unmatched_closes;
            }
        }
    }
    if (include_font && !actual_selected_history_deque.empty()) {
        const auto count = std::min(actual_selected_history_deque.size(), unmatched_closes + 1);
        const auto begin = actual_selected_history_deque.end() - count;
        for (auto font = begin; font != actual_selected_history_deque.end(); ++font) validate_font_style(*font);
        result.page.native_fonts->assign(begin, actual_selected_history_deque.end());
    }
    result.baseline = BacklogFontBaselineScope::supplied_history_deque;
    return result;
}
void validate_backlog_actual_template(const BacklogActualTextTemplate& value) {
    if (!value.shadow || !value.message || !value.shadow->actual_timeline().contains_owner(value.message))
        throw std::invalid_argument("backlog template requires its actual true-cloned Text shadow");
    if (!value.commonprops || !value.commonprops->owns(value.current) || !value.commonprops->owns(value.pending)
        || value.shadow->actual_timeline().property_factory() != value.commonprops)
        throw std::invalid_argument("backlog template requires its actual selected property authority");
    // Native BackLog currentOnly is true. Alias identity remains the actual
    // producer's responsibility; scalar equality never creates a shared cell.
    if (!value.current_only)
        throw std::logic_error("backlog non-current-only receiver producer is outside this actual scope");
    if (!value.current.same_owner(value.pending))
        throw std::logic_error("backlog current-only receiver needs its actual shared property cell");
    if (value.font_baseline != BacklogFontBaselineScope::project_full_stack
        && value.font_baseline != BacklogFontBaselineScope::preserve_receiver_font
        && value.font_baseline != BacklogFontBaselineScope::supplied_history_deque)
        throw std::logic_error("backlog font deque baseline lacks its qualified actual producer");
}
namespace {
void qualify_actual_backlog_receiver(const BacklogActualTextTemplate& value,
        const std::shared_ptr<TextLayers>& receiver, TextOwnerId message,
        const std::function<bool()>& recheck) {
    if (!receiver || !message || !recheck || !recheck())
        throw std::logic_error("BackLog row lacks actual selected receiver qualification");
    validate_backlog_actual_template(value);
    if (receiver->actual_timeline().property_factory() != value.commonprops
        || receiver->actual_timeline().message_owner(receiver->actual_timeline().selected_message()) != message)
        throw std::logic_error("BackLog row is outside its actual property/Text authority");
}
}
BacklogRenderedPage produce_backlog_actual_row_into(const BacklogActualTextTemplate& value,
        std::shared_ptr<TextLayers> receiver, TextOwnerId message, BacklogActualRowOperation operation,
        const PreparedBacklogRecordedPage& page, const BacklogPageBuildRequest& request,
        const std::function<bool()>& recheck, const std::function<void()>& publish_selection_after_clear) {
    qualify_actual_backlog_receiver(value, receiver, message, recheck);
    if (operation != BacklogActualRowOperation::enter && operation != BacklogActualRowOperation::older
        && operation != BacklogActualRowOperation::newer)
        throw std::invalid_argument("unknown actual BackLog row operation");
    if (page.page.native_fonts ? page.baseline != BacklogFontBaselineScope::supplied_history_deque
        : (page.baseline != BacklogFontBaselineScope::preserve_receiver_font
            && page.baseline != BacklogFontBaselineScope::project_full_stack))
        throw std::logic_error("BackLog recorded page lacks its explicit font producer scope");
    if (operation != BacklogActualRowOperation::enter && !publish_selection_after_clear)
        throw std::logic_error("BackLog navigation needs real post-Clear selected-page publication");
    // Prepare these owning script/font copies before effectful Clear/index.
    // The native selected suffix is already captured; never select it again.
    auto replay_page = page.page;
    // The canonical native_fonts is used directly; Project metadata stays separate.
    const auto incoming = operation == BacklogActualRowOperation::newer
        ? BacklogTweenConfiguration::up_in : BacklogTweenConfiguration::down_in;
    if (operation != BacklogActualRowOperation::enter) {
        const auto outgoing = operation == BacklogActualRowOperation::older
            ? BacklogTweenConfiguration::down_out : BacklogTweenConfiguration::up_out;
        auto clear = receiver->stage_clear_selected(value.directional[std::size_t(outgoing)]);
        if (!recheck() || !receiver->can_commit_clear(clear) || !receiver->commit_clear(std::move(clear)))
            throw std::logic_error("BackLog Clear lost actual receiver qualification before publication");
        publish_selection_after_clear();
    }
    qualify_actual_backlog_receiver(value, receiver, message, recheck);
    auto row = replay_backlog_text_into(receiver, replay_page, request, {}, page.baseline);
    qualify_actual_backlog_receiver(value, receiver, message, recheck);
    receiver->assign_tweens(value.directional[std::size_t(incoming)], true);
    qualify_actual_backlog_receiver(value, receiver, message, recheck);
    return project_backlog_text_page(std::move(receiver), message, request, row.logical_height, row.voice_spans);
}
void clear_backlog_actual_leave(const BacklogActualTextTemplate& value,
        const std::shared_ptr<TextLayers>& receiver, TextOwnerId message,
        const std::function<bool()>& recheck) {
    qualify_actual_backlog_receiver(value, receiver, message, recheck);
    auto clear = receiver->stage_clear_selected(value.directional[std::size_t(BacklogTweenConfiguration::up_out)]);
    if (!recheck() || !receiver->can_commit_clear(clear) || !receiver->commit_clear(std::move(clear)))
        throw std::logic_error("BackLog Leave Clear lost its actual receiver before publication");
    // Caller releases only its display Text lease. Same actual Text owner,
    // existing manager/Scene and external leases own real OUT/work lifetime.
}
BacklogPageBuilder bind_backlog_actual_template(std::shared_ptr<const BacklogActualTextTemplate> value,
        BacklogActualPageProducer producer) {
    if (!value || !producer) throw std::invalid_argument("backlog actual builder needs its owning template and producer");
    validate_backlog_actual_template(*value);
    return [value = std::move(value), producer = std::move(producer)](
            const BacklogPage& source, const BacklogPageBuildRequest& request) {
        validate_backlog_actual_template(*value);
        auto row = producer(*value, source, request);
        if (!row.owner || !row.message || row.owner->actual_timeline().property_factory() != value->commonprops
            || row.owner->actual_timeline().owner_page_generation(row.message)
            != std::optional<std::uint64_t>(row.page_generation))
            throw std::logic_error("backlog actual producer returned an unqualified row epoch");
        // The actual producer's completed prefix survives any later projection
        // or admission throw. This binder does not promise external-effect Undo.
        return project_backlog_text_page(row.owner, row.message, request, row.logical_height, row.voice_spans);
    };
}
std::shared_ptr<BacklogView> prepare_backlog_actual_view(const BacklogViewSnapshot& state,
        BacklogActualPageProducer producer, BacklogViewAdmission admit, BacklogViewLimits limits) {
    if (!state.actual_template) throw std::logic_error("advanced backlog import lacks its real reconstructed template shadow");
    return BacklogView::prepare_snapshot(bind_backlog_actual_template(state.actual_template, std::move(producer)),
        state, std::move(admit), limits);
}
BacklogRenderedPage build_backlog_text_page(const BacklogPage& source,
    const BacklogPageBuildRequest& request, const BacklogTextTemplate& text_template) {
    auto receiver = std::make_shared<TextLayers>(text_template.layout, TextLayersLimits{}, text_template.font,
        text_template.geometry, text_template.select_font, text_template.properties, text_template.fresh_font);
    auto result = replay_backlog_text_into(receiver, source, request, text_template.fonts,
        BacklogFontBaselineScope::project_full_stack);
    // Existing ordinary static builder policy. The passed-receiver replay below
    // preserves real OUT/work for the actual directional caller instead.
    receiver->finish_tweens();
    return project_backlog_text_page(receiver, result.message, request, result.logical_height, result.voice_spans);
}
BacklogRenderedPage replay_backlog_text_into(std::shared_ptr<TextLayers> receiver,
        const BacklogPage& source, const BacklogPageBuildRequest& request, const FontStack& fallback_fonts,
        BacklogFontBaselineScope baseline) {
    if (!receiver || receiver->selected_text_count())
        throw std::logic_error("history replay needs its actual cleared current Text receiver");
    auto& text = *receiver;
    if (baseline == BacklogFontBaselineScope::project_full_stack) {
        text.restore_page_fonts(source.start_fonts.empty() ? fallback_fonts : source.start_fonts);
    } else if (baseline == BacklogFontBaselineScope::preserve_receiver_font) {
        if (!source.start_fonts.empty() || !fallback_fonts.empty())
            throw std::logic_error("receiver-font-preserving replay requires an explicitly empty supplied deque");
        // The actual caller supplied an empty deque. Do not replace the real
        // receiver's existing Font property/stack with a Project history default.
    } else if (baseline == BacklogFontBaselineScope::supplied_history_deque) {
        if (!fallback_fonts.empty())
            throw std::logic_error("actual supplied history deque cannot use Project font fallback");
        if (!source.native_fonts)
            throw std::logic_error("actual supplied history deque lacks per-page producer qualification");
        if (!source.native_fonts->empty()) text.restore_page_fonts(*source.native_fonts);
    } else throw std::logic_error("history replay font baseline has no actual qualified producer");
    std::vector<BacklogVoiceSpan> voices;
    std::optional<BacklogVoiceSpan> active;
    const auto count = [&] { return text.selected_text_count(); };
    const auto apply = [&](const ScriptTag& block) {
        const auto result = text.apply(block, {false,false});
        if (result.disposition != TextPushDisposition::accepted)
            throw std::logic_error("captured backlog text exceeds its actual page layout");
    };
    for (const auto& block : source.tags) {
        if (block.name == "voice") {
            if (active) throw std::logic_error("nested backlog voice links are unsupported");
            // The current sound consumer admits the complete ordinary SE field
            // domain. Unknown voice typography is rejected, never dropped.
            (void)backlog_voice_request(block);
            active = BacklogVoiceSpan{count(),count(),block};
            apply({"font", {}, block.source, block.line});
            apply({"link", {{"type","0"}}, block.source, block.line});
        } else if (block.name == "/voice") {
            if (!active) throw std::logic_error("unmatched backlog voice close is unsupported");
            active->last = count(); voices.push_back(std::move(*active)); active.reset();
            apply({"/link", {}, block.source, block.line});
            apply({"/font", {}, block.source, block.line});
        } else if (block.name == "font") {
            const auto excluded = block.parameters.find("exclude_backlog");
            if (excluded != block.parameters.end() && !excluded->second.empty() && excluded->second != "0")
                throw std::logic_error("backlog excluded-font stack/property separation is unsupported");
            auto replay = block;
            // Native BuildTextLayer always pushes the copied font property;
            // story CommandFont's stack selector is not part of that replay.
            replay.parameters.erase("stack"); replay.parameters.erase("exclude_backlog");
            apply(replay);
        } else if (block.name == "print") {
            auto replay = block;
            // Add's annotation is stored history metadata, not a print operand.
            replay.parameters.erase("annotation");
            apply(replay);
        } else if (block.name == "/font" || block.name == "rt" || block.name == "ruby" || block.name == "/ruby") {
            apply(block);
        } else if (block.name == "fontinit") {
            if (baseline == BacklogFontBaselineScope::project_full_stack) {
                // Legacy Project pages retain the complete command stream and
                // pre-command page baseline, including first-page fontinit.
                apply(block);
            }
            // Rev3294 BuildTextLayer does not dispatch this recorded tag. A
            // qualified supplied deque (including empty) stays intact.
            continue;
        } else if (block.name == "link" || block.name == "/link") {
            // Native BuildTextLayer creates history voice links only. Original
            // story link handlers are not replayed into the backlog page.
            continue;
        } else throw std::logic_error("captured backlog tag has no supported text replay consumer: " + block.name);
    }
    if (active) { active->last = count(); voices.push_back(std::move(*active)); }
    text.prepare_text();
    const auto owner = text.actual_timeline().message_owner(text.snapshot().text.selected);
    auto result = project_backlog_text_page(receiver, owner, request, text.selected_logical_metrics().height, voices);
    if (!result.logical_envelope && source.logical_bounds)
        throw std::logic_error("captured logical history page requires an actual polygon-producing template");
    return result;
}
BacklogRenderedPage project_backlog_text_page(std::shared_ptr<TextLayers> receiver,
        TextOwnerId owner, const BacklogPageBuildRequest& request, double logical_height,
        const std::vector<BacklogVoiceSpan>& voices) {
    if (!receiver || !owner || !receiver->actual_timeline().contains_owner(owner))
        throw std::logic_error("backlog projection requires its exact actual row owner");
    // Clear may leave an unprepared, genuinely empty CURRENT while the same
    // receiver still owns prepared OUT lines/work. It must draw without Ready.
    const auto empty_current = receiver->actual_timeline().owner_text_count(owner) == 0
        && receiver->actual_timeline().owner_current_blocks(owner).empty();
    if (!empty_current && !receiver->owner_ready_for_draw(owner))
        throw std::logic_error("backlog nonempty CURRENT projection requires its actual Ready row");
    if (empty_current && std::any_of(voices.begin(), voices.end(),
        [](const auto& span) { return span.first != span.last; }))
        throw std::invalid_argument("backlog empty CURRENT cannot inherit OUT voice spans");
    if (!std::isfinite(logical_height) || logical_height < 0 || logical_height > 1e6
        || request.viewport.width <= 0 || request.viewport.height <= 0
        || request.viewport.width > 8192 || request.viewport.height > 8192)
        throw std::invalid_argument("backlog projection requires bounded height and viewport");
    BacklogRenderedPage result;
    result.logical_height = logical_height;
    // Current and retained OUT draw both come from the same actual container.
    // The current-only envelope/hits deliberately exclude OUT characters.
    result.commands = receiver->actual_timeline().owner_draw_list(owner,
        static_cast<unsigned>(request.viewport.width), static_cast<unsigned>(request.viewport.height)).commands;
    if (empty_current) {
        // Actual CURRENT has no glyph/Block children. The retained placeholder
        // empty observed Line is not a drawable/rectangle. Do not invoke the
        // lazy envelope getter: false avoids commit but still computes Ready.
        auto envelope = std::make_shared<SceneLogicalEnvelope>();
        envelope->kind = SceneLogicalEnvelopeKind::text_current_page;
        result.logical_envelope = std::move(envelope);
    } else result.logical_envelope = receiver->owner_logical_envelope(owner, false);
    if (result.logical_envelope) {
        std::vector<Affine2D> matrices; matrices.reserve(result.logical_envelope->objects.size());
        for (const auto& object : result.logical_envelope->objects) {
            if (object.parent != UINT32_MAX && object.parent >= matrices.size())
                throw std::logic_error("backlog actual logical hierarchy has a forward parent");
            const auto transform = object.parent == UINT32_MAX ? object.transform
                : compose_affine(matrices[object.parent], object.transform);
            matrices.push_back(transform);
            if (object.contributes_rectangle && object.width != 0 && object.height != 0)
                result.polygons.push_back(make_text_polygon(0, 0, object.width - 1, object.height - 1, transform));
        }
    }
    const auto generation = receiver->actual_timeline().owner_page_generation(owner);
    if (!generation) throw std::logic_error("backlog projection lost its actual current page epoch");
    result.owner = std::move(receiver); result.message = owner; result.voice_spans = voices;
    result.page_generation = *generation;
    const auto characters = empty_current ? std::vector<TextCharacterGeometry>{}
        : result.owner->actual_timeline().owner_character_geometry(owner);
    for (const auto& span : voices) {
        validate_tag(span.voice);
        if (span.first > span.last || span.last > result.owner->actual_timeline().owner_text_count(owner)
            || span.voice.name != "voice")
            throw std::invalid_argument("backlog projection requires actual captured voice spans");
        (void)backlog_voice_request(span.voice);
    }
    const auto links = result.owner->owner_link_characters(owner);
    for (const auto& voice : voices) for (const auto& character : characters) {
        if (character.id < voice.first || character.id >= voice.last || !character.visible) continue;
        auto bounds = character_rectangle(character.quad);
        if (character.quad.clip) {
            const auto& clip = *character.quad.clip;
            const auto right = std::min(bounds.x+bounds.width, double(clip.x)+clip.width);
            const auto bottom = std::min(bounds.y+bounds.height, double(clip.y)+clip.height);
            bounds.x = std::max(bounds.x,double(clip.x)); bounds.y = std::max(bounds.y,double(clip.y));
            bounds.width = std::max(0.0,right-bounds.x); bounds.height = std::max(0.0,bottom-bounds.y);
        }
        if (bounds.width > 0 && bounds.height > 0) {
            const auto& hit = character.hit_quad;
            const auto inverse = inverse_layer_hit_transform(hit.transform);
            if (!inverse) throw std::logic_error("history voice character requires its real invertible child affine");
            BacklogVoiceRegion region{bounds,voice.voice};
            region.polygon = make_text_polygon(static_cast<float>(hit.bounds.x), static_cast<float>(hit.bounds.y),
                static_cast<float>(hit.bounds.x + hit.bounds.width - 1),
                static_cast<float>(hit.bounds.y + hit.bounds.height - 1), hit.transform);
            region.hit_inverse = inverse; region.hit_bounds = hit.bounds; region.hit_clip = hit.clip;
            for (const auto& link : links) {
                if (link.characters.size() != std::size_t(voice.last - voice.first)) continue;
                bool same = true;
                for (std::size_t i=0;i<link.characters.size();++i)
                    if (link.characters[i] != voice.first+i) { same=false; break; }
                if (!same) continue;
                if (region.link) throw std::logic_error("Backlog voice interval has multiple actual Link owners");
                region.link=link.id;
            }
            if (!region.link) throw std::logic_error("Backlog voice interval lacks its actual Text Link producer");
            result.voices.push_back(std::move(region));
        }
    }
    return result;
}
} // namespace selenis
