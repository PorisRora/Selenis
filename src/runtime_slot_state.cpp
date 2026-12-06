// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/runtime_slot_state.hpp"
#include "selenis/anime_commands.hpp"
#include "selenis/emote_surface.hpp"
#include "selenis/key_config.hpp"
#include "selenis/macro_commands.hpp"
#include "selenis/magic_paths.hpp"
#include "selenis/mode_events.hpp"
#include "selenis/sound_command.hpp"
#include "selenis/window_events.hpp"
#include "portable_value_io.hpp"
#include "sha1.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace selenis {
namespace {
using portable_detail::ValueReader;
using portable_detail::ValueSize;
using portable_detail::ValueWriter;
constexpr std::uint32_t joint_version = RuntimeSlotState::current_version;
constexpr std::uint64_t tagged_id = UINT64_C(1) << 63;
constexpr std::uint64_t scene_bank_root = UINT64_C(1) << 62;
constexpr std::uint64_t scene_shader_base = UINT64_C(1) << 60;
constexpr std::uint64_t scene_mask_base = UINT64_C(1) << 61;
constexpr std::uint64_t audio_fade_base = UINT64_C(1) << 62;
constexpr std::size_t maximum_tag_bytes = 64 * 1024;
constexpr std::size_t maximum_field_bytes = 16 * 1024;

[[noreturn]] void invalid(const char* message) { throw std::invalid_argument(message); }
void bound(std::uint64_t value, std::size_t maximum) {
    if (value > maximum) throw std::length_error("runtime slot field/count budget exceeded");
}
std::size_t add(std::size_t a, std::size_t b, std::size_t maximum) {
    if (a > maximum || b > maximum - a) throw std::length_error("runtime slot aggregate budget exceeded");
    return a + b;
}
constexpr std::size_t maximum_actual_group_memberships = Scene::maximum_checkpoint_nodes * 2;
std::size_t actual_group_membership_storage_bytes(std::size_t entries, std::size_t maximum) {
    bound(entries, maximum_actual_group_memberships);
    constexpr auto entry_bytes = sizeof(std::map<PortableSceneNodeId, bool>::value_type);
    if (entries > maximum / entry_bytes)
        throw std::length_error("runtime slot group membership metadata budget exceeded");
    return entries * entry_bytes;
}
void name(std::string_view value, std::size_t maximum, bool empty = true) {
    bound(value.size(), maximum);
    if ((!empty && value.empty()) || value.find('\0') != value.npos)
        invalid("runtime slot name is empty or contains NUL");
}
void ascii_name(std::string_view value, std::size_t maximum, bool empty = false) {
    name(value, maximum, empty);
    for (unsigned char c : value)
        if (c < 32 || c > 126) invalid("runtime slot requires a printable ASCII identifier");
}
void label_name(std::string_view value) {
    name(value, ScriptScheduler::maximum_label_bytes, false);
    for (const unsigned char c : value)
        if (c < 32 || c == 127) invalid("runtime slot label contains an ASCII control byte");
    // ScriptScheduler admission below validates UTF-8 or bounded bytes using
    // the saved program's actual explicit identifier policy.
}
void finite(double value, double maximum = 1000000) {
    if (!std::isfinite(value) || std::abs(value) > maximum)
        invalid("runtime slot geometry exceeds its finite ordinary range");
}
template<class W> void count(W& out, std::size_t value, std::size_t maximum) {
    bound(value, maximum); out.number(value, 4);
}
std::size_t count(ValueReader& in, std::size_t maximum, std::size_t minimum_bytes = 1) {
    auto value = in.number(4); bound(value, maximum);
    if (minimum_bytes && value > in.remaining() / minimum_bytes)
        invalid("runtime slot count exceeds remaining payload");
    return static_cast<std::size_t>(value);
}
template<class W> void text(W& out, std::string_view value, std::size_t maximum, bool binary = false) {
    bound(value.size(), maximum);
    if (!binary) name(value, maximum);
    out.text(value);
}
std::string_view text(ValueReader& in, std::string* out, std::size_t maximum, bool binary = false) {
    auto value = in.text(maximum);
    if (!binary) name(value, maximum);
    if (out) out->assign(value);
    return value;
}
template<class T> T number(ValueReader& in, T* out, unsigned bytes = sizeof(T)) {
    auto value = static_cast<T>(in.number(bytes)); if (out) *out = value; return value;
}
std::int32_t integer(ValueReader& in, std::int32_t* out = nullptr) {
    auto value = in.integer(); if (out) *out = value; return value;
}
bool boolean(ValueReader& in, bool* out = nullptr) {
    auto value = in.boolean(); if (out) *out = value; return value;
}
double real(ValueReader& in, double* out = nullptr) {
    auto value = in.real(); finite(value); if (out) *out = value; return value;
}
float scalar(ValueReader& in, float* out = nullptr) {
    auto value = in.scalar(); finite(value); if (out) *out = value; return value;
}
template<class W> void tag(W& out, const ScriptTag& value, bool allow_saved_blank = false) {
    if (value.string_charset != EngineCharset::utf8)
        invalid("runtime slot tag wire does not encode raw script charset");
    if (allow_saved_blank && value.name.empty()) {
        if (!value.parameters.empty() || !value.source.empty() || value.line != 0
            || value.loader_lua_complete || value.event_handler_command)
            invalid("noncanonical blank runtime slot saved SE command");
    } else validate_tag(value);
    text(out, value.name, 128); text(out, value.source, 1024);
    out.number(static_cast<std::uint32_t>(value.line), 4);
    out.number(value.loader_lua_complete, 1); out.number(value.event_handler_command, 1);
    count(out, value.parameters.size(), 128);
    for (const auto& entry : value.parameters) {
        text(out, entry.first, 128); text(out, entry.second, maximum_field_bytes, true);
    }
}
std::size_t tag(ValueReader& in, ScriptTag* out, bool* print = nullptr, bool allow_saved_blank = false) {
    auto tag_name = text(in, out ? &out->name : nullptr, 128);
    auto source = text(in, out ? &out->source : nullptr, 1024);
    auto line = integer(in, out ? &out->line : nullptr);
    auto loader = boolean(in, out ? &out->loader_lua_complete : nullptr);
    auto handler = boolean(in, out ? &out->event_handler_command : nullptr);
    const auto printable = [](std::string_view value) {
        if (value.empty()) return false;
        return std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= 32 && c != 127; });
    };
    const bool saved_blank = allow_saved_blank && tag_name.empty();
    if (saved_blank && (!source.empty() || line != 0 || loader || handler))
        invalid("noncanonical blank runtime slot saved SE command");
    if (((!printable(tag_name) && !conditional_command(tag_name)) && !(handler && tag_name.empty()) && !saved_blank) || line < -1)
        invalid("invalid runtime slot command name/line");
    std::size_t bytes = tag_name.size() + source.size();
    std::string_view previous; bool empty_script = false;
    auto entries = count(in, 128, 8);
    if (saved_blank && entries) invalid("blank runtime slot saved SE command has parameters");
    for (std::size_t i = 0; i < entries; ++i) {
        auto key = text(in, nullptr, 128);
        auto value = text(in, nullptr, maximum_field_bytes, true);
        if ((!printable(key) && !conditional_index_field(tag_name, key)) || (i && !(previous < key)))
            invalid("runtime slot command keys are invalid or not canonical");
        dollar_passes(value);
        bytes = add(bytes, key.size() + value.size(), maximum_tag_bytes);
        if (key == "script" && value.empty()) empty_script = true;
        if (out) out->parameters.emplace(std::string(key), std::string(value));
        previous = key;
    }
    if (print) *print = tag_name == "print";
    if ((loader && (tag_name != "lua" || !empty_script || handler))
        || (handler && (line != 0 || !source.empty())))
        invalid("runtime slot command provenance is inconsistent");
    if (out && !saved_blank) validate_tag(*out);
    return bytes;
}
template<class W> void optional_tag(W& out, const std::optional<ScriptTag>& value) {
    out.number(bool(value), 1); if (value) tag(out, *value);
}
void optional_tag(ValueReader& in, std::optional<ScriptTag>* out) {
    if (!in.boolean()) return;
    ScriptTag value; tag(in, out ? &value : nullptr); if (out) *out = std::move(value);
}
template<class W> void tags(W& out, const std::vector<ScriptTag>& values, std::size_t maximum = 1024) {
    count(out, values.size(), maximum); for (const auto& value : values) tag(out, value);
}
void tags(ValueReader& in, std::vector<ScriptTag>* out, std::size_t maximum = 1024) {
    auto entries = count(in, maximum, 18);
    if (out) out->reserve(entries);
    for (std::size_t i = 0; i < entries; ++i) {
        ScriptTag value; tag(in, out ? &value : nullptr); if (out) out->push_back(std::move(value));
    }
}
template<class W, class Map, class K, class V>
void map_values(W& out, const Map& values, std::size_t maximum, K key, V value) {
    count(out, values.size(), maximum);
    for (const auto& entry : values) { key(out, entry.first); value(out, entry.second); }
}
// First pass borrows key views and constructs no strings, vectors or map nodes.
template<class Map, class K, class V>
void map_values(ValueReader& in, Map* out, std::size_t maximum, K key, V value) {
    auto entries = count(in, maximum);
    using Key = typename Map::key_type;
    using Value = typename Map::mapped_type;
    using View = decltype(key(in, static_cast<Key*>(nullptr)));
    View previous{};
    for (std::size_t i = 0; i < entries; ++i) {
        Key owned_key{}; Value owned_value{};
        const auto current = key(in, out ? &owned_key : nullptr);
        if (i && !(previous < current)) invalid("runtime slot map keys are not strictly ordered");
        value(in, out ? &owned_value : nullptr);
        if (out) out->emplace(std::move(owned_key), std::move(owned_value));
        previous = current;
    }
}
template<class W> void point(W& out, Point value) { finite(value.x); finite(value.y); out.real(value.x); out.real(value.y); }
Point point(ValueReader& in) { return {real(in), real(in)}; }
template<class W> void transform(W& out, const LayerTransformState& value) {
    point(out, value.position); point(out, value.anchor); point(out, value.scale);
    finite(value.rotation_degrees); out.scalar(value.rotation_degrees);
    out.number(value.reverse_x, 1); out.number(value.reverse_y, 1);
}
LayerTransformState transform(ValueReader& in) {
    LayerTransformState result;
    result.position = point(in); result.anchor = point(in); result.scale = point(in);
    result.rotation_degrees = scalar(in); result.reverse_x = in.boolean(); result.reverse_y = in.boolean();
    return result;
}
template<class W> void rect(W& out, PixelRect value) {
    for (int v : {value.x, value.y, value.width, value.height}) out.number(static_cast<std::uint32_t>(v), 4);
}
PixelRect rect(ValueReader& in) { return {in.integer(), in.integer(), in.integer(), in.integer()}; }
template<class W> void properties(W& out, const SceneProperties& value, bool sibling_kind = false) {
    validate_affine(value.transform); validate_color(value.tint); finite(value.opacity);
    if (!valid_sibling_key(value.sibling_kind, value.z, value.sibling_name)
        || (!sibling_kind && value.sibling_kind == SiblingKeyKind::empty))
        invalid("runtime slot presentation sibling kind requires newer wire");
    for (double v : {value.transform.a,value.transform.b,value.transform.c,value.transform.d,value.transform.tx,value.transform.ty,
                     value.tint.r,value.tint.g,value.tint.b,value.tint.a,value.opacity}) out.real(v);
    out.number(value.visible, 1); out.number(static_cast<std::uint32_t>(value.z), 4);
    out.number(bool(value.clip), 1); if (value.clip) rect(out, *value.clip);
    text(out, value.sibling_name, 256);
    out.number(value.transform_active, 1);
    if (sibling_kind) out.number(static_cast<unsigned>(value.sibling_kind), 1);
}
void properties(ValueReader& in, SceneProperties* out, bool sibling_kind = false) {
    SceneProperties value;
    value.transform = {real(in),real(in),real(in),real(in),real(in),real(in)};
    value.tint = {real(in),real(in),real(in),real(in)}; value.opacity = real(in);
    value.visible = in.boolean(); value.z = in.integer();
    if (in.boolean()) value.clip = rect(in);
    const auto name = text(in, out ? &value.sibling_name : nullptr, 256);
    value.transform_active = in.boolean();
    const auto kind = sibling_kind ? static_cast<SiblingKeyKind>(in.number(1))
        : name.empty() ? SiblingKeyKind::numeric : SiblingKeyKind::identifier;
    if (!valid_sibling_key(kind, value.z, name)) invalid("invalid runtime slot presentation sibling key");
    value.sibling_kind = kind;
    validate_affine(value.transform); validate_color(value.tint);
    if (value.clip && (value.clip->width < 0 || value.clip->height < 0))
        invalid("invalid runtime slot message presentation");
    if (out) *out = std::move(value);
}
template<class W, class T> void optional32(W& out, const std::optional<T>& value) {
    out.number(bool(value), 1); if (value) out.number(static_cast<std::uint32_t>(*value), 4);
}
template<class T> std::optional<T> optional32(ValueReader& in) {
    if (!in.boolean()) return {};
    if constexpr (std::is_signed_v<T>) return static_cast<T>(in.integer());
    return static_cast<T>(in.number(4));
}
template<class W> void font(W& out, const FontStyle& s) {
    validate_font_style(s); text(out,s.face,1024); text(out,s.ruby_face,1024);
    for (unsigned v : {s.size,s.shadow,s.outline,s.ruby_shadow,s.ruby_outline,s.overflow,s.color,s.shadow_color,s.outline_color,s.flags}) out.number(v,4);
    out.number(s.hung,1); out.number(s.vertical,1);
    for (float v : {s.alpha,s.rotate,s.xscale,s.yscale}) out.scalar(v);
    const auto& p=s.layout;
    optional32(out,p.left); optional32(out,p.top); optional32(out,p.width); optional32(out,p.height); optional32(out,p.ruby_size);
    optional32(out,p.space_top); optional32(out,p.space_middle); optional32(out,p.space_bottom);
    out.number(static_cast<std::uint32_t>(p.kerning),4); out.number(static_cast<std::uint32_t>(p.ruby_kerning),4);
    out.number(bool(p.align),1); if (p.align) text(out,*p.align,8);
}
std::size_t font(ValueReader& in, FontStyle* out) {
    FontStyle s;
    auto face=text(in,out?&s.face:nullptr,1024), ruby=text(in,out?&s.ruby_face:nullptr,1024);
    s.size=static_cast<unsigned>(in.number(4)); s.shadow=static_cast<unsigned>(in.number(4)); s.outline=static_cast<unsigned>(in.number(4));
    s.ruby_shadow=static_cast<unsigned>(in.number(4)); s.ruby_outline=static_cast<unsigned>(in.number(4)); s.overflow=static_cast<unsigned>(in.number(4));
    s.color=static_cast<std::uint32_t>(in.number(4)); s.shadow_color=static_cast<std::uint32_t>(in.number(4)); s.outline_color=static_cast<std::uint32_t>(in.number(4));
    s.flags=static_cast<unsigned>(in.number(4)); s.hung=in.boolean(); s.vertical=in.boolean();
    s.alpha=scalar(in); s.rotate=scalar(in); s.xscale=scalar(in); s.yscale=scalar(in);
    auto& p=s.layout;
    p.left=optional32<int>(in); p.top=optional32<int>(in); p.width=optional32<int>(in); p.height=optional32<int>(in); p.ruby_size=optional32<unsigned>(in);
    p.space_top=optional32<int>(in); p.space_middle=optional32<int>(in); p.space_bottom=optional32<int>(in);
    p.kerning=in.integer(); p.ruby_kerning=in.integer();
    if (in.boolean()) {
        const auto align=text(in,nullptr,8);
        if (align!="left" && align!="center" && align!="right" && align!="equalize") invalid("invalid runtime slot history font alignment");
        if (out) p.align=std::string(align);
    }
    // Omitted borrowed face/align storage cannot broaden the value admission.
    name(face,1024); name(ruby,1024); validate_font_style(s);
    if (out) *out=std::move(s);
    return face.size();
}
template<class W> void fonts(W& out, const FontStack& values) {
    count(out,values.size(),FontState::maximum_stack); for (const auto& value:values) font(out,value);
}
void fonts(ValueReader& in, FontStack* out) {
    auto entries=count(in,FontState::maximum_stack,72); if(out) out->reserve(entries);
    for(std::size_t i=0;i<entries;++i){ FontStyle value; font(in,out?&value:nullptr); if(out) out->push_back(std::move(value)); }
}
template<class W> void geometry(W& out, const TextPageGeometry& value) {
    for(double v:{value.width,value.height,value.line_spacing,value.origin.x,value.origin.y}) { finite(v); out.real(v); }
    if(value.width<=0 || value.height<=0) invalid("runtime slot history geometry must be positive");
}
void geometry(ValueReader& in, TextPageGeometry* out) {
    TextPageGeometry value{real(in),real(in),real(in),point(in)};
    if(value.width<=0 || value.height<=0) invalid("runtime slot history geometry must be positive");
    if(out) *out=value;
}
template<class W> void integer_tags(W& out, const std::map<std::int32_t,ScriptTag>& values, std::size_t maximum) {
    map_values(out,values,maximum,[](auto& w,std::int32_t key){w.number(static_cast<std::uint32_t>(key),4);},[](auto& w,const ScriptTag& v){tag(w,v);});
}
void integer_tags(ValueReader& in, std::map<std::int32_t,ScriptTag>* out, std::size_t maximum) {
    map_values(in,out,maximum,[](auto& r,std::int32_t* key){return integer(r,key);},[](auto& r,ScriptTag* v){tag(r,v);});
}
template<class W> void interaction(W& out, const RuntimeSlotLayerInteraction& value) {
    out.number(value.threshold,4); out.number(static_cast<std::uint32_t>(value.color_multiply),4);
    for(float v:value.drag_area){finite(v);out.scalar(v);}
    out.number(value.surface_width,4); out.number(value.surface_height,4);
    out.number(bool(value.filled_alpha),1); if(value.filled_alpha) out.number(*value.filled_alpha,1);
    transform(out,value.transform);
}
void interaction(ValueReader& in, RuntimeSlotLayerInteraction* out) {
    RuntimeSlotLayerInteraction value;
    value.threshold=static_cast<std::uint32_t>(in.number(4)); value.color_multiply=in.integer();
    for(float& v:value.drag_area) v=scalar(in);
    value.surface_width=static_cast<unsigned>(in.number(4)); value.surface_height=static_cast<unsigned>(in.number(4));
    if(in.boolean()) value.filled_alpha=static_cast<std::uint8_t>(in.number(1));
    value.transform=transform(in);
    if(out) *out=value;
}
template<class W> void listeners(W& out,const RuntimeSlotLayerListeners& value) {
    for(const auto& callback:value.callbacks){
        out.number(bool(callback),1);
        if(callback){
            if(callback->callback)invalid("runtime slot listener wire does not encode generic callbacks");
            tag(out,callback->tag);out.number(callback->penetration,1);
        }
    }
    for(bool enabled:value.enabled) out.number(enabled,1);
    out.number(value.draggable,1);
}
void listeners(ValueReader& in,RuntimeSlotLayerListeners* out) {
    for(unsigned i=0;i<6;++i){if(!in.boolean())continue;OwnedLayerListener listener;tag(in,out?&listener.tag:nullptr);listener.penetration=in.boolean();if(out)out->callbacks[i]=std::move(listener);}
    for(unsigned i=0;i<6;++i)boolean(in,out?&out->enabled[i]:nullptr);
    boolean(in,out?&out->draggable:nullptr);
}
template<class W> void variables(W& out,const VariableState& value) {
    const auto bank=[&](const VariableState& state){
        if(!state.characters.empty()||(!state.locals.empty() && &state!=&value))invalid("runtime slot variables require flat banks");
        count(out,state.entries.size(),VariableStore::maximum_entries);
        for(const auto& e:state.entries){validate_variable_name(e.first);text(out,e.first,256);out.number(e.second.index(),1);
            if(const auto* v=std::get_if<std::int32_t>(&e.second))out.number(static_cast<std::uint32_t>(*v),4);
            else text(out,std::get<std::string>(e.second),VariableStore::maximum_bytes,true);}
    };
    bank(value);count(out,value.locals.size(),VariableStore::maximum_scopes);for(const auto& local:value.locals)bank(local);
}
void variables(ValueReader& in,VariableState* out) {
    std::size_t total=0,bytes=0;
    const auto bank=[&](VariableState* state){
        auto entries=count(in,VariableStore::maximum_entries,6);bound(total+entries,VariableStore::maximum_entries);total+=entries;
        std::string_view previous;
        for(std::size_t i=0;i<entries;++i){auto key=text(in,nullptr,256);validate_variable_name(key);if(i&&!(previous<key))invalid("runtime slot variables are not canonical");
            auto type=in.number(1);if(type>1)invalid("unsupported runtime slot variable type");
            bytes=add(bytes,key.size(),VariableStore::maximum_bytes);
            if(type==0){auto value=in.integer();bytes=add(bytes,4,VariableStore::maximum_bytes);if(state)state->entries.emplace(std::string(key),value);}
            else{auto value=text(in,nullptr,VariableStore::maximum_bytes,true);bytes=add(bytes,value.size(),VariableStore::maximum_bytes);if(state)state->entries.emplace(std::string(key),std::string(value));}
            previous=key;
        }
    };
    bank(out);auto locals=count(in,VariableStore::maximum_scopes,4);if(out)out->locals.resize(locals);
    for(std::size_t i=0;i<locals;++i)bank(out?&out->locals[i]:nullptr);
}
template<class W> void programs(W& out,const std::vector<RuntimeSlotProgram>& values) {
    count(out,values.size(),ScriptScheduler::maximum_programs);
    for(const auto& p:values){out.number(p.id,4);ascii_name(p.registry_name,ScriptScheduler::maximum_id_bytes);text(out,p.registry_name,ScriptScheduler::maximum_id_bytes);
        tags(out,p.blocks,ScriptScheduler::maximum_blocks);count(out,p.labels.size(),ScriptScheduler::maximum_labels);
        for(const auto& l:p.labels){label_name(l.first);text(out,l.first,ScriptScheduler::maximum_label_bytes);out.number(l.second,4);}}
}
void programs(ValueReader& in,std::vector<RuntimeSlotProgram>* out) {
    auto entries=count(in,ScriptScheduler::maximum_programs,16);if(out)out->reserve(entries);
    std::string_view previous_name;
    for(std::size_t i=0;i<entries;++i){RuntimeSlotProgram p;p.id=static_cast<std::uint32_t>(in.number(4));
        auto registry=text(in,out?&p.registry_name:nullptr,ScriptScheduler::maximum_id_bytes);ascii_name(registry,ScriptScheduler::maximum_id_bytes);
        if(p.id!=i+1||(i&&!(previous_name<registry)))invalid("runtime slot program IDs/names are not canonical");
        previous_name=registry;
        // The tag count is also retained for label-range admission in the borrow pass.
        auto block_count=count(in,ScriptScheduler::maximum_blocks,18);if(out)p.blocks.reserve(block_count);
        for(std::size_t b=0;b<block_count;++b){ScriptTag value;tag(in,out?&value:nullptr);if(out)p.blocks.push_back(std::move(value));}
        auto labels=count(in,ScriptScheduler::maximum_labels,8);std::string_view previous_label;
        for(std::size_t l=0;l<labels;++l){auto key=text(in,nullptr,ScriptScheduler::maximum_label_bytes);label_name(key);
            auto index=in.number(4);if(index>block_count||(l&&!(previous_label<key)))invalid("runtime slot program label is invalid or not canonical");
            if(out)p.labels.emplace(std::string(key),static_cast<std::size_t>(index));
            previous_label=key;}
        if(out)out->push_back(std::move(p));
    }
}
template<class W> void history(W& out,const RuntimeSlotHistory& s,RuntimeSlotLimits limits) {
    if (!s.version || s.version>RuntimeSlotHistory::current_version)invalid("unsupported runtime slot history version");
    out.number(s.version,4);count(out,s.pages.size(),limits.history.max_pages);
    std::size_t total = 0;
    for (const auto& p : s.pages) {
        auto bytes = add(32, p.annotation.size(), limits.history.max_page_bytes);
        if(p.logical_bounds)bytes=add(bytes,sizeof(FloatRect),limits.history.max_page_bytes);
        for (const auto& f : p.start_fonts)
            bytes = add(bytes, 64 + f.face.size(), limits.history.max_page_bytes);
        bool print = false;
        for (const auto& t : p.tags) {
            print |= t.name == "print";
            bytes = add(bytes, 32 + validate_tag(t), limits.history.max_page_bytes);
        }
        if (!print) invalid("runtime slot history page has no print");
        if(s.version<3 && p.native_fonts)invalid("legacy History writer cannot retain an actual captured font deque");
        if(p.native_fonts)for(const auto& f:*p.native_fonts)bytes=add(bytes,64+f.face.size(),limits.history.max_page_bytes);
        total = add(total, bytes, limits.history.max_total_bytes);
        text(out, p.annotation, limits.history.max_annotation_bytes, true);
        fonts(out, p.start_fonts);
        tags(out, p.tags, limits.history.max_tags_per_page);
        if(s.version>=2){
            out.number(bool(p.logical_bounds),1);
            if(p.logical_bounds){
                for(double v:{p.logical_bounds->x,p.logical_bounds->y,p.logical_bounds->width,p.logical_bounds->height}){
                    finite(v);if(v!=static_cast<float>(v))invalid("history logical bounds must retain actual float32 values");
                    out.scalar(static_cast<float>(v));
                }
                if(p.logical_bounds->width<=0 || p.logical_bounds->height<=0)invalid("history logical bounds are not positive");
            }
        }else if(p.logical_bounds)invalid("legacy history wire cannot retain logical page geometry");
        if(s.version>=3){out.number(bool(p.native_fonts),1);if(p.native_fonts)fonts(out,*p.native_fonts);}
    }
    for(bool value:{s.write_enabled,s.include_font,s.menu_allowed})out.number(value,1);
    map_values(out,s.pending,FontState::maximum_messages,[](auto& w,const auto& key){text(w,key,256);},[](auto& w,const auto& v){tags(w,v);});
    text(out,s.message_layer,256);text(out,s.layer_name,256);
    out.number(static_cast<unsigned>(s.scroll_options.mode),1);rect(out,s.scroll_options.viewport);
    for(float value:{s.scroll_options.margin_top,s.scroll_options.margin_middle,s.scroll_options.margin_bottom}){finite(value);out.scalar(value);}
    out.number(bool(s.bound_root),1);if(s.bound_root)out.number(*s.bound_root,8);
    geometry(out,s.template_geometry);fonts(out,s.template_fonts);
    if (s.version >= 4) {
        out.number(s.message_layer_configured || !s.message_layer.empty(),1);
        map_values(out,s.icons,FontState::maximum_messages,[](auto& w,const auto& k){text(w,k,256);},
            [](auto& w,const auto& v){if(v.empty())invalid("backlog icon must be enabled and nonempty");text(w,v,256);});
        count(out,s.hide_layers.size(),4096);
        std::string_view previous; bool first=true;
        for (const auto& name:s.hide_layers) {
            if (!first && name<=previous) invalid("backlog hide names are not canonical");
            text(out,name,256); previous=name; first=false;
        }
    } else if (!s.icons.empty() || !s.hide_layers.empty() || (s.message_layer_configured && s.message_layer.empty()))
        invalid("legacy History cannot retain Backlog presentation configuration");
}
void history(ValueReader& in,RuntimeSlotHistory* out,RuntimeSlotLimits limits) {
    const auto version=in.number(4);
    if(!version || version>RuntimeSlotHistory::current_version)invalid("unsupported runtime slot history version");
    if(out)out->version=static_cast<std::uint32_t>(version);
    auto entries=count(in,limits.history.max_pages,12);if(out)out->pages.reserve(entries);
    std::size_t total = 0;
    for (std::size_t i = 0; i < entries; ++i) {
        BacklogPage p;
        const auto annotation = text(in, out ? &p.annotation : nullptr, limits.history.max_annotation_bytes, true);
        auto bytes = add(32, annotation.size(), limits.history.max_page_bytes);
        const auto font_count = count(in, FontState::maximum_stack, 72);
        if (out) p.start_fonts.reserve(font_count);
        for (std::size_t f = 0; f < font_count; ++f) {
            FontStyle value;
            const auto face_bytes = font(in, out ? &value : nullptr);
            bytes = add(bytes, 64 + face_bytes, limits.history.max_page_bytes);
            if (out) p.start_fonts.push_back(std::move(value));
        }
        const auto tag_count = count(in, limits.history.max_tags_per_page, 18);
        if (out) p.tags.reserve(tag_count);
        bool print = false;
        for (std::size_t t = 0; t < tag_count; ++t) {
            ScriptTag value;
            bool is_print = false;
            bytes = add(bytes, 32 + tag(in, out ? &value : nullptr, &is_print), limits.history.max_page_bytes);
            print |= is_print;
            if (out) p.tags.push_back(std::move(value));
        }
        if (!print) invalid("runtime slot history page has no print");
        if(version>=2 && in.boolean()){
            FloatRect bounds{scalar(in),scalar(in),scalar(in),scalar(in)};
            if(bounds.width<=0 || bounds.height<=0)invalid("history logical bounds are not positive");
            bytes=add(bytes,sizeof(FloatRect),limits.history.max_page_bytes);
            if(out)p.logical_bounds=bounds;
        }
        if(version>=3 && boolean(in)){
            const auto n=count(in,FontState::maximum_stack,72);if(out){p.native_fonts.emplace();p.native_fonts->reserve(n);}
            for(std::size_t f=0;f<n;++f){FontStyle v;bytes=add(bytes,64+font(in,out?&v:nullptr),limits.history.max_page_bytes);if(out)p.native_fonts->push_back(std::move(v));}
        }
        total = add(total, bytes, limits.history.max_total_bytes);
        if (out) out->pages.push_back(std::move(p));
    }
    boolean(in,out?&out->write_enabled:nullptr);boolean(in,out?&out->include_font:nullptr);boolean(in,out?&out->menu_allowed:nullptr);
    map_values(in,out?&out->pending:nullptr,FontState::maximum_messages,[](auto& r,std::string* key){return text(r,key,256);},[](auto& r,std::vector<ScriptTag>* v){tags(r,v);});
    text(in,out?&out->message_layer:nullptr,256);text(in,out?&out->layer_name:nullptr,256);
    BacklogViewOptions options;auto mode=in.number(1);if(mode>1)invalid("unsupported runtime slot backlog mode");options.mode=static_cast<BacklogViewMode>(mode);options.viewport=rect(in);
    options.margin_top=scalar(in);options.margin_middle=scalar(in);options.margin_bottom=scalar(in);
    if(options.viewport.width<=0||options.viewport.height<=0)invalid("invalid runtime slot backlog viewport");
    if(out)out->scroll_options=options;
    if(in.boolean()){auto root=in.number(8);if(!root||root>=scene_shader_base)invalid("invalid runtime slot backlog root");if(out)out->bound_root=root;}
    geometry(in,out?&out->template_geometry:nullptr);fonts(in,out?&out->template_fonts:nullptr);
    if(out)out->message_layer_configured=!out->message_layer.empty();
    if (version>=4) {
        boolean(in,out?&out->message_layer_configured:nullptr);
        map_values(in,out?&out->icons:nullptr,FontState::maximum_messages,
            [](auto& r,std::string* key){return text(r,key,256);},
            [](auto& r,std::string* value){if(text(r,value,256).empty())invalid("backlog icon must be nonempty");});
        const auto n=count(in,4096,4);if(out)out->hide_layers.reserve(n);
        std::string_view previous;
        for(std::size_t i=0;i<n;++i) {
            std::string value;const auto name=text(in,out?&value:nullptr,256);
            if(i && name<=previous)invalid("backlog hide names are not canonical");
            previous=name;if(out)out->hide_layers.push_back(std::move(value));
        }
    }
}
template<class W> void event_record(W& out, std::string_view name,
        const std::map<std::string,std::string>& parameters) {
    (void)validate_event(name,parameters);
    text(out,name,128,true);
    count(out,parameters.size(),128);
    for (const auto& field : parameters) {
        text(out,field.first,128,true);
        text(out,field.second,16*1024,true);
    }
}
template<class W> void event_record(W& out, const EventRecord& value, std::uint32_t version) {
    engine_charset(static_cast<std::int32_t>(value.string_charset));
    if(version<5 && value.string_charset!=EngineCharset::utf8)
        invalid("legacy runtime slot events cannot retain raw charset");
    event_record(out,value.name,value.parameters);
    // Selector metadata is 4 physical bytes in the complete Extras budget; it
    // is separate from the unchanged event string/payload queue byte domain.
    if(version>=5)out.number(static_cast<std::uint32_t>(value.string_charset),4);
}
std::size_t event_record(ValueReader& in, EventRecord* out, std::uint32_t version=4) {
    const auto event_name=text(in,out?&out->name:nullptr,128,true);
    const auto fields=count(in,128,8);
    std::size_t bytes=event_name.size();
    std::string_view previous;
    for (std::size_t index=0;index<fields;++index) {
        const auto key=text(in,nullptr,128,true);
        const auto value=text(in,nullptr,16*1024,true);
        if (index && !(previous<key)) invalid("runtime slot event keys are not canonical");
        bytes=add(bytes,key.size()+value.size(),64*1024);
        if (out) out->parameters.emplace(std::string(key),std::string(value));
        previous=key;
    }
    const auto charset=version>=5?engine_charset(in.integer()):EngineCharset::utf8;
    if(out)out->string_charset=charset;
    return bytes;
}
template<class W> void event_queue(W& out, const EventQueueState& state, std::uint32_t version) {
    count(out,state.pending.size(),EventQueue::maximum_pending);
    std::size_t bytes=0;
    for (const auto& value : state.pending) {
        bytes=add(bytes,validate_event(value),EventQueue::maximum_bytes);
        event_record(out,value,version);
    }
}
void event_queue(ValueReader& in, EventQueueState* out, std::uint32_t version) {
    const auto entries=count(in,EventQueue::maximum_pending,8+(version>=5?4:0));
    if (out) out->pending.reserve(entries);
    std::size_t bytes=0;
    for (std::size_t index=0;index<entries;++index) {
        EventRecord value;
        bytes=add(bytes,event_record(in,out?&value:nullptr,version),EventQueue::maximum_bytes);
        if (out) out->pending.push_back(std::move(value));
    }
}
template<class W> void deferred_events(W& out, const DeferredLayerEventState& state) {
    bound(state.pending.size(),DeferredLayerEvents::maximum_pending);
    bound(state.suspended.size(),DeferredLayerEvents::maximum_pending-state.pending.size());
    std::size_t bytes=0;
    for (const auto* values : {&state.pending,&state.suspended}) {
        count(out,values->size(),DeferredLayerEvents::maximum_pending);
        for (const auto& value : *values) {
            bytes=add(bytes,deferred_layer_event_payload_bytes(value),DeferredLayerEvents::maximum_bytes);
            event_record(out,value.name,value.parameters);
            text(out,value.source,1024,true);
            out.number(static_cast<std::uint32_t>(value.line),4);
            out.number(value.loader_lua_complete,1);
            out.number(value.event_handler_command,1);
            out.number(static_cast<std::uint32_t>(value.string_charset),4);
        }
    }
}
void deferred_events(ValueReader& in, DeferredLayerEventState* out) {
    std::size_t entries=0,bytes=0;
    for (unsigned phase=0;phase<2;++phase) {
        const auto size=count(in,DeferredLayerEvents::maximum_pending-entries,22);
        entries+=size;
        auto* values=out ? (phase==0 ? &out->pending : &out->suspended) : nullptr;
        if (values) values->reserve(size);
        for (std::size_t index=0;index<size;++index) {
            ScriptTag value;
            EventRecord event;
            const auto event_bytes=event_record(in,values?&event:nullptr);
            const auto source=text(in,values?&value.source:nullptr,1024,true);
            const auto payload_bytes=add(event_bytes,source.size(),64*1024);
            bytes=add(bytes,payload_bytes,DeferredLayerEvents::maximum_bytes);
            integer(in,values?&value.line:nullptr);
            boolean(in,values?&value.loader_lua_complete:nullptr);
            boolean(in,values?&value.event_handler_command:nullptr);
            const auto charset=in.integer();
            if (values) {
                value.name=std::move(event.name);value.parameters=std::move(event.parameters);
                value.string_charset=static_cast<EngineCharset>(charset);
            }
            if (values) values->push_back(std::move(value));
        }
    }
}
constexpr std::size_t maximum_emote_layers = Scene::maximum_checkpoint_nodes * 2;
constexpr std::size_t maximum_emote_state = 4 * 1024 * 1024;
constexpr std::size_t maximum_emote_states = 16 * 1024 * 1024;

std::size_t emote_layer_storage_bytes(std::size_t entries) {
    bound(entries, maximum_emote_layers);
    return entries * sizeof(decltype(RuntimeSlotExtras::emote_layers)::value_type);
}
void emote_model_key(std::string_view key) {
    const auto canonical = resource_key(key);
    if (canonical != key) invalid("noncanonical E-mote model resource key");
    validate_script_value(canonical);
}
void emote_bank_fields(std::string_view key, std::string_view digest, std::size_t state_size,
                       std::uint32_t width, std::uint32_t height, bool published,
                       std::uint64_t revision, std::size_t& total_state_bytes) {
    emote_model_key(key);
    if (digest.size() != 40 || digest.find_first_not_of("0123456789abcdef") != digest.npos)
        invalid("E-mote model requires a canonical SHA1 identity");
    const ImageLimits limits;
    if (!width || !height || width > limits.max_dimension || height > limits.max_dimension
        || std::uint64_t(width) * height > limits.max_rgba_bytes / 4)
        invalid("invalid E-mote surface dimensions");
    if (published != bool(revision)) invalid("E-mote bank publication and frame revision disagree");
    if (!state_size) invalid("empty E-mote player state");
    bound(state_size, maximum_emote_state);
    total_state_bytes = add(total_state_bytes, state_size, maximum_emote_states);
}
template<class W> void emote_bank(W& out, const RuntimeSlotEmoteBank& bank, std::size_t& total,
                                  std::uint32_t version) {
    emote_bank_fields(bank.model_key, bank.model_digest, bank.state.size(), bank.width,
                      bank.height, bank.published, bank.revision, total);
    out.text(bank.model_key);
    out.text(bank.model_digest);
    out.number(bank.width, 4); out.number(bank.height, 4);
    out.number(bank.last_clock_ms, 4); out.number(bank.revision, 8);
    out.number(bank.progress_enabled, 1); out.number(bank.published, 1);
    out.text(bank.state);
    if (version >= 10) {
        count(out, bank.library_keys.size(), kMaxEmoteArchives - 1);
        for (const auto& key : bank.library_keys) {
            emote_model_key(key);
            out.text(key);
        }
    } else if (!bank.library_keys.empty()) invalid("legacy Extras cannot retain an E-mote archive collection");
}
void emote_bank(ValueReader& in, RuntimeSlotEmoteBank* out, std::size_t& total, std::uint32_t version,
                std::size_t& retained_bytes, std::size_t extras_limit) {
    const auto key = in.text(1024);
    const auto digest = in.text(40);
    const auto width = number(in, out ? &out->width : nullptr, 4);
    const auto height = number(in, out ? &out->height : nullptr, 4);
    number(in, out ? &out->last_clock_ms : nullptr, 4);
    const auto revision = number(in, out ? &out->revision : nullptr, 8);
    boolean(in, out ? &out->progress_enabled : nullptr);
    const auto published = boolean(in, out ? &out->published : nullptr);
    const auto state = in.text(maximum_emote_state);
    emote_bank_fields(key, digest, state.size(), width, height, published, revision, total);
    if (out) {
        out->model_key.assign(key);
        out->model_digest.assign(digest);
        out->state.assign(state);
    }
    if (version >= 10) {
        const auto entries = count(in, kMaxEmoteArchives - 1, 4);
        retained_bytes = add(retained_bytes, entries * sizeof(std::string), extras_limit);
        if (out) out->library_keys.reserve(entries);
        for (std::size_t i = 0; i < entries; ++i) {
            const auto library = in.text(1024);
            emote_model_key(library);
            if (out) out->library_keys.emplace_back(library);
        }
    }
}
template<class W> void extras(W& out,const RuntimeSlotExtras& s,PortableLayerTimelineLimits timeline_limits = {}) {
    out.number(s.version,4);
    for(unsigned bank=0;bank<2;++bank){
        const auto key=[](auto& w,std::uint64_t id){w.number(id,8);};
        map_values(out,s.interactions[bank],Scene::maximum_checkpoint_nodes,key,[](auto& w,const auto& v){interaction(w,v);});
        map_values(out,s.layer_events[bank],LayerEventRegistry::maximum_nodes,key,[](auto& w,const auto& v){listeners(w,v);});
    }
    map_values(out,s.message_roots,Scene::maximum_checkpoint_nodes,[](auto& w,std::uint64_t k){w.number(k,8);},[](auto& w,std::uint64_t v){w.number(v,8);});
    map_values(out,s.message_presentations,FontState::maximum_messages,[](auto& w,std::uint64_t k){w.number(k,8);},[&](auto& w,const auto& v){properties(w,v.properties,s.version>=8);transform(w,v.transform);});
    count(out,s.forked_layer_states.size(),Scene::maximum_checkpoint_nodes);for(auto id:s.forked_layer_states)out.number(id,8);
    for(bool v:{s.layer_publication_pending,s.skip.allow,s.skip.unread,s.skip.command_skip,s.skip.control_skip,s.automode.allow,s.automode.active,s.automode.stop_by_click,s.automode.stop_by_stop})out.number(v,1);
    count(out,s.automode.sync_se_names.size(),maximum_automode_sync_slots);
    for(const auto& v:s.automode.sync_se_names)text(out,v,maximum_automode_sync_name_bytes);
    for(auto v:{s.autosave_mode,s.debug_skip_target,s.mouse_autohide})out.number(static_cast<std::uint32_t>(v),4);
    out.number(s.runtime_clock_recorded, 1);
    out.number(static_cast<std::uint32_t>(s.input_settings.multi_touch_limit), 4);
    out.number(s.input_settings.use_touch_hold, 1);
    out.number(static_cast<std::uint32_t>(s.input_settings.flick_sensitivity), 4);
    out.scalar(s.input_transform.ratio);
    out.scalar(static_cast<float>(s.input_transform.anchor.x));
    out.scalar(static_cast<float>(s.input_transform.anchor.y));
    count(out, s.touch_keys.size(), KeyInputQueue::key_count);
    for (const auto key : s.touch_keys) out.number(static_cast<std::uint32_t>(key), 4);
    for(bool v:{s.click_waiting,s.hide_allowed,s.rclick_allowed,s.project_message_hide,s.hide_uses_alpha,s.hide_touch_hold})out.number(v,1);
    map_values(out,s.key_configuration,KeyConfiguration::maximum_roles,[](auto& w,std::int32_t k){w.number(static_cast<std::uint32_t>(k),4);},[](auto& w,const auto& v){count(w,v.size(),KeyConfiguration::maximum_bindings);for(auto k:v)w.number(static_cast<std::uint32_t>(k),4);});
    integer_tags(out,s.key_events.decide,key_events::OwnedKeyEvents::maximum_entries);integer_tags(out,s.key_events.push,key_events::OwnedKeyEvents::maximum_entries);
    for(const auto& v:s.mode_events)optional_tag(out,v);
    optional_tag(out,s.window_default);
    integer_tags(out,s.window_events,OwnedWindowEvents::maximum_entries);
    for(const auto& path:s.event_handlers)text(out,path,1024);
    map_values(out,s.glyph_configurations,FontState::maximum_messages,[](auto& w,const auto& k){text(w,k,256);},[](auto& w,const auto& v){
        for(bool b:{v.enabled,v.rp_enabled,v.homing})w.number(b,1);
        text(w,v.layer,256);text(w,v.rp_layer,256);
        for(auto n:{v.left,v.top,v.rp_left,v.rp_top})w.number(static_cast<std::uint32_t>(n),4);});
    text(out,s.active_glyph,256);count(out,s.macro_files.size(),MacroCommands::maximum_files);for(const auto& v:s.macro_files)text(out,v,256);
    map_values(out,s.magic_paths,MagicPaths::maximum_aliases,[](auto& w,const auto& k){text(w,k,MagicPaths::maximum_name_bytes);},[](auto& w,const auto& v){text(w,v,1024);});
    out.number(s.read_tracking_enabled,1);out.number(s.last_already_read,1);
    map_values(out,s.read_marks,ReadTrackingLimits::maximum_files,[](auto& w,const auto& k){text(w,k,256);},[](auto& w,const auto& v){count(w,v.size(),ReadTrackingLimits::maximum_entries);for(auto n:v)w.number(static_cast<std::uint32_t>(n),4);});
    map_values(out,s.saved_seplay,PortableAudioLimits::maximum_instances,[](auto& w,const auto& k){text(w,k,256);},[](auto& w,const auto& v){tag(w,v,true);});
    map_values(out,s.sound_finishes,PortableAudioLimits::maximum_instances,[](auto& w,std::uint64_t k){w.number(k,8);},[](auto& w,const auto& v){tag(w,v);});
    if (s.version >= 3) {
        const auto timeline = encode_portable_layer_timeline_state(s.timeline,timeline_limits);
        out.text(timeline);
        count(out,s.layer_tween_recoveries.size(),timeline_limits.timeline.max_tracks);
        for (const auto& recovery : s.layer_tween_recoveries) {
            out.number(recovery.activity,8);tag(out,recovery.action);out.number(recovery.attempted,1);
        }
        out.number(static_cast<unsigned>(s.layer_bank_policy),1);
    }
    if (s.version>=4) {
        event_queue(out,s.events,s.version);
        deferred_events(out,s.deferred_events);
    }
    if (s.version>=5) {
        out.number(s.exec_menu_transition.has_value(),1);
        if(s.exec_menu_transition) {
            const auto& pending=*s.exec_menu_transition;
            // Project wire0=hide/1=backlog; no native enum/ABI is inferred.
            out.number(pending.action==ExecAction::hide?0u:1u,1);
            out.number(static_cast<std::uint32_t>(pending.previous_status),4);
            out.number(pending.requested_at,4);out.number(pending.previous_touch_hold,1);
        }
        out.number(s.exec_menu_requested_at.has_value(),1);
        if(s.exec_menu_requested_at)out.number(*s.exec_menu_requested_at,4);
    }
    if (s.version >= 6) {
        count(out, s.actual_group_memberships.size(), maximum_actual_group_memberships);
        for (const auto& recipe : s.actual_group_memberships) {
            out.number(recipe.first, 8); out.number(recipe.second, 1);
        }
    }
    if(s.version>=7) {
        map_values(out,s.layer_fade_alpha,Scene::maximum_checkpoint_nodes*2,
            [](auto& w,std::uint64_t id){if(!id || id>=scene_shader_base)invalid("invalid fade alpha owner");w.number(id,8);},
            [](auto& w,float v){finite(v);if(v==1 || std::abs(v)>1000000.f)invalid("invalid nondefault fade alpha");w.scalar(v);});
    } else if(!s.layer_fade_alpha.empty()) invalid("legacy Extras cannot retain wrapper fade alpha");
    if (s.version >= 9) {
        count(out, s.emote_layers.size(), maximum_emote_layers);
        std::size_t total = 0;
        for (const auto& [id, layer] : s.emote_layers) {
            if (!id || id >= scene_shader_base) invalid("invalid E-mote layer identity");
            out.number(id, 8);
            emote_bank(out, layer.current, total, s.version);
            out.number(layer.next.has_value(), 1);
            if (layer.next) emote_bank(out, *layer.next, total, s.version);
        }
    } else if (!s.emote_layers.empty()) invalid("legacy Extras cannot retain E-mote players");
}
void extras(ValueReader& in,RuntimeSlotExtras* out,PortableLayerTimelineLimits timeline_limits = {},
            std::size_t extras_limit = RuntimeSlotLimits::maximum_extras_bytes) {
    auto retained_bytes = in.remaining();
    auto version=static_cast<std::uint32_t>(in.number(4));if(version<2 || version>RuntimeSlotExtras::current_version)invalid("unsupported runtime slot extras version");if(out)out->version=version;
    for(unsigned bank=0;bank<2;++bank){
        auto key=[](auto& r,std::uint64_t* v){auto id=number(r,v,8);if(!id||id>=scene_shader_base)invalid("invalid runtime slot Scene identity");return id;};
        map_values(in,out?&out->interactions[bank]:nullptr,Scene::maximum_checkpoint_nodes,key,[](auto& r,RuntimeSlotLayerInteraction* v){interaction(r,v);});
        map_values(in,out?&out->layer_events[bank]:nullptr,LayerEventRegistry::maximum_nodes,key,[](auto& r,RuntimeSlotLayerListeners* v){listeners(r,v);});
    }
    auto id=[](auto& r,std::uint64_t* v){return number(r,v,8);};
    map_values(in,out?&out->message_roots:nullptr,Scene::maximum_checkpoint_nodes,id,[](auto& r,std::uint64_t* v){number(r,v,8);});
    map_values(in,out?&out->message_presentations:nullptr,FontState::maximum_messages,id,[&](auto& r,RuntimeSlotMessagePresentation* v){properties(r,v?&v->properties:nullptr,version>=8);auto t=transform(r);if(v)v->transform=t;});
    auto forked=count(in,Scene::maximum_checkpoint_nodes,8);std::uint64_t previous=0;
    for(std::size_t i=0;i<forked;++i){auto value=in.number(8);if(!value||value>=scene_shader_base||value<=previous)invalid("runtime slot forked identities are not canonical");if(out)out->forked_layer_states.insert(value);previous=value;}
    boolean(in,out?&out->layer_publication_pending:nullptr);
    boolean(in,out?&out->skip.allow:nullptr);boolean(in,out?&out->skip.unread:nullptr);boolean(in,out?&out->skip.command_skip:nullptr);boolean(in,out?&out->skip.control_skip:nullptr);
    boolean(in,out?&out->automode.allow:nullptr);boolean(in,out?&out->automode.active:nullptr);boolean(in,out?&out->automode.stop_by_click:nullptr);boolean(in,out?&out->automode.stop_by_stop:nullptr);
    auto names=count(in,maximum_automode_sync_slots,4);if(out)out->automode.sync_se_names.reserve(names);
    for(std::size_t i=0;i<names;++i){auto value=text(in,nullptr,maximum_automode_sync_name_bytes);if(out)out->automode.sync_se_names.emplace_back(value);}
    auto autosave=integer(in,out?&out->autosave_mode:nullptr);integer(in,out?&out->debug_skip_target:nullptr);integer(in,out?&out->mouse_autohide:nullptr);
    if(autosave<0||autosave>2)invalid("runtime slot autosave mode is unsupported");
    boolean(in, out ? &out->runtime_clock_recorded : nullptr);
    integer(in, out ? &out->input_settings.multi_touch_limit : nullptr);
    boolean(in, out ? &out->input_settings.use_touch_hold : nullptr);
    integer(in, out ? &out->input_settings.flick_sensitivity : nullptr);
    const auto ratio = in.scalar();
    if (!std::isfinite(ratio)) invalid("runtime slot input ratio is not finite");
    const auto anchor_x = scalar(in), anchor_y = scalar(in);
    if (out) out->input_transform = {ratio, {anchor_x, anchor_y}};
    const auto touch_count = count(in, KeyInputQueue::key_count, 4);
    if (out) out->touch_keys.clear();
    std::int32_t previous_touch = -1;
    for (std::size_t i = 0; i < touch_count; ++i) {
        const auto key = in.integer();
        if (key < 0 || key >= static_cast<std::int32_t>(KeyInputQueue::key_count) || key <= previous_touch)
            invalid("runtime slot touch keys are invalid or not canonical");
        if (out) out->touch_keys.insert(key);
        previous_touch = key;
    }
    boolean(in,out?&out->click_waiting:nullptr);boolean(in,out?&out->hide_allowed:nullptr);boolean(in,out?&out->rclick_allowed:nullptr);
    boolean(in,out?&out->project_message_hide:nullptr);boolean(in,out?&out->hide_uses_alpha:nullptr);boolean(in,out?&out->hide_touch_hold:nullptr);
    std::size_t bindings=0;
    map_values(in,out?&out->key_configuration:nullptr,KeyConfiguration::maximum_roles,[](auto& r,std::int32_t* k){return integer(r,k);},[&](auto& r,std::set<std::int32_t>* v){
        auto n=count(r,KeyConfiguration::maximum_bindings,4);bound(bindings+n,KeyConfiguration::maximum_bindings);bindings+=n;std::int32_t prev=0;
        for(std::size_t i=0;i<n;++i){auto k=r.integer();if(i&&k<=prev)invalid("runtime slot raw keys are not canonical");if(v)v->insert(k);prev=k;}});
    integer_tags(in,out?&out->key_events.decide:nullptr,key_events::OwnedKeyEvents::maximum_entries);integer_tags(in,out?&out->key_events.push:nullptr,key_events::OwnedKeyEvents::maximum_entries);
    for(unsigned i=0;i<10;++i)optional_tag(in,out?&out->mode_events[i]:nullptr);
    optional_tag(in,out?&out->window_default:nullptr);
    integer_tags(in,out?&out->window_events:nullptr,OwnedWindowEvents::maximum_entries);
    for(unsigned i=0;i<7;++i)text(in,out?&out->event_handlers[i]:nullptr,1024);
    map_values(in,out?&out->glyph_configurations:nullptr,FontState::maximum_messages,[](auto& r,std::string* k){return text(r,k,256);},[](auto& r,RuntimeSlotGlyphConfiguration* v){
        boolean(r,v?&v->enabled:nullptr);boolean(r,v?&v->rp_enabled:nullptr);boolean(r,v?&v->homing:nullptr);text(r,v?&v->layer:nullptr,256);text(r,v?&v->rp_layer:nullptr,256);
        integer(r,v?&v->left:nullptr);integer(r,v?&v->top:nullptr);integer(r,v?&v->rp_left:nullptr);integer(r,v?&v->rp_top:nullptr);});
    text(in,out?&out->active_glyph:nullptr,256);auto macros=count(in,MacroCommands::maximum_files,4);if(out)out->macro_files.reserve(macros);
    for(std::size_t i=0;i<macros;++i){auto value=text(in,nullptr,256);ascii_name(value,256,true);if(out)out->macro_files.emplace_back(value);}
    map_values(in,out?&out->magic_paths:nullptr,MagicPaths::maximum_aliases,[](auto& r,std::string* k){return text(r,k,MagicPaths::maximum_name_bytes);},[](auto& r,std::string* v){text(r,v,1024);});
    boolean(in,out?&out->read_tracking_enabled:nullptr);boolean(in,out?&out->last_already_read:nullptr);
    std::size_t marks=0;
    map_values(in,out?&out->read_marks:nullptr,ReadTrackingLimits::maximum_files,[](auto& r,std::string* k){auto name=text(r,k,256);ascii_name(name,256);return name;},[&](auto& r,std::set<std::int32_t>* v){
        auto n=count(r,ReadTrackingLimits::maximum_entries,4);bound(marks+n,ReadTrackingLimits::maximum_entries);marks+=n;std::int32_t prev=-1;
        for(std::size_t i=0;i<n;++i){auto index=r.integer();if(index<0||index>=ReadTracking::maximum_block_count||index<=prev)invalid("runtime slot read marks are invalid or not canonical");if(v)v->insert(index);prev=index;}});
    map_values(in,out?&out->saved_seplay:nullptr,PortableAudioLimits::maximum_instances,[](auto& r,std::string* k){return text(r,k,256);},[](auto& r,ScriptTag* v){tag(r,v,nullptr,true);});
    map_values(in,out?&out->sound_finishes:nullptr,PortableAudioLimits::maximum_instances,[](auto& r,std::uint64_t* k){return number(r,k,8);},[](auto& r,ScriptTag* v){tag(r,v);});
    if (version >= 3) {
        auto timeline=decode_portable_layer_timeline_state(in.text(timeline_limits.payload_bytes),timeline_limits);
        if (out) out->timeline=std::move(timeline);
        const auto entries=count(in,timeline_limits.timeline.max_tracks,27);
        std::uint64_t previous=0;
        if (out) out->layer_tween_recoveries.reserve(entries);
        for (std::size_t i=0;i<entries;++i) {
            const auto activity=in.number(8);
            if (!activity || activity<=previous) invalid("runtime slot recovery identities are not canonical");
            RuntimeSlotLayerTweenRecovery recovery;
            if(out)recovery.activity=activity;
            tag(in,out?&recovery.action:nullptr);boolean(in,out?&recovery.attempted:nullptr);
            if(out)out->layer_tween_recoveries.push_back(std::move(recovery));
            previous=activity;
        }
        const auto bank_policy = in.number(1);
        if (bank_policy > static_cast<unsigned>(RuntimeSlotLayerBankPolicy::current_only))
            invalid("unknown runtime slot layer bank policy");
        if (out) out->layer_bank_policy = static_cast<RuntimeSlotLayerBankPolicy>(bank_policy);
    }
    if (version>=4) {
        event_queue(in,out?&out->events:nullptr,version);
        deferred_events(in,out?&out->deferred_events:nullptr);
    }
    if (version>=5) {
        const bool pending_present=boolean(in,nullptr);
        ExecMenuTransition pending;
        if(pending_present) {
            const auto action=in.number(1);
            if(action>1)invalid("unsupported runtime slot pending Exec action");
            pending.action=action==0?ExecAction::hide:ExecAction::backlog;
            pending.previous_status=in.integer();pending.requested_at=static_cast<std::uint32_t>(in.number(4));
            pending.previous_touch_hold=boolean(in,nullptr);
            if(pending.previous_status!=0 && pending.previous_status!=1
                && pending.previous_status!=3 && pending.previous_status!=4)
                invalid("pending Exec previous status has no ordinary producer");
        }
        const bool requested_present=boolean(in,nullptr);
        const auto requested=requested_present?static_cast<std::uint32_t>(in.number(4)):0u;
        if(pending_present && (!requested_present || pending.requested_at!=requested))
            invalid("pending Exec and captured request time differ");
        if(out) {
            if(pending_present)out->exec_menu_transition=pending;
            if(requested_present)out->exec_menu_requested_at=requested;
        }
    }
    if (version >= 6) {
        const auto entries = count(in, maximum_actual_group_memberships, 9);
        // The existing complete wire and this new owned map value storage share
        // one Extras cap. Check before either borrowed or owning traversal.
        retained_bytes = add(retained_bytes, actual_group_membership_storage_bytes(entries, extras_limit), extras_limit);
        PortableSceneNodeId previous = 0;
        for (std::size_t i = 0; i < entries; ++i) {
            const auto key = in.number(8);
            if (!key || key >= scene_shader_base || key <= previous)
                invalid("runtime slot group membership keys are zero or not canonical");
            const auto shared = boolean(in, nullptr);
            if (out) out->actual_group_memberships.emplace(key, shared);
            previous = key;
        }
    }
    if(version>=7) {
        map_values(in,out?&out->layer_fade_alpha:nullptr,Scene::maximum_checkpoint_nodes*2,
            [](auto& r,std::uint64_t* v){const auto id=number(r,v,8);if(!id || id>=scene_shader_base)invalid("invalid fade alpha owner");return id;},
            [](auto& r,float* out){const auto v=scalar(r);if(v==1 || std::abs(v)>1000000.f)invalid("invalid nondefault fade alpha");if(out)*out=v;});
    }
    if (version >= 9) {
        const auto entries = count(in, maximum_emote_layers, 9);
        retained_bytes = add(retained_bytes, emote_layer_storage_bytes(entries), extras_limit);
        std::size_t total = 0;
        PortableSceneNodeId previous = 0;
        for (std::size_t i = 0; i < entries; ++i) {
            const auto id = in.number(8);
            if (!id || id >= scene_shader_base || id <= previous)
                invalid("E-mote layer identities must be nonzero and strictly increasing");
            RuntimeSlotEmoteLayer layer;
            emote_bank(in, out ? &layer.current : nullptr, total, version, retained_bytes, extras_limit);
            if (in.boolean())
                emote_bank(in, out ? &layer.next.emplace() : nullptr, total, version, retained_bytes, extras_limit);
            if (out) out->emote_layers.emplace(id, std::move(layer));
            previous = id;
        }
    }
}
template<class Write> std::string encoded(std::size_t limit,Write write) {
    ValueSize size(limit);write(size);ValueWriter output(size.size());write(output);return std::move(output).finish();
}
template<class T,class Read> T decoded(std::string_view bytes,std::size_t limit,Read read) {
    bound(bytes.size(),limit);ValueReader check(bytes);read(check,static_cast<T*>(nullptr));if(check.remaining())invalid("runtime slot domain has trailing bytes");
    ValueReader input(bytes);T result;read(input,&result);if(input.remaining())invalid("runtime slot domain decode size mismatch");return result;
}

RuntimeSlotLimits checked_limits(RuntimeSlotLimits limits) {
    if (!limits.extras_bytes || limits.extras_bytes > RuntimeSlotLimits::maximum_extras_bytes
        || !limits.program_bytes || limits.program_bytes > RuntimeSlotLimits::maximum_program_bytes
        || !limits.slot.domain_bytes || limits.slot.domain_bytes > SlotLimits::maximum_domain_bytes
        || !limits.slot.container_bytes || limits.slot.container_bytes > SlotLimits::maximum_container_bytes)
        invalid("invalid runtime slot limits");
    // Reuse the owners' policy admission without performing resource work.
    const BacklogStore history_policy(limits.history);
    const ReadTracking read_policy(limits.read_tracking);
    (void)history_policy;
    (void)read_policy;
    return limits;
}

bool same_variables(const VariableState& a, const VariableState& b) {
    if (!a.characters.empty() || !b.characters.empty() || a.entries != b.entries
        || a.locals.size() != b.locals.size()) return false;
    for (std::size_t i = 0; i < a.locals.size(); ++i)
        if (!same_variables(a.locals[i], b.locals[i])) return false;
    return true;
}

void program_content(const RuntimeSlotState& state) {
    if (state.programs.size() != state.script.programs.size())
        invalid("runtime slot logical program/content tables differ");
    const ScriptScheduler policy(state.script.identifier_policy);
    std::size_t bytes = 0;
    for (std::size_t i = 0; i < state.programs.size(); ++i) {
        const auto& content = state.programs[i];
        const auto& logical = state.script.programs[i];
        if (content.id != i + 1 || content.id != logical.id
            || content.registry_name != logical.source_name
            || content.blocks.size() != logical.blocks || content.labels.size() != logical.labels
            || (i && !(state.programs[i - 1].registry_name < content.registry_name)))
            invalid("runtime slot registered program differs from logical identity");
        bytes = add(bytes, policy.check_program(content.registry_name, content.blocks, content.labels),
                    ScriptScheduler::maximum_bytes);
        if (portable_script_program_sha1(content.blocks, content.labels, state.script.identifier_policy)
            != logical.content_sha1)
            invalid("runtime slot registered program fingerprint differs");
    }
}

void common_clock(const RuntimeSlotState& state) {
    if (state.header.logical_time_us % 1000
        || state.header.logical_time_us / 1000 > UINT32_MAX)
        invalid("runtime slot clock is outside the supported millisecond clock");
    const auto ms = state.header.logical_time_us / 1000;
    if ((state.script.clock && *state.script.clock != ms)
        || (state.text.text.clock && *state.text.text.clock != ms)
        || (state.audio.fade_clock && *state.audio.fade_clock != ms)
        || (state.extras.timeline.clock && *state.extras.timeline.clock != ms))
        invalid("runtime slot domain clocks differ from the common clock");
    for (const auto& instance : state.audio.instances)
        if (instance.track && instance.track->play_fade && instance.track->play_fade->clock
            && *instance.track->play_fade->clock != ms)
            invalid("runtime slot playback fade clock differs from the common clock");
    for (const auto& anim : state.views.ordinary.animations)
        if (anim.start_ms > ms || (anim.last_now && *anim.last_now > ms))
            invalid("runtime slot bound animation clock exceeds the common clock");
}

PortableTextWireLimits text_limits(RuntimeSlotLimits limits) {
    auto result = limits.text;
    result.wire_bytes = std::min(result.wire_bytes, limits.slot.domain_bytes);
    result.images.max_images = std::min(result.images.max_images, limits.images.max_images);
    result.images.max_rgba_bytes = std::min(result.images.max_rgba_bytes, limits.images.max_rgba_bytes);
    result.images.max_metadata_bytes = std::min(result.images.max_metadata_bytes, limits.images.max_metadata_bytes);
    result.images.max_dimension = std::min(result.images.max_dimension, limits.images.max_dimension);
    result.images.max_resource_bytes = std::min(result.images.max_resource_bytes, limits.images.max_resource_bytes);
    return result;
}


#include "runtime_resident_views.inc"

void event_path(std::string_view value) {
    name(value, 1024);
    if (value.empty()) return;
    unsigned components = 1;
    bool beginning = true;
    for (unsigned char c : value) {
        if (c < 32 || c == 127) invalid("runtime slot handler path contains a control byte");
        if (c == '.') {
            if (beginning || ++components > 17) invalid("runtime slot handler path is empty or too deep");
            beginning = true;
        } else beginning = false;
    }
    if (beginning) invalid("runtime slot handler path has an empty trailing component");
}

void extras_policy(const RuntimeSlotState& state, RuntimeSlotLimits limits) {
    const auto& value = state.extras;
    if (value.version < 2 || value.version > RuntimeSlotExtras::current_version || value.autosave_mode < 0
        || value.autosave_mode > 2) invalid("unsupported runtime slot extras version/mode");
    if (value.version < 3 && (value.timeline.clock || !value.timeline.tracks.empty()
        || !value.layer_tween_recoveries.empty()))
        invalid("legacy runtime slot extras cannot retain layer activities");
    if (value.version<4 && (!value.events.pending.empty() || !value.deferred_events.pending.empty()
        || !value.deferred_events.suspended.empty()))
        invalid("legacy runtime slot extras cannot retain queued events");
    if (value.version<5 && (value.exec_menu_transition || value.exec_menu_requested_at))
        invalid("legacy runtime slot extras cannot retain pending Exec values");
    if (value.version < 6 && !value.actual_group_memberships.empty())
        invalid("legacy runtime slot extras cannot retain actual group membership recipes");
    actual_group_membership_storage_bytes(value.actual_group_memberships.size(), limits.extras_bytes);
    if (value.layer_bank_policy == RuntimeSlotLayerBankPolicy::current_only)
        for (const auto& recipe : value.actual_group_memberships)
            if (!recipe.second) invalid("current-only group membership must share its selection container");
    if(value.exec_menu_transition) {
        const auto& pending=*value.exec_menu_transition;
        if((pending.action!=ExecAction::hide && pending.action!=ExecAction::backlog)
            || (pending.previous_status!=0 && pending.previous_status!=1
                && pending.previous_status!=3 && pending.previous_status!=4)
            || !state.script.started || !value.exec_menu_requested_at
            || *value.exec_menu_requested_at!=pending.requested_at
            || (pending.action==ExecAction::hide && !value.project_message_hide))
            invalid("pending Exec lacks its actual ordinary producer/request");
        // The forced flag can survive timer expiry and later ordinary commands.
        // Current wait/status/hold are already owned values; do not infer them
        // from requested_at or restore the earlier status at Enter.
    }
    for(const auto& event:value.events.pending) {
        engine_charset(static_cast<std::int32_t>(event.string_charset));
        if(value.version<5 && event.string_charset!=EngineCharset::utf8)
            invalid("legacy runtime slot events cannot retain raw charset");
    }
    if (value.version >= 3 && (value.timeline.version < 2 || value.timeline.version > PortableLayerTimelineState::current_version))
        invalid("runtime slot requires the complete current layer activity schema");
    if (value.layer_bank_policy != RuntimeSlotLayerBankPolicy::buffered
        && value.layer_bank_policy != RuntimeSlotLayerBankPolicy::current_only)
        invalid("unknown runtime slot layer bank policy");
    if (value.version < 3 && value.layer_bank_policy != RuntimeSlotLayerBankPolicy::buffered)
        invalid("legacy runtime slot extras cannot express a current-only layer bank");
    if (value.layer_bank_policy == RuntimeSlotLayerBankPolicy::current_only
        && (!state.scenes[1].nodes.empty() || !state.layer_trees[1].entries.empty()
            || !value.interactions[1].empty() || !value.layer_events[1].empty()
            || !value.forked_layer_states.empty() || value.layer_publication_pending))
        invalid("current-only runtime slot cannot carry pending layer owners");
    portable_layer_timeline_payload_bytes(value.timeline,limits.timeline);
    std::map<std::uint64_t,const PortableLayerTweenTrack*> paused;
    for (const auto& track : value.timeline.tracks) if(track.paused)paused.emplace(track.id,&track);
    if(value.layer_tween_recoveries.size()!=paused.size())
        invalid("runtime slot paused activities and owning recovery records differ");
    std::uint64_t previous_activity=0;
    const auto same_action=[](const ScriptTag& a,const ScriptTag& b) {
        return a.name==b.name && a.parameters==b.parameters && a.source==b.source && a.line==b.line
            && a.loader_lua_complete==b.loader_lua_complete && a.event_handler_command==b.event_handler_command
            && a.string_charset==b.string_charset;
    };
    for(const auto& recovery : value.layer_tween_recoveries) {
        const auto track=paused.find(recovery.activity);
        if(recovery.activity<=previous_activity || track==paused.end() || !track->second->request.completion
            || !same_action(recovery.action,*track->second->request.completion))
            invalid("runtime slot recovery is not the paused activity's actual action");
        validate_tag(recovery.action);previous_activity=recovery.activity;
    }
    std::size_t bindings = 0;
    for (const auto& role : value.key_configuration)
        bindings = add(bindings, role.second.size(), KeyConfiguration::maximum_bindings);
    for (const auto& handler : value.event_handlers) event_path(handler);
    std::size_t sync_bytes = 0;
    for (const auto& sound : value.automode.sync_se_names) {
        ascii_name(sound, maximum_automode_sync_name_bytes, true);
        sync_bytes = add(sync_bytes, sound.size(), maximum_automode_sync_bytes);
    }
    std::set<std::string_view> macro_files;
    std::size_t macro_bytes = 0;
    for (const auto& file : value.macro_files) {
        ascii_name(file, ScriptScheduler::maximum_id_bytes, true);
        if (!macro_files.insert(file).second) invalid("runtime slot macro files contain duplicates");
        macro_bytes = add(macro_bytes, file.size(), MacroCommands::maximum_bytes);
    }
    if (!std::isfinite(value.input_transform.ratio)) invalid("runtime slot input ratio is not finite");
    for (const auto coordinate : {value.input_transform.anchor.x, value.input_transform.anchor.y}) {
        finite(coordinate);
        if (coordinate != static_cast<float>(coordinate))
            invalid("runtime slot input anchor is not its actual held float32 value");
    }
    for (const auto key : value.touch_keys)
        if (key < 0 || key >= static_cast<std::int32_t>(KeyInputQueue::key_count))
            invalid("runtime slot touch key exceeds its supported raw key range");
    for (const auto& entry : value.magic_paths) {
        if (entry.first.empty() || entry.first.find_first_of("/\\") != entry.first.npos
            || resource_key(entry.first) != entry.first || resource_key(entry.second) != entry.second)
            invalid("runtime slot magic paths are not canonical");
    }
    // These constructors/restore calls are pure value owners. Their exact
    // registry and history budgets remain authoritative for the slot producer.
    key_events::OwnedKeyEvents keys;
    keys.restore(value.key_events);
    OwnedModeEvents modes;
    modes.restore_snapshot({value.mode_events});
    OwnedWindowEvents windows;
    windows.restore_snapshot({value.window_default, value.window_events});
    ReadTracking read(limits.read_tracking, state.script.identifier_policy);
    read.restore_history(value.read_marks);
    BacklogStore backlog(limits.history);
    backlog.restore_snapshot({value.history.pages, value.history.write_enabled,
                              value.history.include_font, value.history.menu_allowed});
    for (unsigned bank = 0; bank < 2; ++bank) {
        LayerEventRegistrySnapshot snapshot;
        snapshot.nodes.reserve(value.layer_events[bank].size());
        for (const auto& node : value.layer_events[bank]) {
            LayerEventNodeSnapshot entry;
            entry.node = node.first;
            entry.callbacks = node.second.callbacks;
            entry.state.enabled = node.second.enabled;
            entry.state.draggable = node.second.draggable;
            for (std::size_t slot = 0; slot < entry.callbacks.size(); ++slot)
                entry.state.callback_present[slot] = bool(entry.callbacks[slot]);
            snapshot.nodes.push_back(std::move(entry));
        }
        LayerEventRegistry listeners;
        listeners.restore_snapshot(snapshot);
    }
    std::size_t pending_bytes = 0;
    for (const auto& batch : value.history.pending)
        for (const auto& command : batch.second)
            pending_bytes = add(pending_bytes, validate_tag(command), limits.history.max_total_bytes);
    SavedSeCommands saved;
    saved.restore_snapshot(value.saved_seplay);
}

using ObjectKey = std::pair<std::uint32_t, std::uint64_t>;
using ReferenceKey = std::pair<ObjectKey, ObjectKey>;

class JointCatalog {
public:
    explicit JointCatalog(SlotLimits limits) : limits_(limits) {}
    void object(std::uint32_t domain, std::uint64_t id) {
        if (!domain || !id) invalid("runtime slot object has a zero identity");
        if (objects_.emplace(domain, id).second) bound(objects_.size(), limits_.objects);
    }
    void reference(ObjectKey from, ObjectKey to) {
        if (references_.emplace(from, to).second) bound(references_.size(), limits_.references);
    }
    void write(SlotRecord& record) const {
        record.objects.reserve(objects_.size());
        record.references.reserve(references_.size());
        for (const auto& value : objects_) record.objects.push_back({value.first, value.second});
        for (const auto& value : references_)
            record.references.push_back({{value.first.first, value.first.second},
                                         {value.second.first, value.second.second}});
    }
    void verify(const SlotReferenceCatalog& declared) const {
        if (declared.object_count() != objects_.size() || declared.reference_count() != references_.size())
            invalid("runtime slot declared object/reference counts differ from actual payload");
        std::size_t i = 0;
        for (const auto& value : objects_) {
            const auto actual = declared.object(i++);
            if (ObjectKey{actual.domain, actual.id} != value)
                invalid("runtime slot declared object table differs from actual payload");
        }
        i = 0;
        for (const auto& value : references_) {
            const auto actual = declared.reference(i++);
            if (ReferenceKey{{actual.from.domain, actual.from.id}, {actual.to.domain, actual.to.id}} != value)
                invalid("runtime slot declared reference table differs from actual payload");
        }
    }
private:
    SlotLimits limits_;
    std::set<ObjectKey> objects_;
    std::set<ReferenceKey> references_;
};

JointCatalog joint_catalog(const RuntimeSlotState& state, SlotLimits limits) {
    JointCatalog result(limits);
    const ObjectKey script_root{1, tagged_id}, text_root{3, tagged_id};
    const ObjectKey events_root{5, 1}, audio_root{6, tagged_id}, clock_root{7, 1}, history_root{9, 1};
    for (const auto& root : {script_root, text_root, events_root, audio_root, clock_root, history_root, ObjectKey{8, 1}})
        result.object(root.first, root.second);
    result.reference(script_root, clock_root);
    result.reference(text_root, clock_root);
    result.reference(audio_root, clock_root);
    result.reference(events_root, clock_root);

    for (const auto& program : state.script.programs) {
        result.object(1, program.id);
        result.reference(script_root, {1, program.id});
    }
    for (std::size_t bank = 0; bank <= state.script.variables.locals.size(); ++bank) {
        result.object(2, bank + 1);
        result.reference(script_root, {2, bank + 1});
    }
    const auto frame = [&](const PortableScriptFrame& value, std::uint64_t id) {
        result.object(1, id);
        result.reference(script_root, {1, id});
        if (value.program) result.reference({1, id}, {1, value.program});
        result.reference({1, id}, {2, value.variable_depth + 1});
        if (value.sound_wait) result.reference({1, id}, {6, value.sound_wait->instance});
        if (value.text_wait != ScriptTextWait::none) result.reference({1, id}, text_root);
    };
    frame(state.script.live, tagged_id + 1);
    for (std::size_t i = 0; i < state.script.callers.size(); ++i) frame(state.script.callers[i], tagged_id + i + 2);

    std::map<PortableImageId, const PortableImage*> images;
    for (const auto& image : state.images.images) {
        if (!image.id || image.id >= tagged_id) invalid("runtime slot image identity exceeds its namespace");
        images.emplace(image.id, &image);
        result.object(10, image.id);
    }
    const auto image_reference = [&](ObjectKey from, PortableImageId id) {
        if (!images.count(id)) invalid("runtime slot payload references a missing image");
        result.reference(from, {10, id});
    };
    image_reference({0, 1}, state.header.thumbnail_image);

    std::set<PortableTextOwnerId> text_owners;
    for (const auto& message : state.text.text.messages) {
        if (!message.owner || message.owner >= tagged_id || !text_owners.insert(message.owner).second)
            invalid("runtime slot text owner identity exceeds its namespace");
        result.object(3, message.owner);
        result.reference(text_root, {3, message.owner});
        for (const auto& block : message.blocks)
            for (const auto& glyph : block.glyphs)
                if (glyph.image) image_reference({3, message.owner}, glyph.image);
    }
    for (const auto& font : state.text.font_archive.faces) {
        result.object(3, tagged_id | font.id);
        result.reference(text_root, {3, tagged_id | font.id});
    }
    std::map<std::string_view, PortableTextOwnerId, std::less<>> message_names;
    for (const auto& message : state.text.text.messages)
        if (message.name) message_names.emplace(*message.name, message.owner);
    for (const auto& backend : state.text.backends) {
        if (!backend.second.active_font) continue;
        const auto owner = message_names.find(backend.first);
        if (owner == message_names.end()) invalid("runtime slot font selection has no text owner");
        result.reference({3, owner->second}, {3, tagged_id | backend.second.active_font});
    }

    std::array<std::map<PortableSceneNodeId, const PortableSceneNode*>, 2> scenes;
    std::array<std::set<PortableSceneNodeId>, 2> emote_tree_keys;
    std::array<std::set<PortableSceneNodeId>, 2> group_tree_keys;
    std::map<PortableSceneMaskId, const PortableSceneMask*> masks;
    for (unsigned bank = 0; bank < 2; ++bank) {
        const ObjectKey root{4, scene_bank_root + bank + 1};
        result.object(root.first, root.second);
        const auto shader_id = [bank](std::uint64_t id) {
            if (!id || id >= (UINT64_C(1) << 59)) invalid("runtime slot shader identity exceeds its namespace");
            return scene_shader_base | (std::uint64_t(bank) << 59) | id;
        };
        for (const auto& program : state.scenes[bank].programs) {
            const auto id = shader_id(program.id);
            result.object(4, id);
            result.reference(root, {4, id});
        }
        for (const auto& mask : state.scenes[bank].masks) {
            if (!mask.id || mask.id >= scene_shader_base) invalid("runtime slot mask identity exceeds its namespace");
            const auto previous = masks.emplace(mask.id, &mask);
            if (!previous.second) {
                const auto& old = *previous.first->second;
                if (old.width != mask.width || old.height != mask.height || old.values != mask.values
                    || old.requested_resource != mask.requested_resource || old.resolved_resource != mask.resolved_resource)
                    invalid("runtime slot shared mask descriptions differ between scene banks");
            }
            result.object(4, scene_mask_base | mask.id);
            result.reference(root, {4, scene_mask_base | mask.id});
        }
        for (const auto& node : state.scenes[bank].nodes) {
            if (!node.id || node.id >= scene_shader_base) invalid("runtime slot scene identity exceeds its namespace");
            if (node.kind == SceneNodeKind::emote_pending && !state.extras.emote_layers.count(node.id))
                invalid("cold E-mote Scene node has no saved player");
            scenes[bank].emplace(node.id, &node);
            result.object(4, node.id);
            result.reference(root, {4, node.id});
            if (node.parent) result.reference({4, node.id}, {4, node.parent});
            if (node.image) {
                image_reference({4, node.id}, node.image);
                if (node.source) {
                    const auto& image = *images.at(node.image);
                    const auto& crop = *node.source;
                    if (crop.x < 0 || crop.y < 0 || crop.width < 0 || crop.height < 0
                        || std::uint64_t(crop.x) + crop.width > image.width
                        || std::uint64_t(crop.y) + crop.height > image.height)
                        invalid("runtime slot scene crop exceeds its shared image");
                }
                if (node.source_rectangle) {
                    const auto& image = *images.at(node.image);
                    const auto& crop = *node.source_rectangle;
                    if (crop.x < 0 || crop.y < 0 || crop.width < 0 || crop.height < 0
                        || crop.x + crop.width > image.width || crop.y + crop.height > image.height)
                        invalid("runtime slot fractional scene crop exceeds its shared image");
                }
            }
            if (node.shader) {
                result.reference({4, node.id}, {4, shader_id(node.shader->program)});
                for (const auto& texture : node.shader->textures) image_reference({4, node.id}, texture.image);
            }
            for (const auto mask : {node.ordinary_mask, node.intermediate.mask})
                if (mask) result.reference({4, node.id}, {4, scene_mask_base | mask});
            if (node.logical_envelope) {
                switch (node.logical_envelope->kind) {
                case SceneLogicalEnvelopeKind::text_current_page: break;
                case SceneLogicalEnvelopeKind::anime_key0:
                    if(state.views.version<4 || std::none_of(state.views.ordinary.property_animations.begin(),
                        state.views.ordinary.property_animations.end(),[&](const auto& item){
                            const auto& cell=resident_property_reference(state,item.first);
                            return std::any_of(cell.live.begin(),cell.live.end(),[&](const auto& at){
                                return at.node==node.id && at.next==bool(bank);
                            });
                        }))
                        invalid("runtime slot cannot omit an animation content producer");
                    break;
                case SceneLogicalEnvelopeKind::video_selected_ilayer:
                    invalid("runtime slot cannot omit an animation or video content producer");
                case SceneLogicalEnvelopeKind::ui_content:
                    if((!state.views.resident || !state.views.resident->backlog || state.views.resident->root!=node.id)
                        && std::none_of(state.views.attached_backlogs.begin(),state.views.attached_backlogs.end(),[&](const auto& view){return view.root==node.id;})
                        && std::none_of(state.views.outgoing_backlog.begin(),state.views.outgoing_backlog.end(),[&](const auto& out){return out.root==node.id;}))
                        invalid("runtime slot cannot omit this UI content producer");
                    break;
                default: invalid("runtime slot logical content producer is unsupported");
                }
            }
        }
        for (const auto& entry : state.layer_trees[bank].entries) {
            const auto node = scenes[bank].find(entry.id);
            if (node == scenes[bank].end()
                || (entry.kind == LayerTreeKind::group && node->second->kind != SceneNodeKind::group)
                || node->second->parent != entry.parent || node->second->properties.z != entry.sibling
                || node->second->properties.sibling_name != entry.sibling_name
                || node->second->properties.sibling_kind != LayerPath::parse(entry.name).components().back().kind)
                invalid("runtime slot LayerTree and Scene identity/parent/sibling differ");
            if (entry.kind == LayerTreeKind::wrapped && state.extras.emote_layers.count(entry.id))
                emote_tree_keys[bank].insert(entry.id);
            if (!state.extras.actual_group_memberships.empty() && entry.kind == LayerTreeKind::group)
                group_tree_keys[bank].insert(entry.id);
        }
        for (const auto& entry : state.extras.interactions[bank]) {
            if (!scenes[bank].count(entry.first)) invalid("runtime slot interaction has no owning scene node");
            result.reference(events_root, {4, entry.first});
        }
        for (const auto& entry : state.extras.layer_events[bank]) {
            if (!scenes[bank].count(entry.first)) invalid("runtime slot layer listener has no owning scene node");
            result.reference(events_root, {4, entry.first});
        }
    }
    const auto scene_reference = [&](ObjectKey from, PortableSceneNodeId id) {
        if (!scenes[0].count(id) && !scenes[1].count(id)) invalid("runtime slot reference has no owning scene bank");
        result.reference(from, {4, id});
    };
    for (const auto& [id, owner] : state.extras.emote_layers) {
        if (state.extras.message_roots.count(id) || state.extras.history.bound_root == id)
            invalid("E-mote player conflicts with a specialized message/history owner");
        if (owner.next && state.extras.layer_bank_policy == RuntimeSlotLayerBankPolicy::current_only)
            invalid("current-only E-mote layer has an independent next player");
        for (unsigned bank = 0; bank < 2; ++bank) {
            const auto node = scenes[bank].find(id);
            if (node == scenes[bank].end()) continue;
            const auto kind = node->second->kind;
            if ((kind != SceneNodeKind::image && kind != SceneNodeKind::emote_pending)
                || !emote_tree_keys[bank].count(id))
                invalid("E-mote player requires a matching wrapped Scene node");
        }
        scene_reference(events_root, id);
    }
    for (const auto& alpha : state.extras.layer_fade_alpha) {
        if (!state.extras.interactions[0].count(alpha.first) && !state.extras.interactions[1].count(alpha.first))
            invalid("saved fade alpha has no actual wrapper interaction owner");
        scene_reference(events_root, alpha.first);
    }
    for (const auto& recipe : state.extras.actual_group_memberships) {
        if (state.extras.message_roots.count(recipe.first)
            || state.extras.history.bound_root == recipe.first)
            invalid("actual group recipe cannot select a specialized message/history root");
        bool found = false;
        for (unsigned bank = 0; bank < 2; ++bank) {
            const auto node = scenes[bank].find(recipe.first);
            if (node == scenes[bank].end()) continue;
            if (node->second->kind != SceneNodeKind::group
                || !group_tree_keys[bank].count(recipe.first))
                invalid("actual group recipe has no matching Scene and LayerTree group in its bank");
            found = true;
        }
        if (!found) invalid("actual group recipe references no real archived group node");
        scene_reference(events_root, recipe.first);
    }
    for (const auto& root : state.extras.message_roots) {
        scene_reference(events_root, root.first);
        for (const auto& scene : scenes) {
            const auto node = scene.find(root.first);
            if (node != scene.end() && node->second->kind != SceneNodeKind::group)
                invalid("runtime slot message root is not a group");
        }
        if (!text_owners.count(root.second)) invalid("runtime slot message root has no owning text message");
        result.reference(events_root, {3, root.second});
        result.reference({4, root.first}, {3, root.second});
    }
    for (const auto& presentation : state.extras.message_presentations) {
        if (!text_owners.count(presentation.first)) invalid("runtime slot presentation has no text owner");
        result.reference(events_root, {3, presentation.first});
    }
    for (const auto id : state.extras.forked_layer_states) scene_reference(events_root, id);
    if (state.extras.history.bound_root) scene_reference(history_root, *state.extras.history.bound_root);
    const auto tween_reference=[&](ObjectKey from,PortableSceneNodeId key){
        const auto found=state.views.ordinary.tween_targets.find(key);
        if(found==state.views.ordinary.tween_targets.end())scene_reference(from,key);
        else result.reference(from,{8,tagged_id | (UINT64_C(7)<<32) | found->second});
    };
    for(const auto& reports:state.extras.timeline.reported_registrations)tween_reference(events_root,reports.first);
    for(const auto& activity : state.extras.timeline.tracks) {
        const ObjectKey object{5,tagged_id | activity.id};
        result.object(object.first,object.second);result.reference(events_root,object);
        result.reference(object,clock_root);tween_reference(object,activity.target);
        for(const auto& child : activity.children)tween_reference(object,child.target);
    }
    for(const auto& recovery : state.extras.layer_tween_recoveries)
        result.reference(events_root,{5,tagged_id | recovery.activity});

    std::set<std::uint64_t> instances;
    for (const auto& source : state.audio.sources) {
        if (!source.id || source.id >= audio_fade_base) invalid("runtime slot audio source exceeds its namespace");
        result.object(6, tagged_id | source.id);
        result.reference(audio_root, {6, tagged_id | source.id});
    }
    for (const auto& instance : state.audio.instances) {
        if (!instance.id || instance.id >= audio_fade_base) invalid("runtime slot audio instance exceeds its namespace");
        instances.insert(instance.id);
        result.object(6, instance.id);
        result.reference(audio_root, {6, instance.id});
        if (instance.track) result.reference({6, instance.id}, {6, tagged_id | instance.track->source});
    }
    const auto sound_reference = [&](ObjectKey from, std::uint64_t id) {
        if (!instances.count(id)) invalid("runtime slot references a missing audio instance");
        result.reference(from, {6, id});
    };
    const auto sound_wait = [&](const PortableScriptFrame& value, std::uint64_t id) {
        if (value.sound_wait) sound_reference({1, id}, value.sound_wait->instance);
    };
    sound_wait(state.script.live, tagged_id + 1);
    for (std::size_t i = 0; i < state.script.callers.size(); ++i) sound_wait(state.script.callers[i], tagged_id + i + 2);
    for (const auto& listener : state.extras.sound_finishes) sound_reference(events_root, listener.first);
    for(const auto& fade : state.audio.fades) if(state.audio.version>=3) {
        if(!fade.id || fade.id>=audio_fade_base)invalid("runtime slot fade identity exceeds its independent namespace");
        const ObjectKey object{6,audio_fade_base | fade.id};
        result.object(object.first,object.second);result.reference(audio_root,object);
        result.reference(object,clock_root);sound_reference(object,fade.instance);
    }
    if(state.views.version>=2){
        const ObjectKey views_root{8,1},resident_object{8,tagged_id | (UINT64_C(1)<<32)};
        const auto container_root=[](std::uint32_t id)->ObjectKey{return id==1?ObjectKey{3,tagged_id}:ObjectKey{8,tagged_id | id};};
        const auto text_object=[](const RuntimeSlotTextReference& r)->ObjectKey {
            if(r.container==1)return {3,r.owner};
            if(r.owner>UINT32_MAX)invalid("resident local Text identity exceeds the composite archive namespace");
            return {8,(std::uint64_t(r.container)<<32) | r.owner};
        };
        const auto text_reference=[&](ObjectKey from,const RuntimeSlotTextReference& r){(void)resident_receiver(state,r);result.reference(from,text_object(r));};
        const auto glyph_refs=[&](ObjectKey from,const auto& blocks){for(const auto& block:blocks)for(const auto& glyph:block.glyphs){
            if(glyph.image)image_reference(from,glyph.image);if(glyph.emphasis_glyph)image_reference(from,glyph.emphasis_glyph->image);}};
        for(const auto& c:state.views.containers){const auto root=container_root(c.id);result.object(root.first,root.second);result.reference(views_root,root);result.reference(root,clock_root);
            for(const auto& m:c.text.text.messages){const auto object=text_object({c.id,m.owner,m.generation});result.object(object.first,object.second);result.reference(root,object);glyph_refs(object,m.blocks);if(m.outgoing)glyph_refs(object,m.outgoing->blocks);}
            for(const auto& font:c.text.font_archive.faces){if(font.id>UINT32_MAX)invalid("resident font identity exceeds its composite archive namespace");const ObjectKey object{8,scene_shader_base | (std::uint64_t(c.id)<<32) | font.id};result.object(object.first,object.second);result.reference(root,object);}
        }
        if(state.views.version>=3){
            const auto property_key=[](RuntimeSlotPropertyId id)->ObjectKey{return {8,tagged_id | (UINT64_C(3)<<32) | id};};
            const auto event_key=[](RuntimeSlotEventCellId id)->ObjectKey{return {8,tagged_id | (UINT64_C(4)<<32) | id};};
            for(const auto& cell:state.views.event_cells){const auto object=event_key(cell.id);result.object(object.first,object.second);result.reference(views_root,object);
                for(const auto& at:cell.live)scene_reference(object,at.node);}
            for(const auto& cell:state.views.properties){const auto object=property_key(cell.id);result.object(object.first,object.second);result.reference(views_root,object);result.reference(object,event_key(cell.event));
                for(const auto& at:cell.live)scene_reference(object,at.node);
                if(cell.detached){if(cell.detached->surface_image)image_reference(object,cell.detached->surface_image);if(cell.detached->cache_image)image_reference(object,cell.detached->cache_image);for(const auto& node:cell.detached->scene.nodes)if(node.image)image_reference(object,node.image);}}
            const auto source_key=[](RuntimeSlotSourceId id)->ObjectKey{return {8,tagged_id | (UINT64_C(8)<<32) | id};};
            const auto intermediate_key=[](std::uint32_t id)->ObjectKey{return {8,tagged_id | (UINT64_C(9)<<32) | id};};
            for(const auto& receiver:state.views.ordinary.intermediate_receivers){const auto object=intermediate_key(receiver.id);result.object(object.first,object.second);result.reference(object,property_key(receiver.property));}
            const auto surface_reference=[&](ObjectKey from,const RuntimeSlotSurfaceAlias& alias){if(alias.image)image_reference(from,alias.image);if(alias.source)result.reference(from,source_key(alias.source));};
            for(const auto& source:state.views.ordinary.sources){const auto object=source_key(source.id);result.object(object.first,object.second);result.reference(views_root,object);image_reference(object,source.image);}
            for(const auto& row:state.views.ordinary.property_sources){const auto object=property_key(row.first);if(row.second.node)result.reference(object,source_key(row.second.node));surface_reference(object,row.second.surface);surface_reference(object,row.second.cache);}
            for(const auto& bank:state.views.ordinary.scene_sources)for(const auto& row:bank){scene_reference(views_root,row.first);result.reference({4,row.first},source_key(row.second));}
            for(const auto& owner:state.views.ordinary.owners){
                const ObjectKey object{8,tagged_id | (UINT64_C(7)<<32) | owner.id};
                result.object(object.first,object.second);result.reference(views_root,object);
                for(const auto property:{owner.current,owner.next})result.reference(object,property_key(property));
                for(const auto& alias:owner.intermediate)surface_reference(object,alias);
                for(const auto receiver:owner.intermediate_receivers)if(receiver)result.reference(object,intermediate_key(receiver));
                for(const auto& bank:owner.children)for(const auto& child:bank)result.reference(object,{8,tagged_id | (UINT64_C(7)<<32) | child.second});
            }
            for(const auto& link:state.views.ordinary.backlinks)result.reference(property_key(link.first),{8,tagged_id | (UINT64_C(7)<<32) | link.second});
            for(const auto& placement:state.views.ordinary.placements){scene_reference(views_root,placement.first);result.reference({4,placement.first},{8,tagged_id | (UINT64_C(7)<<32) | placement.second});}
            const auto animation_key=[](std::uint32_t id)->ObjectKey{return {8,tagged_id | (UINT64_C(10)<<32) | id};};
            for(const auto& anim:state.views.ordinary.animations){
                const auto object=animation_key(anim.id);
                result.object(object.first,object.second);result.reference(views_root,object);result.reference(object,clock_root);
                for(const auto& frame:anim.frames)if(frame.owner)result.reference(object,{8,tagged_id | (UINT64_C(7)<<32) | frame.owner});
            }
            for(const auto& row:state.views.ordinary.property_animations)result.reference(property_key(row.first),animation_key(row.second));
            for(const auto id:state.views.ordinary.displayed_animations)result.reference(views_root,property_key(id));
            for(const auto& latch:state.views.temporary_drag){result.reference(resident_object,event_key(latch.event));for(const auto& binding:latch.bindings)if(binding.property)result.reference(resident_object,property_key(binding.property));}
        }
        // New Views2 references include the complete real retained OUT/emphasis
        // pixels. Legacy Views1 declarations retain their original byte graph.
        for(const auto& m:state.text.text.messages){glyph_refs({3,m.owner},m.blocks);if(m.outgoing)glyph_refs({3,m.owner},m.outgoing->blocks);}
        for(const auto& origin:state.views.history_font_origins){text_reference(views_root,origin);text_reference(history_root,origin);}
        if(state.views.version>=3)for(std::size_t i=0;i<state.views.outgoing_backlog.size();++i) {
            const auto& outgoing=state.views.outgoing_backlog[i];
            const ObjectKey object{8,(UINT64_C(1)<<59)|std::uint64_t(i+1)};
            const ObjectKey position{8,tagged_id|(UINT64_C(3)<<32)|outgoing.position};
            result.object(object.first,object.second);result.reference(views_root,object);
            text_reference(object,outgoing.receiver);result.reference(object,position);result.reference(object,clock_root);
            if(outgoing.root)scene_reference(object,*outgoing.root);
        }
        for(const auto& attached:state.views.attached_backlogs){
            const ObjectKey object{8,tagged_id | (UINT64_C(6)<<32) | attached.root};
            if(attached.root>UINT32_MAX)invalid("attached Backlog identity exceeds its namespace");
            result.object(object.first,object.second);result.reference(views_root,object);result.reference(object,clock_root);
            scene_reference(object,attached.root);text_reference(object,attached.receiver);
            text_reference(object,attached.view.source);text_reference(object,attached.view.shadow);
            if(attached.view.source_root)scene_reference(object,*attached.view.source_root);
            for(const auto& row:attached.view.pages)if(row.receiver)text_reference(object,*row.receiver);
        }
        if(state.views.resident){const auto& resident=*state.views.resident;result.object(resident_object.first,resident_object.second);result.reference(views_root,resident_object);result.reference(resident_object,clock_root);
            text_reference(resident_object,resident.receiver);if(resident.root)scene_reference(resident_object,resident.root);
            if(resident.position)result.reference(resident_object,{8,tagged_id | (UINT64_C(3)<<32) | resident.position});
            if(resident.backlog){text_reference(resident_object,resident.backlog->source);if(resident.backlog->source_root)scene_reference(resident_object,*resident.backlog->source_root);text_reference(resident_object,resident.backlog->shadow);for(const auto& row:resident.backlog->pages)if(row.receiver)text_reference(resident_object,*row.receiver);}
            const auto paired_frame=[&](const PortableScriptFrame& frame,std::uint64_t id){if(frame.resident){if(*frame.resident!=resident.script.id)invalid("Script Frame refers to another resident activity");result.reference({1,id},resident_object);}};
            paired_frame(state.script.live,tagged_id+1);for(std::size_t i=0;i<state.script.callers.size();++i)paired_frame(state.script.callers[i],tagged_id+i+2);
        }
    }
    return result;
}

void state_policy(const RuntimeSlotState& state, RuntimeSlotLimits limits) {
    if (state.version != joint_version || state.text.version < 2
        || state.text.version > PortableTextState::current_version || state.audio.version < 2
        || state.audio.version > PortableAudioState::current_version)
        invalid("unsupported complete runtime slot domain version");
    // Check before any owner snapshot validation could copy a generic target.
    // The current listener wire only carries full tags, not callback recipes.
    for (const auto& bank : state.extras.layer_events)
        for (const auto& node : bank)
            for (const auto& listener : node.second.callbacks)
                if (listener && listener->callback)
                    invalid("runtime slot listener wire does not encode generic callbacks");
    const auto residents=runtime_slot_resident_values(state,limits);
    portable_script_payload_bytes(state.script,residents,limits.script.state);
    portable_image_payload_bytes(state.images, limits.images);
    const auto text_policy = text_limits(limits);
    portable_text_payload_bytes(state.text, state.images, text_policy.state, text_policy.images);
    for (unsigned bank = 0; bank < 2; ++bank) {
        if (state.scenes[bank].version < 6 || state.scenes[bank].version > PortableSceneState::current_version)
            invalid("runtime slot requires the complete current scene schema");
        portable_scene_payload_bytes(state.scenes[bank], limits.scene);
        portable_layer_tree_payload_bytes(state.layer_trees[bank], limits.layer_tree);
    }
    portable_audio_payload_bytes(state.audio, limits.audio.state);
    encode_portable_random_state(state.random, limits.random);
    program_content(state);
    common_clock(state);
    extras_policy(state, limits);
    ValueSize program_size(limits.program_bytes);
    programs(program_size, state.programs);
    ValueSize extra_size(limits.extras_bytes);
    extras(extra_size, state.extras, limits.timeline);
    const auto retained_bytes = add(extra_size.size(), actual_group_membership_storage_bytes(
        state.extras.actual_group_memberships.size(), limits.extras_bytes), limits.extras_bytes);
    add(retained_bytes, emote_layer_storage_bytes(state.extras.emote_layers.size()), limits.extras_bytes);
    ValueSize history_size(limits.extras_bytes);
    history(history_size, state.extras.history, limits);
    const auto text_bytes=resident_text_bytes(state,limits);
    ValueSize views_size(view_limit(limits));resident_views(views_size,state.views,text_bytes,limits);
}

struct ScriptDomain {
    PortableScriptState state;
    std::vector<RuntimeSlotProgram> content;
};

ScriptDomain decode_script_domain(std::string_view payload, RuntimeSlotLimits limits,
    const PortableScriptResidentValues& residents) {
    ValueReader check(payload);
    if (check.number(4) != joint_version) invalid("unsupported runtime slot script framing");
    const auto script_bytes = check.text(limits.script.wire_bytes);
    const auto program_bytes = check.text(limits.program_bytes);
    if (check.remaining()) invalid("runtime slot script framing has trailing bytes");
    // Each component does its complete borrowed preflight before owning copies.
    ScriptDomain result;
    result.state = decode_portable_script_state(script_bytes, residents,limits.script);
    result.content = decoded<std::vector<RuntimeSlotProgram>>(program_bytes, limits.program_bytes,
        [](auto& input, auto* content) { programs(input, content); });
    return result;
}

void decode_display_domain(std::string_view payload, RuntimeSlotState& state, RuntimeSlotLimits limits) {
    ValueReader input(payload);
    if (input.number(4) != joint_version) invalid("unsupported runtime slot display framing");
    std::array<std::string_view, 2> scenes, trees;
    for (unsigned bank = 0; bank < 2; ++bank) {
        scenes[bank] = input.text(limits.scene.payload_bytes);
        trees[bank] = input.text(limits.layer_tree.payload_bytes);
    }
    if (input.remaining()) invalid("runtime slot display framing has trailing bytes");
    for (unsigned bank = 0; bank < 2; ++bank) {
        state.scenes[bank] = decode_portable_scene_state(scenes[bank], limits.scene);
        state.layer_trees[bank] = decode_portable_layer_tree_state(trees[bank], limits.layer_tree);
    }
}

std::uint32_t domain_version(std::uint32_t id) {
    switch (static_cast<SlotDomainId>(id)) {
    case SlotDomainId::text_fonts: return PortableTextState::current_version;
    case SlotDomainId::events_input: return RuntimeSlotExtras::current_version;
    case SlotDomainId::audio: return PortableAudioState::current_version;
    case SlotDomainId::images: return PortableImages::current_version;
    case SlotDomainId::history: return RuntimeSlotHistory::current_version;
    case SlotDomainId::video_views: return RuntimeSlotViews::current_version;
    default: return joint_version;
    }
}
bool supported_domain_version(std::uint32_t id,std::uint32_t version) {
    if(id==static_cast<std::uint32_t>(SlotDomainId::history) || id==static_cast<std::uint32_t>(SlotDomainId::video_views) || id==static_cast<std::uint32_t>(SlotDomainId::images))return version>=1 && version<=domain_version(id);
    if (id == static_cast<std::uint32_t>(SlotDomainId::text_fonts)
        || id == static_cast<std::uint32_t>(SlotDomainId::audio)
        || id == static_cast<std::uint32_t>(SlotDomainId::events_input))
        return version >= 2 && version <= domain_version(id);
    return version == domain_version(id);
}

thread_local std::string_view active_encoded_images_wire{};
thread_local const PortableImages* active_encoded_images_source = nullptr;

RuntimeSlotState decode_domains(const SlotHeader& header, const std::vector<SlotDomainView>& domains,
                               RuntimeSlotLimits limits) {
    std::array<std::string_view, 10> payloads{};
    std::array<std::uint32_t, 10> versions{};
    for (const auto& domain : domains) {
        if (domain.flags == slot_skippable_annotation && domain.id >= slot_annotation_domain_begin) continue;
        if (!domain.id || domain.id > payloads.size() || !supported_domain_version(domain.id,domain.version)
            || domain.flags != slot_required_domain || !payloads[domain.id - 1].empty())
            invalid("runtime slot domain directory is unsupported or duplicated");
        payloads[domain.id - 1] = domain.payload;
        versions[domain.id - 1] = domain.version;
    }
    for (const auto payload : payloads)
        if (payload.empty()) invalid("runtime slot lacks a complete required domain");
    RuntimeSlotState state;
    state.header = header;
    state.display.capture_point = header.capture_point;
    if (active_encoded_images_source
        && payloads[9].data() == active_encoded_images_wire.data()
        && payloads[9].size() == active_encoded_images_wire.size()) {
        if (payloads[9].size() > limits.images.max_metadata_bytes + limits.images.max_rgba_bytes)
            throw std::length_error("portable image wire payload budget exceeded");
        state.images = *active_encoded_images_source;
        state.images.version = static_cast<unsigned char>(payloads[9].at(0));
    } else {
        state.images = decode_portable_images(payloads[9], limits.images);
    }
    if (state.images.version != versions[9])invalid("runtime slot Images directory and payload versions differ");
    state.text = decode_portable_text_state(payloads[2], state.images, text_limits(limits));
    if (state.text.version != versions[2])invalid("runtime slot Text directory and payload versions differ");
    decode_display_domain(payloads[3], state, limits);
    state.extras = decoded<RuntimeSlotExtras>(payloads[4], limits.extras_bytes,
        [limits](auto& input, auto* value) { extras(input, value, limits.timeline, limits.extras_bytes); });
    if (state.extras.version != versions[4])invalid("runtime slot Extras directory and payload versions differ");
    state.audio = decode_portable_audio_state(payloads[5], limits.audio);
    if (state.audio.version != versions[5])invalid("runtime slot Audio directory and payload versions differ");
    ValueReader clock(payloads[6]);
    if (clock.number(4) != joint_version || clock.number(8) != header.logical_time_us)
        invalid("runtime slot RNG domain differs from the common clock");
    const auto random_bytes = clock.text(limits.random.wire_bytes);
    if (clock.remaining()) invalid("runtime slot RNG framing has trailing bytes");
    state.random = decode_portable_random_state(random_bytes, limits.random);
    state.extras.history = decoded<RuntimeSlotHistory>(payloads[8], limits.extras_bytes,
        [limits](auto& input, auto* value) { history(input, value, limits); });
    if(state.extras.history.version!=versions[8])invalid("runtime slot History directory and payload versions differ");
    state.views=decoded<RuntimeSlotViews>(payloads[7],view_limit(limits),[&](auto& input,auto* value){resident_views(input,value,state.images,limits);});
    if(state.views.version!=versions[7])invalid("runtime slot Views directory and payload versions differ");
    const auto residents=runtime_slot_resident_values(state,limits);
    auto script=decode_script_domain(payloads[0],limits,residents);state.script=std::move(script.state);state.programs=std::move(script.content);
    const auto variables=decoded<VariableState>(payloads[1],limits.slot.domain_bytes,[](auto& input,auto* value){selenis::variables(input,value);});
    if(!same_variables(state.script.variables,variables))invalid("runtime slot duplicate typed variable domain differs from Script variables");
    state_policy(state, limits);
    return state;
}

std::vector<SlotDomainView> domain_views(const SlotRecord& record) {
    std::vector<SlotDomainView> result;
    result.reserve(record.domains.size());
    for (const auto& domain : record.domains)
        result.push_back({domain.id, domain.version, domain.flags, domain.payload});
    return result;
}

struct FastSha1 {
    uint32_t digest[5];
    std::string buffer;
    uint64_t transforms = 0;
    FastSha1() { ::reset(digest, buffer, transforms); }
    void bytes(const void* raw, std::size_t len) {
        const auto* data = static_cast<const char*>(raw);
        std::size_t offset = 0;
        if (!buffer.empty()) {
            const auto need = std::min<std::size_t>(BLOCK_BYTES - buffer.size(), len);
            buffer.append(data, need);
            offset += need;
            if (buffer.size() == BLOCK_BYTES) {
                uint32_t block[BLOCK_INTS];
                ::buffer_to_block(buffer, block);
                ::transform(digest, block, transforms);
                buffer.clear();
            }
        }
        while (len - offset >= BLOCK_BYTES) {
            uint32_t block[BLOCK_INTS];
            const auto* ptr = reinterpret_cast<const unsigned char*>(data + offset);
            for (std::size_t i = 0; i < BLOCK_INTS; ++i) {
                const auto* p = ptr + 4 * i;
                block[i] = static_cast<uint32_t>(p[3])
                         | (static_cast<uint32_t>(p[2]) << 8)
                         | (static_cast<uint32_t>(p[1]) << 16)
                         | (static_cast<uint32_t>(p[0]) << 24);
            }
            ::transform(digest, block, transforms);
            offset += BLOCK_BYTES;
        }
        if (offset < len) buffer.append(data + offset, len - offset);
    }
    template<class T> void pod(const T& value) { bytes(&value, sizeof(T)); }
    std::array<uint32_t, 5> finish() {
        const uint64_t total_bits = (transforms * BLOCK_BYTES + buffer.size()) * 8;
        buffer += static_cast<char>(0x80);
        const std::size_t orig_size = buffer.size();
        while (buffer.size() < BLOCK_BYTES) buffer += static_cast<char>(0x00);
        uint32_t block[BLOCK_INTS];
        ::buffer_to_block(buffer, block);
        if (orig_size > BLOCK_BYTES - 8) {
            ::transform(digest, block, transforms);
            for (std::size_t i = 0; i < BLOCK_INTS - 2; ++i) block[i] = 0;
        }
        block[BLOCK_INTS - 1] = static_cast<uint32_t>(total_bits);
        block[BLOCK_INTS - 2] = static_cast<uint32_t>(total_bits >> 32);
        ::transform(digest, block, transforms);
        return {digest[0], digest[1], digest[2], digest[3], digest[4]};
    }
};

using EnvelopeDigest = std::array<uint32_t, 5>;

EnvelopeDigest compute_envelope_digest(
    const SlotHeader& header,
    const std::vector<SlotDomainView>& domains,
    const SlotReferenceCatalog& catalog) {
    FastSha1 sha;
    const auto& c = header.compatibility;
    sha.pod(c.resource_identity_version);
    sha.bytes(c.resource_collection_sha1.data(), c.resource_collection_sha1.size());
    sha.pod(c.parser_id); sha.pod(c.parser_version);
    sha.pod(c.encoding_id); sha.pod(c.encoding_version);
    sha.bytes(c.parser_configuration_sha1.data(), c.parser_configuration_sha1.size());
    sha.pod(header.generation); sha.pod(header.capture_point);
    sha.pod(header.logical_time_us); sha.pod(header.thumbnail_image);
    sha.pod(header.thumbnail_capture_point);
    const auto domain_count = std::uint64_t(domains.size());
    sha.pod(domain_count);
    for (const auto& d : domains) {
        sha.pod(d.id); sha.pod(d.version); sha.pod(d.flags);
        const auto sz = std::uint64_t(d.payload.size());
        sha.pod(sz);
        if (!d.payload.empty()) sha.bytes(d.payload.data(), d.payload.size());
    }
    const auto obj_count = std::uint64_t(catalog.object_count());
    sha.pod(obj_count);
    for (std::size_t i = 0; i < catalog.object_count(); ++i) {
        const auto obj = catalog.object(i);
        sha.pod(obj.domain); sha.pod(obj.id);
    }
    const auto ref_count = std::uint64_t(catalog.reference_count());
    sha.pod(ref_count);
    for (std::size_t i = 0; i < catalog.reference_count(); ++i) {
        const auto ref = catalog.reference(i);
        sha.pod(ref.from.domain); sha.pod(ref.from.id);
        sha.pod(ref.to.domain); sha.pod(ref.to.id);
    }
    return sha.finish();
}

void verify_cached_domain_wire_limits(const std::vector<SlotDomainView>& domains, RuntimeSlotLimits limits) {
    std::array<std::string_view, 10> payloads{};
    for (const auto& domain : domains) {
        if (domain.flags == slot_skippable_annotation && domain.id >= slot_annotation_domain_begin) continue;
        if (!domain.id || domain.id > payloads.size() || !supported_domain_version(domain.id, domain.version)
            || domain.flags != slot_required_domain || !payloads[domain.id - 1].empty())
            invalid("runtime slot domain directory is unsupported or duplicated");
        payloads[domain.id - 1] = domain.payload;
    }
    for (const auto payload : payloads)
        if (payload.empty()) invalid("runtime slot lacks a complete required domain");
    if (payloads[9].size() > limits.images.max_metadata_bytes + limits.images.max_rgba_bytes)
        throw std::length_error("portable image wire payload budget exceeded");
    bound(payloads[2].size(), text_limits(limits).wire_bytes);
    {
        ValueReader input(payloads[3]);
        if (input.number(4) != joint_version) invalid("unsupported runtime slot display framing");
        for (unsigned bank = 0; bank < 2; ++bank) {
            (void)input.text(limits.scene.payload_bytes);
            (void)input.text(limits.layer_tree.payload_bytes);
        }
    }
    bound(payloads[4].size(), limits.extras_bytes);
    bound(payloads[5].size(), limits.audio.wire_bytes);
    {
        ValueReader clock(payloads[6]);
        (void)clock.number(4); (void)clock.number(8);
        (void)clock.text(limits.random.wire_bytes);
    }
    bound(payloads[8].size(), limits.extras_bytes);
    bound(payloads[7].size(), view_limit(limits));
    {
        ValueReader check(payloads[0]);
        (void)check.number(4);
        (void)check.text(limits.script.wire_bytes);
        (void)check.text(limits.program_bytes);
    }
    bound(payloads[1].size(), limits.slot.domain_bytes);
}

struct ValidatedEnvelopeEntry {
    EnvelopeDigest digest{};
    std::shared_ptr<const RuntimeSlotState> state;
};

struct ValidatedEnvelopeCache {
    std::array<ValidatedEnvelopeEntry, 2> entries{};
    std::size_t next = 0;
    std::shared_ptr<const RuntimeSlotState> find(const EnvelopeDigest& digest) const noexcept {
        for (const auto& entry : entries) {
            if (entry.state && entry.digest == digest) return entry.state;
        }
        return nullptr;
    }
    void store(const EnvelopeDigest& digest, std::shared_ptr<const RuntimeSlotState> state) noexcept {
        for (auto& entry : entries) {
            if (entry.state && entry.digest == digest) {
                entry.state = std::move(state);
                return;
            }
        }
        entries[next] = ValidatedEnvelopeEntry{digest, std::move(state)};
        next = (next + 1) % entries.size();
    }
};

ValidatedEnvelopeCache& validated_envelope_cache() {
    thread_local ValidatedEnvelopeCache cache;
    return cache;
}

std::shared_ptr<const RuntimeSlotState> validate_or_reuse_domains(
    const SlotHeader& header,
    const std::vector<SlotDomainView>& domains,
    const SlotReferenceCatalog& catalog,
    RuntimeSlotLimits limits) {
    const auto digest = compute_envelope_digest(header, domains, catalog);
    if (auto cached = validated_envelope_cache().find(digest)) {
        verify_cached_domain_wire_limits(domains, limits);
        state_policy(*cached, limits);
        joint_catalog(*cached, limits.slot).verify(catalog);
        return cached;
    }
    auto state = std::make_shared<RuntimeSlotState>(decode_domains(header, domains, limits));
    joint_catalog(*state, limits.slot).verify(catalog);
    validated_envelope_cache().store(digest, state);
    return state;
}

} // namespace

SlotSchema runtime_slot_schema(const SlotCompatibility& compatibility, RuntimeSlotLimits limits) {
    limits = checked_limits(limits);
    SlotSchema schema;
    schema.compatibility = compatibility;
    // The joint validator owns complete real component decoding and relational
    // admission. A standalone Text validator cannot reconstruct its mandatory
    // Images catalog from an object table, so no mutable callback-session cache
    // or invented image descriptors are used here.
    schema.joint_validate = [limits](const SlotHeader& header, const std::vector<SlotDomainView>& domains,
                                    const SlotReferenceCatalog& catalog) {
        (void)validate_or_reuse_domains(header, domains, catalog, limits);
    };
    for (std::uint32_t id = 1; id <= 10; ++id) {
        std::size_t bytes = limits.slot.domain_bytes;
        if (id == 5 || id == 9) bytes = std::min(bytes, limits.extras_bytes);
        if (id == 3) bytes = std::min(bytes, limits.text.wire_bytes);
        if (id == 6) bytes = std::min(bytes, limits.audio.wire_bytes);
        if (id == 7) bytes = std::min(bytes, limits.random.wire_bytes + 16);
        if (id == 8) bytes = view_limit(limits);
        SlotDomainCodec codec{domain_version(id), bytes,
            [id, bytes](SlotDomainView domain, const SlotReferenceCatalog&) {
                if (domain.id != id || !supported_domain_version(id,domain.version)
                    || domain.flags != slot_required_domain || domain.payload.empty())
                    invalid("runtime slot domain declaration differs from its real codec");
                bound(domain.payload.size(), bytes);
            }};
        if (id == 3 || id == 5 || id == 6)
            for (std::uint32_t version=2;version<codec.version;++version)codec.legacy_versions.push_back(version);
        if(id==8)codec.legacy_versions={1,2,3};
        if(id==9)codec.legacy_versions={1,2,3};
        if(id==10)codec.legacy_versions={1,2};
        schema.codecs.emplace(id,std::move(codec));
    }
    return schema;
}

SlotRecord runtime_slot_record(const RuntimeSlotState& state, const SlotCompatibility& compatibility,
                              RuntimeSlotLimits limits) {
    limits = checked_limits(limits);
    state_policy(state, limits);
    const auto catalog = joint_catalog(state, limits.slot);
    SlotRecord record;
    record.header = state.header;
    record.display = state.display;
    catalog.write(record);
    std::size_t bytes = 0;
    const auto domain = [&](std::uint32_t id, std::string value) {
        bound(value.size(), limits.slot.domain_bytes);
        bytes = add(bytes, value.size(), limits.slot.container_bytes);
        const auto version = id == 3 ? state.text.version : id == 5 ? state.extras.version : id == 6 ? state.audio.version : id == 8 ? state.views.version : id == 9 ? state.extras.history.version : id == 10 ? static_cast<unsigned char>(value.at(0)) : domain_version(id);
        record.domains.push_back({id, version, slot_required_domain, std::move(value)});
    };
    {
        const auto residents=runtime_slot_resident_values(state,limits);
        const auto script = encode_portable_script_state(state.script,residents, limits.script);
        const auto content = encoded(limits.program_bytes, [&](auto& out) { programs(out, state.programs); });
        domain(1, encoded(limits.slot.domain_bytes, [&](auto& out) {
            out.number(joint_version, 4); out.text(script); out.text(content);
        }));
    }
    domain(2, encoded(limits.slot.domain_bytes, [&](auto& out) { variables(out, state.script.variables); }));
    domain(3, encode_portable_text_state(state.text, state.images, text_limits(limits)));
    {
        std::array<std::string, 2> scenes, trees;
        for (unsigned bank = 0; bank < 2; ++bank) {
            scenes[bank] = encode_portable_scene_state(state.scenes[bank], limits.scene);
            trees[bank] = encode_portable_layer_tree_state(state.layer_trees[bank], limits.layer_tree);
        }
        domain(4, encoded(limits.slot.domain_bytes, [&](auto& out) {
            out.number(joint_version, 4);
            for (unsigned bank = 0; bank < 2; ++bank) { out.text(scenes[bank]); out.text(trees[bank]); }
        }));
    }
    domain(5, encoded(limits.extras_bytes, [&](auto& out) { extras(out, state.extras, limits.timeline); }));
    domain(6, encode_portable_audio_state(state.audio, limits.audio));
    const auto random = encode_portable_random_state(state.random, limits.random);
    domain(7, encoded(limits.random.wire_bytes + 16, [&](auto& out) {
        out.number(joint_version, 4); out.number(state.header.logical_time_us, 8); out.text(random);
    }));
    const auto text_bytes=resident_text_bytes(state,limits);
    domain(8,encoded(view_limit(limits),[&](auto& out){resident_views(out,state.views,text_bytes,limits);}));
    domain(9, encoded(limits.extras_bytes, [&](auto& out) { history(out, state.extras.history, limits); }));
    domain(10, encode_portable_images(state.images, limits.images));
    // The normal envelope validation also checks explicit compatibility and
    // the metadata/thumbnail generation before callers can prepare a write.
    auto schema = runtime_slot_schema(compatibility, limits);
    schema.joint_validate = {};
    validate_portable_slot(record, schema, limits.slot);
    return record;
}

class RuntimeSlotResidentAccess {
public:
    static PortableScriptResidentValues values(const RuntimeSlotState& state,RuntimeSlotLimits limits) {
        if(state.header.logical_time_us%1000 || state.header.logical_time_us/1000>UINT32_MAX)invalid("resident graph requires the supported common millisecond clock");
        portable_image_payload_bytes(state.images,limits.images);
        const auto policy=text_limits(limits);portable_text_payload_bytes(state.text,state.images,policy.state,policy.images);
        for(const auto& scene:state.scenes)portable_scene_payload_bytes(scene,limits.scene);
        resident_views_policy(state,limits);
        (void)joint_catalog(state,limits.slot);
        PortableScriptResidentValues result;if(state.views.resident)result.value_=state.views.resident->script;return result;
    }
};
PortableScriptResidentValues runtime_slot_resident_values(const RuntimeSlotState& state,RuntimeSlotLimits limits) {
    return RuntimeSlotResidentAccess::values(state,checked_limits(limits));
}

void validate_runtime_slot_state(const RuntimeSlotState& state, const SlotCompatibility& compatibility,
                                 RuntimeSlotLimits limits) {
    (void)runtime_slot_record(state, compatibility, limits);
}

std::string encode_runtime_slot_state(const RuntimeSlotState& state, const SlotCompatibility& compatibility,
                                     RuntimeSlotLimits limits) {
    const auto record = runtime_slot_record(state, compatibility, limits);
    auto schema = runtime_slot_schema(compatibility, limits);
    schema.joint_validate = {};
    return encode_portable_slot(record, schema, limits.slot);
}

RuntimeSlotState decode_runtime_slot_state(std::string_view bytes, const SlotCompatibility& compatibility,
                                          RuntimeSlotLimits limits) {
    limits = checked_limits(limits);
    auto schema = runtime_slot_schema(compatibility, limits);
    std::optional<RuntimeSlotState> decoded;
    schema.joint_validate = [limits, &decoded](const SlotHeader& header, const std::vector<SlotDomainView>& domains,
                                              const SlotReferenceCatalog& catalog) {
        auto state = decode_domains(header, domains, limits);
        joint_catalog(state, limits.slot).verify(catalog);
        decoded = std::move(state);
    };
    const auto record = decode_portable_slot(bytes, schema, limits.slot);
    auto state = decoded ? std::move(*decoded) : decode_domains(record.header, domain_views(record), limits);
    state.display = record.display;
    return state;
}
} // namespace selenis
