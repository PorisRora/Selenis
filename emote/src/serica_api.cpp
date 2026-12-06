// SPDX-License-Identifier: GPL-3.0-or-later
#include "serica_api.hpp"
#include "selenis/serica_feature.hpp"
#include <stdexcept>
#ifdef __ANDROID__
#include <dlfcn.h>
#endif

namespace selenis {
#ifdef __ANDROID__
namespace {
struct Module {
    const serica::RuntimeApiV1* api = nullptr;
    const char* status = "missing";
    Module() noexcept {
        // Fixed SONAME in the app's native library namespace. Keep a successful
        // load mapped while handles, backing textures or exceptions may outlive a game.
        auto* handle = dlopen("libserica.so", RTLD_NOW | RTLD_LOCAL);
        if (!handle) return;
        auto query = reinterpret_cast<decltype(&serica_query_runtime_api)>(dlsym(handle, "serica_query_runtime_api"));
        auto table = query ? query(serica::runtime_abi_v1) : nullptr;
        if (table && table->version == serica::runtime_abi_v1 && table->size >= sizeof(*table) &&
            table->read_model && table->has_base_motion && table->make_producer && table->capture &&
            table->restore && table->supports && table->methods && table->borrow && table->resolve) {
            api = table;
            status = "loaded";
        } else {
            dlclose(handle);
            status = "incompatible";
        }
    }
};
const Module& module() noexcept { static const Module value; return value; }
}
const serica::RuntimeApiV1* optional_serica_api() noexcept { return module().api; }
const char* serica_provider_status() noexcept { return module().status; }
#else
const serica::RuntimeApiV1* optional_serica_api() noexcept { return serica_query_runtime_api(serica::runtime_abi_v1); }
const char* serica_provider_status() noexcept { return "linked"; }
#endif
bool serica_available() noexcept { return optional_serica_api() != nullptr; }
const serica::RuntimeApiV1& require_serica_api() {
    if (const auto* api = optional_serica_api()) return *api;
    throw std::runtime_error("Serica is unavailable");
}
}
