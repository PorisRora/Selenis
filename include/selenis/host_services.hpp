// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <thread>

namespace selenis {

struct HttpLuaResult {
    bool success = true;
    std::string error;
};

struct HttpResponse {
    int status_code = 200;
    bool keep_alive = false;
    std::string body;
};

struct HttpDispatchResult {
    bool lua_loaded = false;
    bool lua_called = false;
    bool call_succeeded = false;
};

struct HttpResponseLimits {
    std::size_t response_bytes = 8U * 1024U * 1024U;
    std::size_t source_bytes = 8U * 1024U * 1024U;
    std::size_t function_bytes = 1024;
};

// This service consumes explicit host requests, not sockets or HTTP wire data.
// Lua adapters must protect all Lua calls before returning to these callbacks.
class HttpResponseService {
public:
    using Loader = std::function<HttpLuaResult(std::string_view)>;
    using Caller = std::function<HttpLuaResult(std::string_view)>;
    using Consumer = std::function<void(const HttpResponse&)>;

    explicit HttpResponseService(HttpResponseLimits limits = {});
    HttpResponseService(const HttpResponseService&) = delete;
    HttpResponseService& operator=(const HttpResponseService&) = delete;
    HttpResponseService(HttpResponseService&&) = delete;
    HttpResponseService& operator=(HttpResponseService&&) = delete;

    void set_response(std::string_view bytes);
    std::string copy_response() const;
    HttpDispatchResult dispatch_lua_post(std::string_view source,
                                         std::string_view function,
                                         const Loader& load,
                                         const Caller& call,
                                         const Consumer& consume);

private:
    void require_owner() const;
    HttpResponseLimits limits_;
    std::thread::id owner_;
    std::string response_;
    bool active_ = false;
};

} // namespace selenis
