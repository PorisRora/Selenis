// SPDX-License-Identifier: GPL-3.0-or-later
// Original bounded key-query and owned event registry contracts; caller supplies Runtime effects.
#pragma once
#include "selenis/commands.hpp"
#include <array>
#include <cstdint>
#include <map>
#include <set>
#include <thread>

namespace selenis::key_events {
class KeyEventInput {
public:
    virtual ~KeyEventInput() = default;
    virtual void require_owner() const = 0;
    virtual bool is_push(std::int32_t key) const = 0;
    virtual bool is_decide(std::int32_t key) const = 0;
};
class RawKeyFrame final : public KeyEventInput {
public:
    RawKeyFrame();
    RawKeyFrame(const RawKeyFrame&) = delete;
    RawKeyFrame& operator=(const RawKeyFrame&) = delete;
    void set_raw(std::int32_t key, std::uint32_t state);
    void set_touch_keys(const std::set<std::int32_t>& keys);
    void override_key(std::int32_t key, std::int32_t status);
    void clear_frame_overrides();
    bool is_push(std::int32_t key) const override;
    bool is_decide(std::int32_t key) const override;
    void require_owner() const override;
private:
    bool local_query(std::int32_t key, bool decide) const;
    std::thread::id owner_;
    std::array<std::uint32_t, 256> raw_{};
    std::array<std::uint64_t, 320> overrides_{};
    std::set<std::int32_t> touch_keys_;
};

enum class Bank { decide, push };
enum class PumpResult { completed, dispatch_stopped };
struct KeyEventRegistrySnapshot {
    std::map<std::int32_t, ScriptTag> decide;
    std::map<std::int32_t, ScriptTag> push;
};
// No default dispatcher or empty callback is supplied by this module.
class EventDispatcher {
public:
    virtual ~EventDispatcher() = default;
    virtual bool dispatch_event(const ScriptTag& block) = 0;
};
class OwnedKeyEvents {
public:
    static constexpr std::size_t maximum_entries = 1024;
    static constexpr std::size_t maximum_bytes = 4 * 1024 * 1024;
    OwnedKeyEvents();
    OwnedKeyEvents(const OwnedKeyEvents&) = delete;
    OwnedKeyEvents& operator=(const OwnedKeyEvents&) = delete;
    void setonpush(const ScriptTag& expanded_block);
    void delonpush(const std::map<std::string, std::string>& expanded_fields);
    // Caller must admit this phase using the real scheduler's polling gates.
    PumpResult pump(const KeyEventInput& live_input, EventDispatcher& dispatcher);
    KeyEventRegistrySnapshot snapshot() const;
    void restore(const KeyEventRegistrySnapshot& snapshot);
    bool can_swap(const OwnedKeyEvents& other) const noexcept;
    void swap(OwnedKeyEvents& other) noexcept;
    std::size_t size(Bank bank) const;
    std::size_t byte_count() const;
    ScriptTag inspect(Bank bank, std::int32_t key) const;
private:
    struct Entry { ScriptTag block; std::size_t bytes; };
    void require_owner() const;
    void require_mutable() const;
    std::map<std::int32_t, Entry>& entries(Bank bank);
    const std::map<std::int32_t, Entry>& entries(Bank bank) const;
    std::thread::id owner_;
    bool pumping_ = false;
    std::size_t bytes_ = 0;
    std::map<std::int32_t, Entry> decide_, push_;
};
}
