// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/lua_resource_io.hpp"
#include "selenis/magic_paths.hpp"
extern "C" {
#include <lua.h>
#include <lauxlib.h>
}
#include <cmath>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <stdexcept>
#include <thread>
#include <utility>

namespace selenis {
struct LuaResourceIo::Impl {
    struct File {
        std::string snapshot;
        std::size_t cursor = 0;
        std::unique_ptr<IsolatedFileStore::File> scratch;
        std::string_view bytes() const { return scratch ? scratch->bytes() : std::string_view(snapshot); }
        std::size_t position() const { return scratch ? scratch->position() : cursor; }
        void position(std::size_t next) {
            if (scratch) scratch->seek(IsolatedFileStore::Origin::set, static_cast<std::int64_t>(next));
            else cursor = next;
        }
    };
    struct Owner { std::shared_ptr<Impl>* retained = nullptr; };
    struct Handle { Impl* owner = nullptr; std::uint64_t token = 0; };

    ReadCallback read;
    std::shared_ptr<IsolatedFileStore> writable;
    std::optional<SaveDataPath> save_data_path;
    ResourceLimits limits;
    std::thread::id thread = std::this_thread::get_id();
    std::map<std::uint64_t, File> files;
    std::size_t total = 0;
    std::uint64_t last_token = 0;
    const void* file_metatable = nullptr;
    bool installed = false;
    bool retired = false;
    bool reading = false;
    bool publishing = false;
    const char* result_data = nullptr;
    std::size_t result_size = 0;
    std::string write_buffer;

    Impl(ReadCallback callback, ResourceLimits budget, std::shared_ptr<IsolatedFileStore> store,
         std::optional<SaveDataPath> directory)
        : read(std::move(callback)), writable(std::move(store)), save_data_path(std::move(directory)), limits(budget) {
        if (!read) throw std::invalid_argument("resource IO requires a read callback");
        if (!limits.max_file_bytes || limits.max_file_bytes > maximum_script_bytes
            || !limits.max_total_bytes || limits.max_total_bytes > 64 * 1024 * 1024
            || !limits.max_files || limits.max_files > capacity::resource_files)
            throw std::invalid_argument("resource IO limits exceed the project resource bounds");
        if (writable && (writable->limits().max_file_bytes > limits.max_file_bytes
            || writable->limits().max_total_bytes > limits.max_total_bytes
            || writable->limits().max_files > limits.max_files))
            throw std::invalid_argument("isolated store limits must fit the Lua IO limits");
    }
    void check_thread() const {
        if (thread != std::this_thread::get_id())
            throw std::logic_error("resource IO belongs to its construction thread");
    }
    void retire() noexcept {
        retired = true;
        files.clear(); total = 0; read = {}; writable.reset(); write_buffer.clear();
    }
    void release(std::uint64_t token) noexcept {
        const auto found = files.find(token);
        if (found == files.end()) return;
        total -= found->second.snapshot.size();
        files.erase(found);
    }
    template<int (*Function)(lua_State*)>
    static int safe(lua_State* state) noexcept {
        char message[512]{};
        try { return Function(state); }
        catch (const std::exception& error) {
            std::snprintf(message, sizeof(message), "Selenis resource IO: %s", error.what());
        }
        catch (...) {
            std::snprintf(message, sizeof(message), "Selenis resource IO: callback failed");
        }
        return luaL_error(state, "%s", message);
    }
    static Impl& context(lua_State* state) {
        auto* owner = static_cast<Owner*>(lua_touserdata(state, lua_upvalueindex(1)));
        if (!owner || !owner->retained)
            throw std::logic_error("resource IO owner is unavailable");
        auto& impl = **owner->retained;
        impl.check_thread();
        if (impl.retired) throw std::logic_error("resource IO owner is retired");
        if (impl.reading || impl.publishing)
            throw std::logic_error("resource IO callback reentry is unsupported");
        return impl;
    }
    static void arity(lua_State* state, int minimum, int maximum) {
        if (lua_gettop(state) < minimum || lua_gettop(state) > maximum)
            throw std::invalid_argument("unsupported argument count");
    }
    static std::string_view string(lua_State* state, int index) {
        if (lua_type(state, index) != LUA_TSTRING)
            throw std::invalid_argument("expected a string");
        std::size_t length = 0;
        const char* value = lua_tolstring(state, index, &length);
        return {value, length};
    }
    static Handle* handle(lua_State* state, Impl& impl, int index) {
        if (lua_type(state, index) != LUA_TUSERDATA || lua_objlen(state, index) != sizeof(Handle)
            || !lua_getmetatable(state, index)) return nullptr;
        const bool matches = lua_topointer(state, -1) == impl.file_metatable;
        lua_pop(state, 1);
        if (!matches) return nullptr;
        auto* value = static_cast<Handle*>(lua_touserdata(state, index));
        return value->owner == &impl ? value : nullptr;
    }
    static Handle& checked_handle(lua_State* state, Impl& impl) {
        auto* value = handle(state, impl, 1);
        if (!value) throw std::invalid_argument("expected a resource file from this owner");
        if (!impl.files.count(value->token)) throw std::logic_error("resource file is closed");
        return *value;
    }
    static int open(lua_State* state) {
        auto& impl = context(state);
        arity(state, 1, 2);
        const auto input = string(state, 1);
        const auto mode = lua_gettop(state) == 1 || lua_isnil(state, 2)
            ? std::string_view("r") : string(state, 2);
        using Mode = IsolatedFileStore::Mode;
        // Explicit accepted modes avoid libc-dependent suffix parsing/coercion.
        static constexpr struct { std::string_view name; Mode mode; } modes[] = {
            {"r", Mode::read}, {"rt", Mode::read}, {"rb", Mode::read},
            {"w", Mode::write}, {"wt", Mode::write}, {"wb", Mode::write},
            {"a", Mode::append}, {"at", Mode::append}, {"ab", Mode::append},
            {"r+", Mode::read_update}, {"rt+", Mode::read_update}, {"r+t", Mode::read_update},
            {"rb+", Mode::read_update}, {"r+b", Mode::read_update},
            {"w+", Mode::write_update}, {"wt+", Mode::write_update}, {"w+t", Mode::write_update},
            {"wb+", Mode::write_update}, {"w+b", Mode::write_update},
            {"a+", Mode::append_update}, {"at+", Mode::append_update}, {"a+t", Mode::append_update},
            {"ab+", Mode::append_update}, {"a+b", Mode::append_update}
        };
        const auto found_mode = std::find_if(std::begin(modes), std::end(modes),
            [mode](const auto& candidate) { return candidate.name == mode; });
        if (found_mode == std::end(modes)) throw std::invalid_argument("unsupported resource IO mode");
        const auto operation = found_mode->mode;
        if (operation != Mode::read && !impl.writable)
            throw std::invalid_argument("writable modes require an explicit isolated store");
        // Reuse existing path syntax, while the embedding callback resolves its own aliases.
        const auto mapped_input = [&] {
            return impl.save_data_path ? impl.save_data_path->map_script_file(input) : std::nullopt;
        };
        {
            const auto mapped = mapped_input();
            const auto path = mapped ? std::string_view(*mapped) : input;
            const MagicPaths syntax;
            (void)syntax.resolve(path);
            if (impl.writable && operation != Mode::read) (void)IsolatedFileStore::key(path);
        }
        if (impl.files.size() >= impl.limits.max_files)
            throw std::length_error("open resource file count budget exceeded");
        if (impl.last_token == std::numeric_limits<std::uint64_t>::max())
            throw std::length_error("resource file tokens exhausted");

        auto* value = static_cast<Handle*>(lua_newuserdata(state, sizeof(Handle)));
        *value = Handle{&impl, 0};
        lua_pushvalue(state, lua_upvalueindex(2));
        lua_setmetatable(state, -2);
        // User finalizers may open files during lua_newuserdata's GC step.
        if (impl.files.size() >= impl.limits.max_files)
            throw std::length_error("open resource file count budget exceeded");
        if (impl.last_token == std::numeric_limits<std::uint64_t>::max())
            throw std::length_error("resource file tokens exhausted");
        bool missing = false;
        const auto token = impl.last_token + 1;
        // Allocate the bookkeeping before any truncating/provider operation.
        auto registration = impl.files.emplace(token, File{}).first;
        // No Lua calls while the callback result or other owned locals are alive.
        impl.reading = true;
        try {
            const auto mapped = mapped_input();
            const auto path = mapped ? std::string_view(*mapped) : input;
            const bool scratch_path = impl.writable && path.front() != ':';
            const bool in_scratch = scratch_path && impl.writable->contains(path);
            const bool truncating = operation == Mode::write || operation == Mode::write_update;
            if (scratch_path && (mapped || operation != Mode::read || in_scratch)) {
                std::optional<std::string> seed;
                if (!mapped && !in_scratch && !truncating) seed = impl.read(path);
                registration->second.scratch = impl.writable->open(path, operation, std::move(seed),
                    impl.limits.max_total_bytes - impl.total);
                missing = !registration->second.scratch;
            } else {
                auto bytes = impl.read(path);
                if (!bytes) missing = true;
                else {
                if (bytes->size() > impl.limits.max_file_bytes)
                    throw std::length_error("resource file byte budget exceeded");
                const auto store_bytes = impl.writable ? impl.writable->owned_bytes() : 0;
                if (store_bytes > impl.limits.max_total_bytes - impl.total
                    || bytes->size() > impl.limits.max_total_bytes - impl.total - store_bytes)
                    throw std::length_error("open resource total byte budget exceeded");
                registration->second.snapshot = std::move(*bytes);
                impl.total += registration->second.snapshot.size();
                }
            }
            if (!missing) {
                impl.last_token = token;
                value->token = token;
            }
            impl.reading = false;
        } catch (...) { impl.files.erase(registration); impl.reading = false; throw; }
        if (missing) {
            impl.files.erase(registration);
            lua_pushnil(state);
            lua_pushliteral(state, "resource is not present in the explicit mount");
            return 2;
        }
        return 1;
    }
    static int push_read_result(lua_State* state) {
        auto* impl = static_cast<Impl*>(lua_touserdata(state, 1));
        lua_pushlstring(state, impl->result_data, impl->result_size);
        return 1;
    }
    static int file_read(lua_State* state) {
        auto& impl = context(state);
        arity(state, 1, 2);
        const auto& value = checked_handle(state, impl);
        auto& file = impl.files.find(value.token)->second;
        const auto bytes = file.bytes();
        const auto begin = file.position();
        const auto remaining = begin >= bytes.size() ? 0 : bytes.size() - begin;
        std::size_t size = 0, next = begin;
        bool eof = false;
        if (lua_gettop(state) == 2 && lua_type(state, 2) == LUA_TNUMBER) {
            const auto number = lua_tonumber(state, 2);
            if (!std::isfinite(number) || number < 0 || std::floor(number) != number
                || number > static_cast<lua_Number>(impl.limits.max_file_bytes))
                throw std::invalid_argument("read count must be a bounded nonnegative integer");
            const auto count = static_cast<std::size_t>(number);
            size = count < remaining ? count : remaining;
            next = begin + size;
            eof = remaining == 0;
        } else {
            const auto format = lua_gettop(state) == 1 ? std::string_view("*l") : string(state, 2);
            if (format == "*a" || format == "*all") { size = remaining; next = begin + remaining; }
            else if (format == "*l") {
                eof = remaining == 0;
                if (!eof) {
                    const auto newline = bytes.find('\n', begin);
                    const auto end = newline == std::string::npos ? bytes.size() : newline;
                    size = end - begin;
                    next = newline == std::string::npos ? end : end + 1;
                }
            } else throw std::invalid_argument("unsupported read format; use *a, *all, *l or a count");
        }
        if (eof) { lua_pushnil(state); return 1; }
        // Protect both longjmp and finalizer reentry while Lua copies owned bytes.
        impl.result_data = bytes.data() + std::min(begin, bytes.size());
        impl.result_size = size;
        lua_pushvalue(state, lua_upvalueindex(2));
        lua_pushlightuserdata(state, &impl);
        impl.publishing = true;
        const int status = lua_pcall(state, 1, 1, 0);
        impl.publishing = false;
        impl.result_data = nullptr; impl.result_size = 0;
        if (status) return lua_error(state);
        file.position(next);
        return 1;
    }
    static int seek(lua_State* state) {
        auto& impl = context(state);
        arity(state, 1, 3);
        auto& file = impl.files.find(checked_handle(state, impl).token)->second;
        const auto origin = lua_gettop(state) < 2 || lua_isnil(state, 2)
            ? std::string_view("cur") : string(state, 2);
        const auto bytes = file.scratch ? std::string_view{} : std::string_view(file.snapshot);
        std::int64_t offset = 0;
        if (lua_gettop(state) == 3 && !lua_isnil(state, 3)) {
            if (lua_type(state, 3) != LUA_TNUMBER) throw std::invalid_argument("seek offset must be a number");
            const auto number = lua_tonumber(state, 3);
            if (!std::isfinite(number) || std::floor(number) != number
                || number < -static_cast<lua_Number>(impl.limits.max_file_bytes)
                || number > static_cast<lua_Number>(impl.limits.max_file_bytes))
                throw std::invalid_argument("seek offset must be a bounded integer");
            offset = static_cast<std::int64_t>(number);
        }
        using Origin = IsolatedFileStore::Origin;
        const auto kind = origin == "set" ? Origin::set : origin == "cur" ? Origin::current
            : origin == "end" ? Origin::end : throw std::invalid_argument("unsupported seek origin");
        std::size_t next = 0;
        if (file.scratch) next = file.scratch->seek(kind, offset);
        else {
            const auto base = kind == Origin::set ? 0 : kind == Origin::current ? file.cursor : bytes.size();
            if (offset < -static_cast<std::int64_t>(base)
                || offset > static_cast<std::int64_t>(impl.limits.max_file_bytes - base))
                throw std::invalid_argument("seek exceeds resource file bounds");
            next = static_cast<std::size_t>(static_cast<std::int64_t>(base) + offset);
            file.cursor = next;
        }
        lua_pushnumber(state, static_cast<lua_Number>(next));
        return 1;
    }
    static int write(lua_State* state) {
        auto& impl = context(state);
        arity(state, 1, 257);
        auto& file = impl.files.find(checked_handle(state, impl).token)->second;
        if (!file.scratch || !file.scratch->writable())
            throw std::logic_error("resource file is not writable");
        impl.write_buffer.clear();
        try {
            for (int index = 2; index <= lua_gettop(state); ++index) {
                std::string_view part;
                char number[128]{};
                if (lua_type(state, index) == LUA_TNUMBER) {
                    const auto value = lua_tonumber(state, index);
                    if (!std::isfinite(value)) throw std::invalid_argument("write number must be finite");
                    const int count = std::snprintf(number, sizeof(number), LUA_NUMBER_FMT, value);
                    if (count < 0 || static_cast<std::size_t>(count) >= sizeof(number))
                        throw std::invalid_argument("write number conversion failed");
                    part = std::string_view(number, static_cast<std::size_t>(count));
                } else part = string(state, index);
                if (part.size() > impl.limits.max_file_bytes - impl.write_buffer.size())
                    throw std::length_error("write arguments exceed file byte budget");
                impl.write_buffer.append(part.data(), part.size());
            }
            file.scratch->write(impl.write_buffer, impl.limits.max_total_bytes - impl.total);
        } catch (...) { impl.write_buffer.clear(); throw; }
        impl.write_buffer.clear();
        lua_pushboolean(state, 1);
        return 1;
    }
    static int flush(lua_State* state) {
        auto& impl = context(state);
        arity(state, 1, 1);
        auto& file = impl.files.find(checked_handle(state, impl).token)->second;
        if (!file.scratch) throw std::logic_error("readonly resource snapshots cannot be flushed");
        file.scratch->flush();
        lua_pushboolean(state, 1);
        return 1;
    }
    static int close(lua_State* state) {
        auto& impl = context(state);
        arity(state, 1, 1);
        const auto token = checked_handle(state, impl).token;
        auto& file = impl.files.find(token)->second;
        if (file.scratch) file.scratch->close();
        impl.release(token);
        lua_pushboolean(state, 1);
        return 1;
    }
    static int type(lua_State* state) {
        auto& impl = context(state);
        arity(state, 1, 1);
        const auto* value = handle(state, impl, 1);
        if (!value) lua_pushnil(state);
        else lua_pushstring(state, impl.files.count(value->token) ? "file" : "closed file");
        return 1;
    }
    static int file_gc(lua_State* state) noexcept {
        auto* owner = static_cast<Owner*>(lua_touserdata(state, lua_upvalueindex(1)));
        if (!owner || !owner->retained) return 0;
        auto& impl = **owner->retained;
        auto* value = handle(state, impl, 1);
        if (value) { impl.release(value->token); value->token = 0; }
        return 0;
    }
    static int owner_gc(lua_State* state) noexcept {
        auto* owner = static_cast<Owner*>(lua_touserdata(state, 1));
        if (owner && owner->retained) {
            (**owner->retained).retire();
            delete owner->retained;
            owner->retained = nullptr;
        }
        return 0;
    }
    static void method(lua_State* state, int table, int owner,
                       const char* name, lua_CFunction function) {
        lua_pushvalue(state, owner);
        lua_pushcclosure(state, function, 1);
        lua_setfield(state, table, name);
    }
    static int install_entry(lua_State* state) {
        auto* service = static_cast<LuaResourceIo*>(lua_touserdata(state, 1));
        auto& impl = *service->impl_;
        lua_pushliteral(state, "io");
        lua_rawget(state, LUA_GLOBALSINDEX);
        if (!lua_isnil(state, -1)) throw std::logic_error("an io global already exists");
        lua_pop(state, 1);

        lua_createtable(state, 0, 5);
        const int owner_metatable = lua_gettop(state);
        lua_pushcfunction(state, owner_gc);
        lua_setfield(state, owner_metatable, "__gc");
        lua_pushliteral(state, "protected resource IO owner");
        lua_setfield(state, owner_metatable, "__metatable");
        auto* retained = static_cast<Owner*>(lua_newuserdata(state, sizeof(Owner)));
        *retained = Owner{};
        const int owner = lua_gettop(state);
        lua_pushvalue(state, owner_metatable);
        lua_setmetatable(state, owner);
        retained->retained = new std::shared_ptr<Impl>(service->impl_);

        lua_pushcfunction(state, push_read_result);
        const int result_function = lua_gettop(state);

        lua_createtable(state, 0, 3);
        const int file_metatable = lua_gettop(state);
        impl.file_metatable = lua_topointer(state, file_metatable);
        method(state, file_metatable, owner, "__gc", file_gc);
        lua_createtable(state, 0, 2);
        const int file_methods = lua_gettop(state);
        lua_pushvalue(state, owner);
        lua_pushvalue(state, result_function);
        lua_pushcclosure(state, safe<file_read>, 2);
        lua_setfield(state, file_methods, "read");
        method(state, file_methods, owner, "close", safe<close>);
        method(state, file_methods, owner, "seek", safe<seek>);
        if (impl.writable) {
            method(state, file_methods, owner, "write", safe<write>);
            method(state, file_methods, owner, "flush", safe<flush>);
        }
        // Keep the actual metatable and its finalizer out of ordinary file lookup.
        lua_setfield(state, file_metatable, "__index");
        lua_pushliteral(state, "protected resource file");
        lua_setfield(state, file_metatable, "__metatable");

        lua_createtable(state, 0, 3);
        const int io = lua_gettop(state);
        lua_pushvalue(state, owner);
        lua_pushvalue(state, file_metatable);
        lua_pushcclosure(state, safe<open>, 2);
        lua_setfield(state, io, "open");
        method(state, io, owner, "close", safe<close>);
        method(state, io, owner, "type", safe<type>);
        lua_pushliteral(state, "io");
        lua_pushvalue(state, io);
        lua_rawset(state, LUA_GLOBALSINDEX);
        impl.installed = true;
        return 0;
    }
};

LuaResourceIo::LuaResourceIo(ReadCallback read, ResourceLimits limits,
                             std::shared_ptr<IsolatedFileStore> writable, std::optional<SaveDataPath> save_data_path)
    : impl_(std::make_shared<Impl>(std::move(read), limits, std::move(writable), std::move(save_data_path))) {}
LuaResourceIo::~LuaResourceIo() { impl_->retire(); }
void LuaResourceIo::install(lua_State* state) {
    impl_->check_thread();
    if (!state || impl_->installed || impl_->retired)
        throw std::logic_error("resource IO requires a live owner and one explicit installation");
    const int top = lua_gettop(state);
    const int status = lua_cpcall(state, Impl::safe<Impl::install_entry>, this);
    if (status) {
        char message[512]{};
        const char* error = lua_tostring(state, -1);
        std::snprintf(message, sizeof(message), "%s", error ? error : "resource IO installation failed");
        lua_settop(state, top);
        impl_->retire();
        throw std::runtime_error(message);
    }
    lua_settop(state, top);
}
std::size_t LuaResourceIo::open_file_count() const { impl_->check_thread(); return impl_->files.size(); }
std::size_t LuaResourceIo::owned_bytes() const {
    impl_->check_thread();
    return impl_->total + (impl_->writable ? impl_->writable->owned_bytes() : 0);
}
}
