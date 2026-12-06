// SPDX-License-Identifier: GPL-3.0-or-later
#include "lua_emote_player.hpp"
#include "serica_api.hpp"
extern "C" {
#include <lua.h>
#include <lauxlib.h>
}
#include <array>
#include <cfenv>
#include <cmath>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>

namespace selenis {
namespace {
char owner_key, proxy_key, interface_key, float_key, publication_key;
void registry_get(lua_State* state, const void* key) {
    lua_pushlightuserdata(state, const_cast<void*>(key));
    lua_rawget(state, LUA_REGISTRYINDEX);
}
void registry_store(lua_State* state, const void* key) {
    lua_pushlightuserdata(state, const_cast<void*>(key));
    lua_pushvalue(state, -2);
    lua_rawset(state, LUA_REGISTRYINDEX);
    lua_pop(state, 1);
}
bool has_metatable(lua_State* state, int index, const void* key) {
    if (!lua_getmetatable(state, index)) return false;
    registry_get(state, key);
    const bool equal = lua_rawequal(state, -1, -2) != 0;
    lua_pop(state, 2);
    return equal;
}
const char* error_text(lua_State* state) noexcept {
    return lua_type(state, -1) == LUA_TSTRING ? lua_tostring(state, -1) : "Lua allocation or publication failed";
}
}
struct LuaEmotePlayer::Impl : std::enable_shared_from_this<LuaEmotePlayer::Impl> {
    enum class Kind { proxy, interface, floating };
    enum class Output { none, boolean, number, pair, string, interface };
    struct Box {
        std::weak_ptr<Impl> context;
        serica::EmotePlayerHandle player;
        std::weak_ptr<float> floating;
        bool constant = false;
    };
    static constexpr std::uint64_t userdata_magic = 0x415242454d4f5445ULL;
    static constexpr std::uint64_t owner_magic = 0x415242454d4f574eULL;
    struct Userdata { std::uint64_t magic = userdata_magic; Box* box = nullptr; };
    struct Owner { std::uint64_t magic = owner_magic; std::shared_ptr<Impl>* context = nullptr; };
    struct Entry { serica::EmoteMethod method; void (*prepare)(lua_State*, Impl&, serica::EmotePlayer&); };

    std::thread::id thread = std::this_thread::get_id();
    lua_State* state = nullptr;
    bool alive = false, retired = false, busy = false, interface_registered = false, bridge_extensions = false;
    Output output = Output::none;
    bool boolean = false, binary_text = false;
    double number = 0;
    std::array<float,2> pair_values{};
    std::optional<std::string> text;
    serica::EmotePlayerHandle returned_player;
    std::array<std::shared_ptr<float>, 2> argument_floats;
    std::size_t used_floats = 0;
    Kind requested_kind = Kind::proxy;
    serica::EmotePlayerHandle requested_player;
    std::weak_ptr<float> requested_float;
    bool requested_constant = false;

    void check(lua_State* incoming) const {
        if (thread != std::this_thread::get_id())
            throw std::logic_error("E-mote Lua adapter belongs to its construction thread");
        if (retired || !alive) throw std::logic_error("E-mote Lua adapter is retired");
        if (state != incoming) throw std::logic_error("E-mote userdata belongs to another Lua state");
        if (busy) throw std::logic_error("E-mote Lua callback reentry is unsupported");
    }
    void clear_results() noexcept {
        output = Output::none; binary_text = false;
        text.reset(); returned_player = {};
        for (auto& value : argument_floats) value.reset();
        used_floats = 0;
    }
    static const void* key(Kind kind) noexcept {
        return kind == Kind::proxy ? &proxy_key : kind == Kind::interface ? &interface_key : &float_key;
    }
    static int collect_box(lua_State* state) noexcept {
        if (lua_type(state, 1) == LUA_TUSERDATA && lua_objlen(state, 1) == sizeof(Userdata)) {
            auto* value = static_cast<Userdata*>(lua_touserdata(state, 1));
            if (value->magic == userdata_magic) { delete value->box; value->box = nullptr; }
        }
        return 0;
    }
    static int collect_owner(lua_State* state) noexcept {
        if (lua_type(state, 1) == LUA_TUSERDATA && lua_objlen(state, 1) == sizeof(Owner)) {
            auto* value = static_cast<Owner*>(lua_touserdata(state, 1));
            if (value->magic == owner_magic && value->context) {
                (*value->context)->alive = false;
                (*value->context)->state = nullptr;
                delete value->context; value->context = nullptr;
            }
        }
        return 0;
    }
    static Impl& owner(lua_State* state) {
        auto* data = static_cast<Owner*>(lua_touserdata(state, lua_upvalueindex(1)));
        if (!data || data->magic != owner_magic || !data->context) throw std::logic_error("E-mote Lua owner is unavailable");
        return **data->context;
    }
    static Box& box(lua_State* state, int index, Impl& impl, Kind kind) {
        if (lua_type(state, index) != LUA_TUSERDATA || lua_objlen(state, index) != sizeof(Userdata)
            || !has_metatable(state, index, key(kind)))
            throw std::invalid_argument(kind == Kind::floating ? "expected mutable float reference userdata"
                : kind == Kind::interface ? "expected IEmotePlayer interface userdata" : "expected IEmotePlayer Proxy userdata");
        auto* data = static_cast<Userdata*>(lua_touserdata(state, index));
        if (data->magic != userdata_magic || !data->box) throw std::logic_error("E-mote userdata is finalized");
        const auto bound = data->box->context.lock();
        if (!bound || bound.get() != &impl || impl.state != state || !impl.alive || impl.retired)
            throw std::logic_error("E-mote userdata is expired or belongs to another Lua state");
        return *data->box;
    }
    static double finite_number(lua_State* state, int index) {
        if (lua_type(state, index) != LUA_TNUMBER) throw std::invalid_argument("expected a number, without coercion");
        const double value = lua_tonumber(state, index);
        if (!std::isfinite(value)) throw std::invalid_argument("non-finite E-mote numbers are unsupported");
        return value;
    }
    template<class T> static T read(lua_State* state, int index, Impl& impl) {
        if constexpr (std::is_same_v<T, float>) {
            const double value = finite_number(state, index);
            if (std::abs(value) > std::numeric_limits<float>::max() || std::fegetround() != FE_TONEAREST)
                throw std::invalid_argument("E-mote float conversion outside finite nearest-rounding range is unsupported");
            return static_cast<float>(value);
        } else if constexpr (std::is_same_v<T, std::uint32_t>) {
            const double value = finite_number(state, index);
            if (value < 0 || value >= 4294967296.0)
                throw std::invalid_argument("E-mote uint32 conversion outside finite [0,2^32) is unsupported");
            return static_cast<std::uint32_t>(value); // Evidenced truncation, not an integer-only gate.
        } else if constexpr (std::is_same_v<T, bool>) {
            if (lua_type(state, index) != LUA_TBOOLEAN) throw std::invalid_argument("expected a boolean, without truthiness coercion");
            return lua_toboolean(state, index) != 0;
        } else if constexpr (std::is_same_v<T, const char*>) {
            if (lua_isnil(state, index)) return nullptr;
            if (lua_type(state, index) != LUA_TSTRING) throw std::invalid_argument("expected a string or nil, without coercion");
            return lua_tostring(state, index); // Native C string semantics, including first embedded NUL.
        } else if constexpr (std::is_same_v<T, float&>) {
            auto& value = box(state, index, impl, Kind::floating);
            if (value.constant) throw std::invalid_argument("expected mutable float reference userdata");
            if (impl.used_floats == impl.argument_floats.size()) throw std::logic_error("float reference argument limit exceeded");
            auto& retained = impl.argument_floats[impl.used_floats++];
            retained = value.floating.lock();
            if (!retained) throw std::logic_error("E-mote float reference is expired");
            return *retained;
        } else if constexpr (std::is_same_v<T, serica::EmotePlayer*>) {
            if (lua_isnil(state, index)) return nullptr;
            auto& value = box(state, index, impl, impl.bridge_extensions && has_metatable(state,index,&proxy_key) ? Kind::proxy : Kind::interface);
            if (value.constant) throw std::invalid_argument("expected non-const IEmotePlayer interface userdata");
            return &require_serica_api().resolve(value.player);
        }
    }
    void save(bool value) { output = Output::boolean; boolean = value; }
    void save(float value) {
        if (!std::isfinite(value)) throw std::invalid_argument("non-finite E-mote result is unsupported");
        output = Output::number; number = value;
    }
    void save(std::uint32_t value) { output = Output::number; number = value; }
    void save(std::optional<std::string> value) { output = Output::string; text = std::move(value); }
    void save(serica::EmotePlayerHandle value) {
        if (!value.empty()) {
            require_serica_api().resolve(value);
            if (!interface_registered && !(bridge_extensions && value.owns_player())) throw std::logic_error("Trying to use unregistered class: IEmotePlayer interface result");
        }
        output = Output::interface; returned_player = std::move(value);
    }
    template<class Return, class... Args, std::size_t... I>
    static void apply(lua_State* state, Impl& impl, serica::EmotePlayer& player,
                      Return (serica::EmotePlayer::*method)(Args...), std::index_sequence<I...>) {
        std::tuple<Args...> arguments{read<Args>(state, static_cast<int>(I) + 2, impl)...};
        if constexpr (std::is_void_v<Return>) (player.*method)(std::get<I>(arguments)...);
        else impl.save((player.*method)(std::get<I>(arguments)...));
    }
    template<class Return, class... Args, std::size_t... I>
    static void apply(lua_State* state, Impl& impl, serica::EmotePlayer& player,
                      Return (serica::EmotePlayer::*method)(Args...) const, std::index_sequence<I...>) {
        std::tuple<Args...> arguments{read<Args>(state, static_cast<int>(I) + 2, impl)...};
        if constexpr (std::is_void_v<Return>) (player.*method)(std::get<I>(arguments)...);
        else impl.save((player.*method)(std::get<I>(arguments)...));
    }
    template<class Return, class... Args>
    static void call(lua_State* state, Impl& impl, serica::EmotePlayer& player, Return (serica::EmotePlayer::*method)(Args...)) {
        apply(state, impl, player, method, std::index_sequence_for<Args...>{});
    }
    template<class Return, class... Args>
    static void call(lua_State* state, Impl& impl, serica::EmotePlayer& player, Return (serica::EmotePlayer::*method)(Args...) const) {
        apply(state, impl, player, method, std::index_sequence_for<Args...>{});
    }
    template<auto Method> static void prepare(lua_State* state, Impl& impl, serica::EmotePlayer& player) {
        call(state, impl, player, Method);
    }
    static void prepare_color(lua_State* state, Impl& impl, serica::EmotePlayer& player) {
        if (lua_type(state, 2) != LUA_TNUMBER) throw std::invalid_argument("expected a numeric color");
        const double value = lua_tonumber(state, 2);
        std::uint32_t color = 0;
        if (impl.bridge_extensions && value < 0 && value >= INT32_MIN && std::trunc(value) == value)
            color = static_cast<std::uint32_t>(static_cast<std::int32_t>(value));
        else if (value >= UINT32_MAX) color = UINT32_MAX;
        else if (value > 0) color = static_cast<std::uint32_t>(value);
        const auto duration = read<float>(state, 3, impl);
        const auto easing = read<float>(state, 4, impl);
        player.setColor(color, duration, easing);
    }
    static const std::array<Entry, 98>& entries() {
        static const std::array<Entry, 98> value{{
            {serica::EmoteMethod::addRef, prepare<&serica::EmotePlayer::addRef>},
            {serica::EmoteMethod::addUserDefinedVariable, prepare<&serica::EmotePlayer::addUserDefinedVariable>},
            {serica::EmoteMethod::assignState, prepare<&serica::EmotePlayer::assignState>},
            {serica::EmoteMethod::clearAPILog, prepare<&serica::EmotePlayer::clearAPILog>},
            {serica::EmoteMethod::clone, prepare<&serica::EmotePlayer::clone>},
            {serica::EmoteMethod::countCharaProfiles, prepare<&serica::EmotePlayer::countCharaProfiles>},
            {serica::EmoteMethod::countDiffTimelines, prepare<&serica::EmotePlayer::countDiffTimelines>},
            {serica::EmoteMethod::countMainTimelines, prepare<&serica::EmotePlayer::countMainTimelines>},
            {serica::EmoteMethod::countPlayingTimelines, prepare<&serica::EmotePlayer::countPlayingTimelines>},
            {serica::EmoteMethod::countVariableFrameAt, prepare<&serica::EmotePlayer::countVariableFrameAt>},
            {serica::EmoteMethod::countVariables, prepare<&serica::EmotePlayer::countVariables>},
            {serica::EmoteMethod::fadeInTimeline, prepare<&serica::EmotePlayer::fadeInTimeline>},
            {serica::EmoteMethod::fadeOutTimeline, prepare<&serica::EmotePlayer::fadeOutTimeline>},
            {serica::EmoteMethod::getAPILog, prepare<&serica::EmotePlayer::getAPILog>},
            {serica::EmoteMethod::getBlinkEnabled, prepare<&serica::EmotePlayer::getBlinkEnabled>},
            {serica::EmoteMethod::getBustScale, prepare<&serica::EmotePlayer::getBustScale>},
            {serica::EmoteMethod::getCharaHeight, prepare<&serica::EmotePlayer::getCharaHeight>},
            {serica::EmoteMethod::getCharaProfile, prepare<&serica::EmotePlayer::getCharaProfile>},
            {serica::EmoteMethod::getCharaProfileLabelAt, prepare<&serica::EmotePlayer::getCharaProfileLabelAt>},
            {serica::EmoteMethod::getColor, prepare<&serica::EmotePlayer::getColor>},
            {serica::EmoteMethod::getCoord, prepare<&serica::EmotePlayer::getCoord>},
            {serica::EmoteMethod::getDiffTimelineLabelAt, prepare<&serica::EmotePlayer::getDiffTimelineLabelAt>},
            {serica::EmoteMethod::getGrayscale, prepare<&serica::EmotePlayer::getGrayscale>},
            {serica::EmoteMethod::getHairScale, prepare<&serica::EmotePlayer::getHairScale>},
            {serica::EmoteMethod::getMainTimelineLabelAt, prepare<&serica::EmotePlayer::getMainTimelineLabelAt>},
            {serica::EmoteMethod::getMeshDivisionRatio, prepare<&serica::EmotePlayer::getMeshDivisionRatio>},
            {serica::EmoteMethod::getOuterForce, prepare<&serica::EmotePlayer::getOuterForce>},
            {serica::EmoteMethod::getOuterRot, prepare<&serica::EmotePlayer::getOuterRot>},
            {serica::EmoteMethod::getPartsScale, prepare<&serica::EmotePlayer::getPartsScale>},
            {serica::EmoteMethod::getPlayingTimelineFlagsAt, prepare<&serica::EmotePlayer::getPlayingTimelineFlagsAt>},
            {serica::EmoteMethod::getPlayingTimelineLabelAt, prepare<&serica::EmotePlayer::getPlayingTimelineLabelAt>},
            {serica::EmoteMethod::getQueuing, prepare<&serica::EmotePlayer::getQueuing>},
            {serica::EmoteMethod::getRot, prepare<&serica::EmotePlayer::getRot>},
            {serica::EmoteMethod::getScale, prepare<&serica::EmotePlayer::getScale>},
            {serica::EmoteMethod::getSmoothing, prepare<&serica::EmotePlayer::getSmoothing>},
            {serica::EmoteMethod::getState, prepare<&serica::EmotePlayer::getState>},
            {serica::EmoteMethod::getStereovisionEnabled, prepare<&serica::EmotePlayer::getStereovisionEnabled>},
            {serica::EmoteMethod::getStereovisionParallaxRatio, prepare<&serica::EmotePlayer::getStereovisionParallaxRatio>},
            {serica::EmoteMethod::getStereovisionRenderScreen, prepare<&serica::EmotePlayer::getStereovisionRenderScreen>},
            {serica::EmoteMethod::getStereovisionVolume, prepare<&serica::EmotePlayer::getStereovisionVolume>},
            {serica::EmoteMethod::getSuitableClearColor, prepare<&serica::EmotePlayer::getSuitableClearColor>},
            {serica::EmoteMethod::getTimelineBlendRatio, prepare<&serica::EmotePlayer::getTimelineBlendRatio>},
            {serica::EmoteMethod::getTimelineTotalFrameCount, prepare<&serica::EmotePlayer::getTimelineTotalFrameCount>},
            {serica::EmoteMethod::getVariable, prepare<&serica::EmotePlayer::getVariable>},
            {serica::EmoteMethod::getVariableDiff, prepare<&serica::EmotePlayer::getVariableDiff>},
            {serica::EmoteMethod::getVariableFrameLabelAt, prepare<&serica::EmotePlayer::getVariableFrameLabelAt>},
            {serica::EmoteMethod::getVariableFrameValueAt, prepare<&serica::EmotePlayer::getVariableFrameValueAt>},
            {serica::EmoteMethod::getVariableLabelAt, prepare<&serica::EmotePlayer::getVariableLabelAt>},
            {serica::EmoteMethod::hide, prepare<&serica::EmotePlayer::hide>},
            {serica::EmoteMethod::initCore, prepare<&serica::EmotePlayer::initCore>},
            {serica::EmoteMethod::isAnimating, prepare<&serica::EmotePlayer::isAnimating>},
            {serica::EmoteMethod::isAsOriginalScale, prepare<&serica::EmotePlayer::isAsOriginalScale>},
            {serica::EmoteMethod::isCharaProfileAvailable, prepare<&serica::EmotePlayer::isCharaProfileAvailable>},
            {serica::EmoteMethod::isHidden, prepare<&serica::EmotePlayer::isHidden>},
            {serica::EmoteMethod::isLoopTimeline, prepare<&serica::EmotePlayer::isLoopTimeline>},
            {serica::EmoteMethod::isModified, prepare<&serica::EmotePlayer::isModified>},
            {serica::EmoteMethod::isRecordingAPILog, prepare<&serica::EmotePlayer::isRecordingAPILog>},
            {serica::EmoteMethod::isReplayingAPILog, prepare<&serica::EmotePlayer::isReplayingAPILog>},
            {serica::EmoteMethod::isTimelinePlaying, prepare<&serica::EmotePlayer::isTimelinePlaying>},
            {serica::EmoteMethod::pass, prepare<&serica::EmotePlayer::pass>},
            {serica::EmoteMethod::playTimeline, prepare<&serica::EmotePlayer::playTimeline>},
            {serica::EmoteMethod::progress, prepare<&serica::EmotePlayer::progress>},
            {serica::EmoteMethod::refCount, prepare<&serica::EmotePlayer::refCount>},
            {serica::EmoteMethod::release, prepare<&serica::EmotePlayer::release>},
            {serica::EmoteMethod::render, prepare<&serica::EmotePlayer::render>},
            {serica::EmoteMethod::setAPILog, prepare<&serica::EmotePlayer::setAPILog>},
            {serica::EmoteMethod::setAsOriginalScale, prepare<&serica::EmotePlayer::setAsOriginalScale>},
            {serica::EmoteMethod::setBlinkEnabled, prepare<&serica::EmotePlayer::setBlinkEnabled>},
            {serica::EmoteMethod::setBustScale, prepare<&serica::EmotePlayer::setBustScale>},
            {serica::EmoteMethod::setColor, prepare_color},
            {serica::EmoteMethod::setCoord, prepare<&serica::EmotePlayer::setCoord>},
            {serica::EmoteMethod::setGrayscale, prepare<&serica::EmotePlayer::setGrayscale>},
            {serica::EmoteMethod::setHairScale, prepare<&serica::EmotePlayer::setHairScale>},
            {serica::EmoteMethod::setMeshDivisionRatio, prepare<&serica::EmotePlayer::setMeshDivisionRatio>},
            {serica::EmoteMethod::setOuterForce, prepare<&serica::EmotePlayer::setOuterForce>},
            {serica::EmoteMethod::setOuterRot, prepare<&serica::EmotePlayer::setOuterRot>},
            {serica::EmoteMethod::setPartsScale, prepare<&serica::EmotePlayer::setPartsScale>},
            {serica::EmoteMethod::setQueuing, prepare<&serica::EmotePlayer::setQueuing>},
            {serica::EmoteMethod::setRot, prepare<&serica::EmotePlayer::setRot>},
            {serica::EmoteMethod::setScale, prepare<&serica::EmotePlayer::setScale>},
            {serica::EmoteMethod::setSmoothing, prepare<&serica::EmotePlayer::setSmoothing>},
            {serica::EmoteMethod::setStereovisionEnabled, prepare<&serica::EmotePlayer::setStereovisionEnabled>},
            {serica::EmoteMethod::setStereovisionParallaxRatio, prepare<&serica::EmotePlayer::setStereovisionParallaxRatio>},
            {serica::EmoteMethod::setStereovisionRenderScreen, prepare<&serica::EmotePlayer::setStereovisionRenderScreen>},
            {serica::EmoteMethod::setStereovisionVolume, prepare<&serica::EmotePlayer::setStereovisionVolume>},
            {serica::EmoteMethod::setTimelineBlendRatio, prepare<&serica::EmotePlayer::setTimelineBlendRatio>},
            {serica::EmoteMethod::setVariable, prepare<&serica::EmotePlayer::setVariable>},
            {serica::EmoteMethod::setVariableDiff, prepare<&serica::EmotePlayer::setVariableDiff>},
            {serica::EmoteMethod::show, prepare<&serica::EmotePlayer::show>},
            {serica::EmoteMethod::skip, prepare<&serica::EmotePlayer::skip>},
            {serica::EmoteMethod::startRecordAPILog, prepare<&serica::EmotePlayer::startRecordAPILog>},
            {serica::EmoteMethod::startReplayAPILog, prepare<&serica::EmotePlayer::startReplayAPILog>},
            {serica::EmoteMethod::startWind, prepare<&serica::EmotePlayer::startWind>},
            {serica::EmoteMethod::step, prepare<&serica::EmotePlayer::step>},
            {serica::EmoteMethod::stopRecordAPILog, prepare<&serica::EmotePlayer::stopRecordAPILog>},
            {serica::EmoteMethod::stopReplayAPILog, prepare<&serica::EmotePlayer::stopReplayAPILog>},
            {serica::EmoteMethod::stopTimeline, prepare<&serica::EmotePlayer::stopTimeline>},
            {serica::EmoteMethod::stopWind, prepare<&serica::EmotePlayer::stopWind>},
        }};
        return value;
    }
    // Every Lua allocation below runs inside a Lua protected call. There are
    // no owning C++ automatic objects in this publication phase.
    static void push_box(lua_State* state, Impl& impl, Kind kind, const serica::EmotePlayerHandle& player,
                         const std::weak_ptr<float>& floating, bool constant) {
        auto* value = new (lua_newuserdata(state, sizeof(Userdata))) Userdata{};
        registry_get(state, key(kind));
        lua_setmetatable(state, -2);
        value->box = new Box{impl.shared_from_this(), player, floating, constant};
    }
    template<int (*Function)(lua_State*)> static int safe(lua_State* state) noexcept {
        char message[512]{};
        try { return Function(state); }
        catch (const std::exception& error) { std::snprintf(message, sizeof(message), "Selenis E-mote: %s", error.what()); }
        catch (...) { std::snprintf(message, sizeof(message), "Selenis E-mote: backend failed"); }
        return luaL_error(state, "%s", message);
    }
    static int publish(lua_State* state) {
        auto& impl = *static_cast<Impl*>(lua_touserdata(state, 1));
        switch (impl.output) {
        case Output::none: return 0;
        case Output::boolean: lua_pushboolean(state, impl.boolean); return 1;
        case Output::number: lua_pushnumber(state, impl.number); return 1;
        case Output::pair: lua_pushnumber(state,impl.pair_values[0]);lua_pushnumber(state,impl.pair_values[1]);return 2;
        case Output::string:
            if (!impl.text) lua_pushnil(state);
            else if (impl.binary_text) lua_pushlstring(state, impl.text->data(), impl.text->size());
            else lua_pushstring(state, impl.text->c_str()); // C-string return terminates at NUL.
            return 1;
        case Output::interface:
            if (impl.returned_player.empty()) lua_pushnil(state);
            else {
                require_serica_api().resolve(impl.returned_player);
                push_box(state, impl, impl.bridge_extensions && impl.returned_player.owns_player() ? Kind::proxy : Kind::interface, impl.returned_player, impl.requested_float, false);
            }
            return 1;
        }
        return 0;
    }
    static int dispatch(lua_State* state) noexcept {
        if (!lua_checkstack(state, 16)) return luaL_error(state, "E-mote Lua stack allocation failed");
        Impl* impl = nullptr;
        bool claimed = false;
        char message[512]{};
        try {
            impl = &owner(state); impl->check(state); impl->busy = true; claimed = true; impl->clear_results();
            const int index = static_cast<int>(lua_tointeger(state, lua_upvalueindex(2)));
            auto& self = box(state, 1, *impl, Kind::proxy);
            auto& player = require_serica_api().resolve(self.player);
            if (index == 98) {
                if (lua_gettop(state) != 1) throw std::invalid_argument("__tostring requires exactly self");
                if (self.constant) throw std::invalid_argument("__tostring requires non-const Proxy userdata");
                if (!player.supports_description()) throw std::logic_error("E-mote backend does not support __tostring");
                impl->output = Output::string; impl->binary_text = true; impl->text = player.describe();
            } else {
                if (index < 0 || index >= 98) throw std::logic_error("invalid E-mote method binding");
                const auto& meta = require_serica_api().methods()[static_cast<std::size_t>(index)];
                const bool pair_getter=impl->bridge_extensions &&
                    ((meta.method==serica::EmoteMethod::getCoord && lua_gettop(state)==1) ||
                     (meta.method==serica::EmoteMethod::getOuterForce && lua_gettop(state)==2));
                if(!pair_getter && impl->bridge_extensions) {
                    unsigned minimum=meta.explicit_arguments;
                    switch(meta.method) {
                    case serica::EmoteMethod::stopTimeline: minimum=0;break;
                    case serica::EmoteMethod::playTimeline: minimum=1;break;
                    case serica::EmoteMethod::setCoord: minimum=2;break;
                    case serica::EmoteMethod::setVariable: minimum=2;break;
                    case serica::EmoteMethod::setVariableDiff: minimum=3;break;
                    case serica::EmoteMethod::setOuterForce: minimum=3;break;
                    case serica::EmoteMethod::setTimelineBlendRatio: minimum=2;break;
                    case serica::EmoteMethod::setScale:case serica::EmoteMethod::setRot:case serica::EmoteMethod::setColor:
                    case serica::EmoteMethod::setGrayscale:case serica::EmoteMethod::setOuterRot:
                    case serica::EmoteMethod::fadeInTimeline:case serica::EmoteMethod::fadeOutTimeline:minimum=1;break;
                    default:break;
                    }
                    if(lua_gettop(state)>=static_cast<int>(minimum)+1 &&
                       lua_gettop(state)<=static_cast<int>(meta.explicit_arguments)+1) {
                        if(!lua_checkstack(state,8))throw std::length_error("PSB default argument stack exceeded");
                        while(lua_gettop(state)<static_cast<int>(meta.explicit_arguments)+1) {
                            if(meta.method==serica::EmoteMethod::setTimelineBlendRatio && lua_gettop(state)==5)lua_pushboolean(state,0);
                            else if(meta.method==serica::EmoteMethod::stopTimeline) lua_pushliteral(state,"");
                            else lua_pushnumber(state,0);
                        }
                    }
                }
                if (!pair_getter && lua_gettop(state) != static_cast<int>(meta.explicit_arguments) + 1)
                    throw std::invalid_argument("E-mote method requires its exact argument count including self");
                if (self.constant && !meta.const_member) throw std::invalid_argument("E-mote method requires non-const Proxy userdata");
                if (!player.supports(meta.method))
                    throw std::logic_error(std::string("E-mote backend does not support ") + std::string(meta.lua_name));
                if(pair_getter) {
                    if(meta.method==serica::EmoteMethod::getCoord)player.getCoord(impl->pair_values[0],impl->pair_values[1]);
                    else player.getOuterForce(read<const char*>(state,2,*impl),impl->pair_values[0],impl->pair_values[1]);
                    impl->output=Output::pair;
                } else entries()[static_cast<std::size_t>(index)].prepare(state, *impl, player);
            }
            // All C++ member calls and native temporaries finish before Lua can allocate.
            for (auto& value : impl->argument_floats) value.reset();
        } catch (const std::exception& error) {
            std::snprintf(message, sizeof(message), "Selenis E-mote: %s", error.what());
        } catch (...) {
            std::snprintf(message, sizeof(message), "Selenis E-mote: backend failed");
        }
        if (message[0]) {
            if (claimed) { impl->clear_results(); impl->busy = false; }
            return luaL_error(state, "%s", message);
        }
        const int original_top = lua_gettop(state);
        lua_pushvalue(state, lua_upvalueindex(3)); // Preallocated protected publisher.
        lua_pushlightuserdata(state, impl);
        const int status = lua_pcall(state, 1, LUA_MULTRET, 0);
        impl->clear_results(); impl->busy = false;
        if (status) return lua_error(state);
        return lua_gettop(state) - original_top;
    }
    static void metatable(lua_State* state, const void* key_value, const char* visible_name) {
        lua_newtable(state);
        lua_pushcfunction(state, collect_box); lua_setfield(state, -2, "__gc");
        lua_pushstring(state, visible_name); lua_setfield(state, -2, "__metatable");
        lua_pushstring(state, visible_name); lua_setfield(state, -2, "__name");
        registry_store(state, key_value);
    }
    static int install(lua_State* state) {
        auto& impl = *static_cast<Impl*>(lua_touserdata(state, 1));
        registry_get(state, &owner_key);
        if (!lua_isnil(state, -1)) throw std::logic_error("E-mote Lua adapter is already installed in this state");
        lua_pop(state, 1);
        lua_newtable(state);
        lua_pushcfunction(state, collect_owner); lua_setfield(state, -2, "__gc");
        auto* data = new (lua_newuserdata(state, sizeof(Owner))) Owner{};
        lua_pushvalue(state, -2); lua_setmetatable(state, -2);
        data->context = new std::shared_ptr<Impl>(impl.shared_from_this());
        registry_store(state, &owner_key);
        lua_pop(state, 1); // owner metatable
        metatable(state, &proxy_key, "IEmotePlayer");
        metatable(state, &interface_key, "IEmotePlayer");
        metatable(state, &float_key, "float");
        registry_get(state, &interface_key);
        lua_newtable(state); lua_setfield(state, -2, "__index");
        lua_pop(state, 1);
        registry_get(state, &proxy_key);
        lua_pushvalue(state, -1); lua_setfield(state, -2, "__index");
        for (std::size_t index = 0; index <= 98; ++index) {
            registry_get(state, &owner_key);
            lua_pushinteger(state, static_cast<lua_Integer>(index));
            lua_pushcfunction(state, safe<publish>);
            lua_pushcclosure(state, dispatch, 3);
            const auto* name=index==98 ? "__tostring" : require_serica_api().methods()[index].lua_name.data();
            lua_setfield(state,-2,name);
            if(impl.bridge_extensions && index<98) {
                char alias[80]{};std::snprintf(alias,sizeof(alias),"%s",name);
                alias[0]=static_cast<char>(std::toupper(static_cast<unsigned char>(alias[0])));
                lua_getfield(state,-1,name);lua_setfield(state,-2,alias);
            }
        }
        if(impl.bridge_extensions) {
            lua_newtable(state);
            for(const auto& method:require_serica_api().methods()) {
                const auto* name=method.lua_name.data();char alias[80]{};
                std::snprintf(alias,sizeof(alias),"%s",name);alias[0]=static_cast<char>(std::toupper(static_cast<unsigned char>(alias[0])));
                lua_getfield(state,-2,name);lua_setfield(state,-2,name);
                lua_getfield(state,-2,alias);lua_setfield(state,-2,alias);
            }
            lua_setglobal(state,"EmoteLayer");
        }
        lua_pop(state, 1);
        lua_pushboolean(state, 0); registry_store(state, &publication_key);
        return 0;
    }
    static int push_requested(lua_State* state) {
        if (!lua_checkstack(state, 32)) throw std::bad_alloc();
        auto& impl = *static_cast<Impl*>(lua_touserdata(state, 1));
        if (impl.requested_kind != Kind::floating && impl.requested_player.empty()) lua_pushnil(state);
        else {
            if (impl.requested_kind != Kind::floating) require_serica_api().resolve(impl.requested_player);
            push_box(state, impl, impl.requested_kind, impl.requested_player, impl.requested_float, impl.requested_constant);
        }
        registry_store(state, &publication_key);
        return 0;
    }
    void push(lua_State* incoming, Kind kind, const serica::EmotePlayerHandle& player,
              const std::weak_ptr<float>& floating, bool constant) {
        check(incoming);
        if (kind == Kind::interface && !interface_registered)
            throw std::logic_error("IEmotePlayer interface class requires explicit registration");
        requested_kind = kind; requested_player = player; requested_float = floating; requested_constant = constant;
        busy = true;
        const int status = lua_cpcall(incoming, safe<push_requested>, this);
        busy = false; requested_player = {}; requested_float.reset();
        if (status) {
            char message[512]{}; std::snprintf(message, sizeof(message), "%s", error_text(incoming));
            lua_pop(incoming, 1); throw std::runtime_error(message);
        }
        // push_requested reserved32 under protection. In the pinned Lua5.1
        // normal stack configuration, GC shrinking keeps at least2*used slots or the
        // minimum stack. Updating this caller frame by4 cannot allocate here.
        // No user Lua runs between this adjustment and the raw registry moves.
        if (!lua_checkstack(incoming, 4)) throw std::bad_alloc();
        registry_get(incoming, &publication_key);
        lua_pushboolean(incoming, 0); registry_store(incoming, &publication_key);
    }
};
LuaEmotePlayer::LuaEmotePlayer() : impl_(std::make_shared<Impl>()) {}
LuaEmotePlayer::~LuaEmotePlayer() { impl_->retired = true; }
void LuaEmotePlayer::install(lua_State* state, bool bridge_extensions) {
    impl_->bridge_extensions=bridge_extensions;
    if (!state) throw std::invalid_argument("E-mote Lua state is null");
    if (impl_->thread != std::this_thread::get_id() || impl_->alive || impl_->retired)
        throw std::logic_error("E-mote Lua adapter installation is one-shot on its construction thread");
    impl_->state = state;
    const int status = lua_cpcall(state, Impl::safe<Impl::install>, impl_.get());
    if (status) {
        impl_->retired = true;
        char message[512]{}; std::snprintf(message, sizeof(message), "%s", error_text(state));
        lua_pop(state, 1); throw std::runtime_error(message);
    }
    impl_->alive = true;
}
void LuaEmotePlayer::push_proxy(lua_State* state, const serica::EmotePlayerHandle& player, bool constant) {
    impl_->push(state, Impl::Kind::proxy, player, {}, constant);
}
void LuaEmotePlayer::register_interface_results(lua_State* state) {
    impl_->check(state); impl_->interface_registered = true;
}
void LuaEmotePlayer::push_interface(lua_State* state, const serica::EmotePlayerHandle& player, bool constant) {
    impl_->push(state, Impl::Kind::interface, player, {}, constant);
}
void LuaEmotePlayer::push_float_reference(lua_State* state, const std::shared_ptr<float>& value) {
    if (!value) throw std::invalid_argument("float reference owner is empty");
    impl_->push(state, Impl::Kind::floating, {}, value, false);
}
} // namespace selenis
