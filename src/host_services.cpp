// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/host_services.hpp"

#include <stdexcept>

namespace selenis {
namespace {
std::string_view c_string_prefix(std::string_view bytes) {
    const auto zero = bytes.find('\0');
    return zero == std::string_view::npos ? bytes : bytes.substr(0, zero);
}

std::string bounded_copy(std::string_view bytes, std::size_t limit, const char* message) {
    bytes = c_string_prefix(bytes);
    if (bytes.size() > limit) throw std::length_error(message);
    return std::string(bytes);
}

struct ActiveRequest {
    explicit ActiveRequest(bool& active) : active_(active) { active_ = true; }
    ~ActiveRequest() { active_ = false; }
    bool& active_;
};
} // namespace

HttpResponseService::HttpResponseService(HttpResponseLimits limits)
    : limits_(limits), owner_(std::this_thread::get_id()) {
    if (!limits.response_bytes || limits.response_bytes > 8U * 1024U * 1024U
        || !limits.source_bytes || limits.source_bytes > 8U * 1024U * 1024U
        || !limits.function_bytes || limits.function_bytes > 1024)
        throw std::invalid_argument("HTTP response limits must be positive and within project maxima");
}

void HttpResponseService::require_owner() const {
    if (std::this_thread::get_id() != owner_)
        throw std::logic_error("HTTP response service requires its construction thread");
}

void HttpResponseService::set_response(std::string_view bytes) {
    require_owner();
    auto owned = bounded_copy(bytes, limits_.response_bytes, "HTTP response exceeds its budget");
    response_.swap(owned);
}

std::string HttpResponseService::copy_response() const {
    require_owner();
    return response_;
}

HttpDispatchResult HttpResponseService::dispatch_lua_post(
        std::string_view source, std::string_view function,
        const Loader& load, const Caller& call, const Consumer& consume) {
    require_owner();
    if (active_) throw std::logic_error("HTTP response dispatch cannot reenter");
    if (!load || !call || !consume)
        throw std::invalid_argument("HTTP response dispatch requires actual callbacks");
    const auto owned_source = bounded_copy(source, limits_.source_bytes,
                                          "HTTP Lua source exceeds its budget");
    const auto owned_function = bounded_copy(function, limits_.function_bytes,
                                            "HTTP Lua function exceeds its budget");
    ActiveRequest request(active_);
    HttpDispatchResult result;
    const auto loaded = load(owned_source);
    if (loaded.success) {
        result.lua_loaded = true;
        response_.clear();
        result.lua_called = true;
        const auto called = call(owned_function);
        result.call_succeeded = called.success;
        if (!called.success) set_response(called.error);
    } else {
        set_response(loaded.error);
    }

    // Providers may update live state while consuming this immutable snapshot.
    const HttpResponse response{200, false, response_};
    consume(response);
    return result;
}

} // namespace selenis
