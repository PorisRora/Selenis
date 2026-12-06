// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include "key_events.hpp"
#include <cstdint>
#include <map>
#include <optional>
#include <thread>

namespace selenis {
enum class WindowAction : std::int32_t { close = 0, maximize = 1, minimize = 2 };
enum class WindowNotificationProfile { none, windows_x64_rev3139 };
enum class WindowNotificationResult { consumed, pass_through, unsupported };
struct WindowEventSnapshot {
    std::optional<ScriptTag> default_block;
    std::map<std::int32_t, ScriptTag> keyed;
};

// Shared owning registration; notification admission and state publication belong
// to Runtime. This registry neither listens to OS messages nor executes Lua.
class OwnedWindowEvents final {
public:
    static constexpr std::size_t maximum_entries = 1024;
    static constexpr std::size_t maximum_bytes = 4 * 1024 * 1024;
    OwnedWindowEvents();
    OwnedWindowEvents(const OwnedWindowEvents&) = delete;
    OwnedWindowEvents& operator=(const OwnedWindowEvents&) = delete;
    bool handles(std::string_view command) const noexcept;
    void apply(const ScriptTag& expanded_block, std::string_view selected_script);
    // Uses a copied selected block. A keyed hit never retries the default slot.
    WindowNotificationResult consume(WindowAction action, key_events::EventDispatcher& dispatcher);
    // nullopt identifies the absent-button slot; a present int identifies only
    // that exact key. Returned blocks own their complete payload and metadata.
    std::optional<ScriptTag> inspect(std::optional<std::int32_t> button = std::nullopt) const;
    std::size_t size() const;
    std::size_t byte_count() const;
    WindowEventSnapshot snapshot() const;
    void restore_snapshot(const WindowEventSnapshot& snapshot);
    // Nonthrowing idle publication; does not transfer construction-thread or
    // notification ownership between the candidate and the live registry.
    void swap(OwnedWindowEvents& other) noexcept;
private:
    struct Entry { ScriptTag block; std::size_t bytes; };
    void require_owner() const;
    void require_mutable() const;
    std::thread::id owner_;
    std::optional<Entry> default_;
    std::map<std::int32_t, Entry> keyed_;
    std::size_t bytes_ = 0;
    bool consuming_ = false;
};
}
