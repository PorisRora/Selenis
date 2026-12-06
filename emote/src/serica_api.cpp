// SPDX-License-Identifier: GPL-3.0-or-later
#include "serica_api.hpp"
#include "selenis/serica_feature.hpp"
#include <mutex>
#include <stdexcept>
#include <string>
#ifdef __ANDROID__
#include <cstdlib>
#include <dlfcn.h>
#include <limits.h>
#endif

namespace selenis {
#ifdef __ANDROID__
namespace {
constexpr std::size_t max_serica_path_bytes = 4096;

enum class SericaPathMode { automatic, explicit_path, disabled };

struct ModuleState {
    std::mutex mutex;
    bool attempted = false;
    SericaPathMode mode = SericaPathMode::automatic;
    std::string explicit_path;
    std::string loaded_path;
    std::string loaded_canonical;
    const serica::RuntimeApiV1* api = nullptr;
    const char* status = "missing";

    enum class OpenResult { loaded, missing, incompatible };

    static std::string canonicalize_path(const char* path) noexcept {
        if (!path || !path[0]) return {};
        try {
            char resolved[PATH_MAX];
            if (realpath(path, resolved)) return std::string(resolved);
            return std::string(path);
        } catch (...) {
            return {};
        }
    }

    OpenResult try_open(const char* target) noexcept {
        if (!target || !target[0]) return OpenResult::missing;
        // Keep a successful load mapped while handles, backing textures or exceptions may outlive a game.
        auto* handle = dlopen(target, RTLD_NOW | RTLD_LOCAL);
        if (!handle) return OpenResult::missing;
        auto query = reinterpret_cast<decltype(&serica_query_runtime_api)>(dlsym(handle, "serica_query_runtime_api"));
        auto table = query ? query(serica::runtime_abi_v1) : nullptr;
        if (table && table->version == serica::runtime_abi_v1 && table->size >= sizeof(*table) &&
            table->read_model && table->has_base_motion && table->make_producer && table->capture &&
            table->restore && table->supports && table->methods && table->borrow && table->resolve) {
            api = table;
            status = "loaded";
            try {
                loaded_path = target;
                Dl_info info{};
                const char* actual = (dladdr(reinterpret_cast<const void*>(query), &info) && info.dli_fname && info.dli_fname[0])
                                         ? info.dli_fname
                                         : target;
                loaded_canonical = canonicalize_path(actual);
            } catch (...) {}
            return OpenResult::loaded;
        }
        dlclose(handle);
        return OpenResult::incompatible;
    }

    static std::string sibling_serica_path() noexcept {
        try {
            Dl_info info{};
            if (!dladdr(reinterpret_cast<const void*>(&optional_serica_api), &info) || !info.dli_fname || !info.dli_fname[0]) {
                return {};
            }
            const std::string_view self_path(info.dli_fname);
            const auto slash = self_path.find_last_of('/');
            if (slash == std::string_view::npos || slash == 0) return {};
            std::string path(self_path.substr(0, slash + 1));
            path += "libserica.so";
            return path;
        } catch (...) {
            return {};
        }
    }

    void ensure_loaded_locked() noexcept {
        if (attempted) return;
        attempted = true;
        status = "missing";
        if (mode == SericaPathMode::disabled) {
            status = "disabled";
            return;
        }
        if (mode == SericaPathMode::explicit_path) {
            const auto res = try_open(explicit_path.c_str());
            if (res == OpenResult::incompatible) status = "incompatible";
            return;
        }
        // Automatic mode: probe sibling libserica.so first, then fall back to the default
        // linker namespace even if the sibling was missing or ABI-incompatible.
        bool saw_incompatible = false;
        const auto sibling = sibling_serica_path();
        if (!sibling.empty()) {
            const auto res = try_open(sibling.c_str());
            if (res == OpenResult::loaded) return;
            if (res == OpenResult::incompatible) saw_incompatible = true;
        }
        const auto fallback = try_open("libserica.so");
        if (fallback == OpenResult::loaded) return;
        if (fallback == OpenResult::incompatible || saw_incompatible) status = "incompatible";
    }
};

ModuleState& module_state() noexcept {
    static ModuleState state;
    return state;
}
} // namespace

bool configure_serica_library_path(std::string_view path) noexcept {
    if (path.size() > max_serica_path_bytes || path.find('\0') != std::string_view::npos) return false;
    if (!path.empty() && path.front() != '/') return false;
    try {
        // Materialize copy before acquiring state lock so OOM leaves existing state untouched.
        std::string next_path(path.data(), path.size());
        auto& state = module_state();
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.api != nullptr) {
            // Idempotent when host re-asserts the exact already-loaded path (or symlink to it); otherwise reject.
            if (next_path.empty()) return false;
            if (state.loaded_path == next_path) return true;
            const auto next_canonical = ModuleState::canonicalize_path(next_path.c_str());
            return !state.loaded_canonical.empty() && !next_canonical.empty() &&
                   state.loaded_canonical == next_canonical;
        }
        if (next_path.empty()) {
            state.mode = SericaPathMode::disabled;
            state.explicit_path.clear();
            state.attempted = false;
            state.status = "disabled";
        } else {
            state.mode = SericaPathMode::explicit_path;
            state.explicit_path = std::move(next_path);
            state.attempted = false;
            state.status = "configured";
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool reset_serica_library_path() noexcept {
    auto& state = module_state();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.api != nullptr) return state.mode == SericaPathMode::automatic;
    state.mode = SericaPathMode::automatic;
    state.explicit_path.clear();
    state.attempted = false;
    state.status = "missing";
    return true;
}

const serica::RuntimeApiV1* optional_serica_api() noexcept {
    auto& state = module_state();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.ensure_loaded_locked();
    return state.api;
}

bool serica_explicitly_disabled() noexcept {
    auto& state = module_state();
    std::lock_guard<std::mutex> lock(state.mutex);
    return state.mode == SericaPathMode::disabled;
}

const char* serica_provider_status() noexcept {
    auto& state = module_state();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.ensure_loaded_locked();
    return state.status;
}
#else
bool serica_explicitly_disabled() noexcept { return false; }
bool configure_serica_library_path(std::string_view) noexcept { return false; }
bool reset_serica_library_path() noexcept { return false; }
const serica::RuntimeApiV1* optional_serica_api() noexcept { return serica_query_runtime_api(serica::runtime_abi_v1); }
const char* serica_provider_status() noexcept { return "linked"; }
#endif
bool serica_available() noexcept { return optional_serica_api() != nullptr; }
const serica::RuntimeApiV1& require_serica_api() {
    if (const auto* api = optional_serica_api()) return *api;
    throw std::runtime_error("Serica is unavailable");
}
}
