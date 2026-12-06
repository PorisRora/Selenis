// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace selenis {
enum class CallbackRecipeKind { tag, named };
struct CallbackRecipe {
    CallbackRecipeKind kind = CallbackRecipeKind::tag;
    ScriptTag tag;
    std::string name;
};

// A recipe is data for the embedding's existing dispatcher. An opaque target
// owns its capture but has no portable representation. Ordinary value copies
// retain a capsule; only clone() performs the native target-copy operation.
template<class Signature> class OwnedCallback;
template<class... Args> class OwnedCallback<void(Args...)> final {
public:
    using Function = std::function<void(Args...)>;
    OwnedCallback() = default;
    OwnedCallback(const OwnedCallback&) = default;
    OwnedCallback& operator=(const OwnedCallback&) = default;
    OwnedCallback(OwnedCallback&&) noexcept = default;
    OwnedCallback& operator=(OwnedCallback&&) noexcept = default;
    void swap(OwnedCallback& other) noexcept {
        recipe_.swap(other.recipe_);
        target_.swap(other.target_);
        std::swap(declared_capture_bytes_, other.declared_capture_bytes_);
    }
    friend void swap(OwnedCallback& left, OwnedCallback& right) noexcept { left.swap(right); }
    OwnedCallback clone() const {
        // Capture copying can synchronously reset its enclosing source value.
        // Keep the actual source function and its declared budget alive before
        // entering any user copy constructor, then read no source fields again.
        const auto original_target = target_;
        const auto original_declared = declared_capture_bytes_;
        OwnedCallback result;
        result.recipe_ = recipe_;
        if (original_target) result.target_ = std::make_shared<Function>(*original_target);
        result.declared_capture_bytes_ = original_declared;
        return result;
    }
    void assign_copy(const OwnedCallback& other) {
        // The receiver enclosing this value may already have changed fields.
        auto candidate = other.clone();
        swap(candidate);
    }
    static OwnedCallback from_tag(ScriptTag tag) {
        validate_tag(tag);
        OwnedCallback result;
        result.recipe_ = CallbackRecipe{CallbackRecipeKind::tag, std::move(tag), {}};
        return result;
    }
    static OwnedCallback from_name(std::string name) {
        if (name.empty() || name.size() > 1024 || name.find('\0') != std::string::npos)
            throw std::invalid_argument("callback name requires a bounded nonempty path");
        std::size_t first = 0;
        while (first < name.size()) {
            const auto dot = name.find('.', first);
            const auto length = (dot == std::string::npos ? name.size() : dot) - first;
            if (!length || length > 128)
                throw std::invalid_argument("callback path has an empty or oversized component");
            for (std::size_t i = first; i < first + length; ++i)
                if (static_cast<unsigned char>(name[i]) < 32 || name[i] == 127)
                    throw std::invalid_argument("callback path contains control bytes");
            if (dot == std::string::npos) break;
            first = dot + 1;
            if (first == name.size()) throw std::invalid_argument("callback path ends with a dot");
        }
        OwnedCallback result;
        result.recipe_ = CallbackRecipe{CallbackRecipeKind::named, {}, std::move(name)};
        return result;
    }
    static OwnedCallback opaque(Function target, std::size_t declared_capture_bytes = 0) {
        OwnedCallback result;
        if (target) {
            result.target_ = std::make_shared<Function>(std::move(target));
            result.declared_capture_bytes_ = declared_capture_bytes;
        }
        return result;
    }
    explicit operator bool() const noexcept { return bool(target_) || bool(recipe_); }
    bool opaque() const noexcept { return bool(target_); }
    const std::optional<CallbackRecipe>& recipe() const noexcept { return recipe_; }
    std::size_t declared_capture_bytes() const noexcept { return declared_capture_bytes_; }
    // Private ownership accounting key for deduplicating execution leases;
    // never a portable identity or an embedding callback pointer.
    const void* capture_identity() const noexcept { return target_.get(); }
    std::size_t payload_bytes(std::size_t maximum) const {
        std::size_t bytes = declared_capture_bytes_;
        if (bytes > maximum) throw std::length_error("callback capture exceeds project budget");
        const auto add = [&](std::size_t amount) {
            if (amount > maximum - bytes) throw std::length_error("callback payload exceeds project budget");
            bytes += amount;
        };
        if (recipe_) {
            add(recipe_->name.capacity());
            add(recipe_->tag.name.capacity());
            add(recipe_->tag.source.capacity());
            for (const auto& field : recipe_->tag.parameters) {
                add(field.first.capacity());
                add(field.second.capacity());
            }
        }
        return bytes;
    }
    void reset() noexcept {
        target_.reset();
        recipe_.reset();
        declared_capture_bytes_ = 0;
    }
    // User callbacks may replace/delete the containing receiver. The executing
    // capture remains owned until return (including C++ exception unwinding).
    // Lua targets must use the embedding's protected call; raw Lua longjmp is
    // outside this C++ lifetime boundary.
    bool invoke(Args... args) const {
        auto executing = target_;
        if (!executing) return false;
        (*executing)(std::forward<Args>(args)...);
        return true;
    }
private:
    std::optional<CallbackRecipe> recipe_;
    std::shared_ptr<Function> target_;
    std::size_t declared_capture_bytes_ = 0;
};
using OwnedEventCallback = OwnedCallback<void()>;
using OwnedSliderCallback = OwnedCallback<void(int)>;
} // namespace selenis
