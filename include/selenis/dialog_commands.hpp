// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commands.hpp"
#include <functional>
#include <optional>
#include <thread>

namespace selenis {
enum class DialogCommandProfile {
    android_arm64_rev3294,
    embedding_notification
};
struct DialogCommandOptions {
    DialogCommandProfile profile = DialogCommandProfile::android_arm64_rev3294;
    // Read only by the pinned reference profile, not notification delivery.
    std::int32_t debug_skip = 0;
};

struct DialogNotification {
    std::string title;
    std::string message;
    std::string source;
    std::int32_t line = -1;
};
// A real synchronous embedding sink owns the value and returns whether it
// accepted delivery. It is not a native modal completion/result callback.
using DialogNotificationProvider = std::function<bool(DialogNotification)>;
enum class DialogCommandDisposition {
    android_debug_skip_suppressed,
    embedding_notification_delivered
};

// Expanded input only. In the reference profile the fixed nonzero debug-skip
// guard precedes field reads. Notification mode always needs a real provider.
// Native normal execution and output/textfield requests remain unsupported.
// Explicit notification delivery requires an accepting provider; exceptions and
// rejection propagate, without rollback of an external provider's side effects.
DialogCommandDisposition consume_dialog_command(
    const ScriptTag& expanded_block, const DialogCommandOptions& options = {},
    const DialogNotificationProvider& provider = {});

// Original embedding tokens, process-unique and exact in browser JSON numbers.
// Zero is invalid; tokens are neither native pointers nor dialog result codes.
using DialogModalToken = std::uint64_t;
struct DialogModalRequest {
    DialogModalToken token = 0;
    std::string title;
    std::string message;
    std::string source;
    std::int32_t line = -1;
    // Presence requests confirmation/input UI; an empty target suppresses its
    // variable write. Each request owns fresh names, never inherited targets.
    std::optional<std::string> varname;
    std::optional<std::string> textfield;
    // Project policy: zero keeps all bounded text, otherwise Unicode scalars.
    // The native charset-aware substring's length unit remains unverified.
    std::uint32_t textfieldsize = 0;
};
struct DialogModalResult {
    bool confirmed = false;
    std::string text; // Actual current editor text, including on user cancel.
};
struct DialogModalCompletion {
    DialogModalToken token = 0;
    std::optional<std::string> varname;
    std::optional<std::string> textfield;
    std::int32_t result = 0; // Confirmation=1, user cancellation=0.
    std::string text; // Fully validated, then bounded by the requested scalars.
};
// True accepts asynchronous presentation, not user acknowledgement. A provider
// owns its request copy; marshal later UI events to the live owner's thread.
// Do not retain a service/Runtime pointer or complete inline during presentation.
using DialogModalProvider = std::function<bool(DialogModalRequest)>;

// One owned message/input modal at a time. This value service stages actual UI
// results but assigns no script status, touch, variable store or platform GUI.
// Access is serialized on its construction thread. Unknown fields reject.
class DialogModalService {
public:
    static constexpr DialogModalToken maximum_token = (DialogModalToken{1} << 53) - 1;
    static constexpr std::uint32_t maximum_text_codepoints = 16384;
    DialogModalService();
    DialogModalService(const DialogModalService&) = delete;
    DialogModalService& operator=(const DialogModalService&) = delete;
    DialogModalService(DialogModalService&&) = delete;
    DialogModalService& operator=(DialogModalService&&) = delete;

    // Expanded tag only. Missing/rejecting/throwing providers never publish a
    // pending request. Rejected/failed presentation tokens cannot be reused.
    // A second request is refused while the first is pending. Acceptance never
    // completes a request; main publishes actual status/input after acceptance.
    DialogModalToken submit(const ScriptTag& expanded_block, const DialogModalProvider& provider);
    // Owns all bytes: safe to pass to an actual UI without mutable references.
    std::optional<DialogModalRequest> pending() const;
    // Owner-only real UI acknowledgement. Clears a matching request once;
    // stale/foreign/cancelled/duplicate/zero tokens return false. Reentry throws.
    // Only title/message requests support this acknowledgement-only overload;
    // live input/result requests require the actual result overload below.
    bool complete(DialogModalToken token);
    // Stages owned names, result and text without consuming the request. Full
    // text validation precedes scalar truncation. A stale token returns empty
    // before reading result bytes; wrong-thread/provider reentry throws.
    // Main stages writes here, then commits the matching actual UI result.
    std::optional<DialogModalCompletion> prepare_completion(
        DialogModalToken token, DialogModalResult result) const;
    // Validates/stages before clearing a live request exactly once. Failure
    // retains pending state; accepted completion returns owned writeback data.
    std::optional<DialogModalCompletion> complete(
        DialogModalToken token, DialogModalResult result);
    // Owner reset/teardown/error invalidation, never successful completion.
    // During provider execution, vetoes publication even if it later accepts.
    // Wrong-thread cancellation has no effect; marshal it to the owner.
    void cancel() noexcept;
private:
    void require_owner() const;
    void require_mutation() const;
    const std::thread::id owner_thread_;
    bool submitting_ = false;
    bool submission_cancelled_ = false;
    std::optional<DialogModalRequest> pending_;
};
}
