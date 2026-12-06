// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/command_policy.hpp"
#include "selenis/dialog_commands.hpp"
#include "selenis/values.hpp"
#include <atomic>
#include <charconv>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace selenis {
DialogCommandDisposition consume_dialog_command(
    const ScriptTag& block, const DialogCommandOptions& options,
    const DialogNotificationProvider& provider) {
    if (block.name != "dialog")
        throw std::invalid_argument("dialog consumer requires its actual command name");
    switch (options.profile) {
    case DialogCommandProfile::android_arm64_rev3294:
        if (options.debug_skip != 0)
            return DialogCommandDisposition::android_debug_skip_suppressed;
        throw std::invalid_argument("native dialog requires the unsupported Android platform/lifecycle consumer");
    case DialogCommandProfile::embedding_notification:
        break;
    default:
        throw std::invalid_argument("unsupported dialog command profile");
    }
    validate_tag(block);
    for (const auto& field : block.parameters) {
        if (!command_log_and_return && field.first != "title" && field.first != "message")
            throw std::invalid_argument("embedding dialog notification supports only title and message; result/textfield fields are unsupported");
        if (field.second.find('\0') != std::string::npos)
            throw std::invalid_argument("embedding dialog notification rejects embedded NUL bytes");
    }
    if (!provider)
        throw std::invalid_argument("embedding dialog notification requires a real provider");
    DialogNotification notification;
    const auto title = block.parameters.find("title");
    const auto message = block.parameters.find("message");
    if (title != block.parameters.end()) notification.title = title->second;
    if (message != block.parameters.end()) notification.message = message->second;
    notification.source = block.source;
    notification.line = block.line;
    if (!provider(std::move(notification)))
        throw std::runtime_error("embedding dialog notification provider rejected delivery");
    return DialogCommandDisposition::embedding_notification_delivered;
}

namespace {
std::uint32_t textfield_size(std::string_view text) {
    if (text.empty() || text.front() < '0' || text.front() > '9')
        throw std::invalid_argument("embedding dialog textfieldsize requires bounded nonnegative decimal");
    std::uint32_t size = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), size);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()
        || size > DialogModalService::maximum_text_codepoints)
        throw std::invalid_argument("embedding dialog textfieldsize exceeds supported Unicode-scalar bound");
    return size;
}
void truncate_valid_utf8(std::string& text, std::uint32_t maximum) {
    if (!maximum) return;
    // validate_script_value already proved every byte belongs to a Unicode
    // scalar. Count leaders only; resize at a leader to retain complete UTF-8.
    std::uint32_t count = 0;
    for (std::size_t at = 0; at < text.size(); ++at) {
        if ((static_cast<unsigned char>(text[at]) & 0xc0) == 0x80) continue;
        if (count++ == maximum) { text.resize(at); return; }
    }
}
DialogModalToken next_modal_token() {
    static std::atomic<DialogModalToken> issued{0};
    auto previous = issued.load(std::memory_order_relaxed);
    for (;;) {
        if (previous == DialogModalService::maximum_token)
            throw std::overflow_error("embedding dialog modal token space exhausted");
        if (issued.compare_exchange_weak(previous, previous + 1, std::memory_order_relaxed))
            return previous + 1;
    }
}
}

DialogModalService::DialogModalService() : owner_thread_(std::this_thread::get_id()) {}

void DialogModalService::require_owner() const {
    if (owner_thread_ != std::this_thread::get_id())
        throw std::logic_error("embedding dialog modal requires its owner thread");
}
void DialogModalService::require_mutation() const {
    require_owner();
    if (submitting_)
        throw std::logic_error("embedding dialog modal provider mutation is not reentrant");
}

DialogModalToken DialogModalService::submit(const ScriptTag& block, const DialogModalProvider& provider) {
    require_mutation();
    if (pending_)
        throw std::logic_error("embedding dialog modal already has a pending request");
    if (block.name != "dialog")
        throw std::invalid_argument("dialog modal consumer requires its actual command name");
    validate_tag(block);
    for (const auto& field : block.parameters) {
        if (field.first != "title" && field.first != "message"
            && field.first != "varname" && field.first != "textfield" && field.first != "textfieldsize")
            { if (!command_log_and_return) throw std::invalid_argument("unsupported embedding dialog modal field: " + field.first); }
        if (field.second.find('\0') != std::string::npos)
            throw std::invalid_argument("embedding dialog modal rejects embedded NUL bytes");
    }
    if (!provider)
        throw std::invalid_argument("embedding dialog modal requires a real provider");
    DialogModalRequest request;
    const auto title = block.parameters.find("title");
    const auto message = block.parameters.find("message");
    if (title != block.parameters.end()) request.title = title->second;
    if (message != block.parameters.end()) request.message = message->second;
    const auto varname = block.parameters.find("varname");
    const auto textfield = block.parameters.find("textfield");
    const auto size = block.parameters.find("textfieldsize");
    if (varname != block.parameters.end()) {
        if (!varname->second.empty()) validate_variable_name(varname->second);
        request.varname = varname->second;
    }
    if (textfield != block.parameters.end()) {
        if (!textfield->second.empty()) validate_variable_name(textfield->second);
        request.textfield = textfield->second;
    }
    if (size != block.parameters.end()) {
        if (!request.textfield)
            throw std::invalid_argument("embedding dialog textfieldsize requires a textfield request");
        request.textfieldsize = textfield_size(size->second);
    }
    request.source = block.source;
    request.line = block.line;
    request.token = next_modal_token();
    // Prepare the retained value and provider copy before any external effect.
    // Publishing acceptance below moves only, so it cannot lose an accepted UI
    // to a request-copy allocation failure after the provider has returned.
    auto delivered = request;
    submitting_ = true;
    submission_cancelled_ = false;
    bool accepted;
    try {
        accepted = provider(std::move(delivered));
    } catch (...) {
        submitting_ = false;
        submission_cancelled_ = false;
        throw;
    }
    submitting_ = false;
    const bool cancelled = std::exchange(submission_cancelled_, false);
    if (!accepted)
        throw std::runtime_error("embedding dialog modal provider rejected presentation");
    if (cancelled)
        throw std::runtime_error("embedding dialog modal presentation was cancelled");
    static_assert(std::is_nothrow_move_constructible_v<DialogModalRequest>);
    pending_.emplace(std::move(request));
    return pending_->token;
}

std::optional<DialogModalRequest> DialogModalService::pending() const {
    require_owner();
    return pending_;
}
bool DialogModalService::complete(DialogModalToken token) {
    require_mutation();
    if (!pending_ || pending_->token != token) return false;
    if (pending_->varname || pending_->textfield)
        throw std::invalid_argument("embedding dialog input/result completion requires the actual UI result");
    pending_.reset();
    return true;
}
std::optional<DialogModalCompletion> DialogModalService::prepare_completion(
    DialogModalToken token, DialogModalResult result) const {
    require_mutation();
    if (!pending_ || pending_->token != token) return {};
    if (!pending_->textfield && !result.text.empty())
        throw std::invalid_argument("embedding dialog without a textfield cannot submit editor text");
    ScriptValue value = std::move(result.text);
    validate_script_value(value); // Includes full-string 16 KiB and UTF-8 policy.
    auto text = std::get<std::string>(std::move(value));
    truncate_valid_utf8(text, pending_->textfieldsize);
    return DialogModalCompletion{token, pending_->varname, pending_->textfield,
                                 result.confirmed ? 1 : 0, std::move(text)};
}
std::optional<DialogModalCompletion> DialogModalService::complete(
    DialogModalToken token, DialogModalResult result) {
    auto completion = prepare_completion(token, std::move(result));
    if (!completion) return {};
    static_assert(std::is_nothrow_move_constructible_v<DialogModalCompletion>);
    pending_.reset();
    return completion;
}
void DialogModalService::cancel() noexcept {
    if (owner_thread_ != std::this_thread::get_id()) return;
    if (submitting_) submission_cancelled_ = true;
    pending_.reset();
}
}
