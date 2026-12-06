// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/script_resume.hpp"
#include <array>
#include <stdexcept>
#include <string_view>

namespace selenis {
namespace {
void validate_file(std::string_view file) {
    if (file.empty() || file.size() > ScriptScheduler::maximum_id_bytes)
        throw std::invalid_argument("resume file requires 1..256 printable ASCII bytes");
    for (const auto byte : file) {
        const auto value = static_cast<unsigned char>(byte);
        if (value < 0x20 || value > 0x7e)
            throw std::invalid_argument("resume file must be printable ASCII");
    }
}
void charge(std::size_t bytes, std::size_t limit, std::size_t& total) {
    if (bytes > limit - total)
        throw std::length_error("resume input exceeds the project payload budget");
    total += bytes;
}
bool exact_anchor(const ScriptTag& block, const ScriptTag& anchor) {
    return block.line == anchor.line && block.name == anchor.name
        && block.parameters == anchor.parameters;
}
bool matches(const ScriptScheduler& programs, const ScriptResumeFrame& frame,
             std::size_t index, std::size_t& comparisons) {
    const auto block = programs.program_block(frame.file, index);
    if (!block)
        throw std::logic_error("resume registered block is missing after preflight");
    ++comparisons;
    return exact_anchor(*block, *frame.anchor);
}
}

ScriptResumePlan resolve_script_resume(const ScriptScheduler& programs,
                                      const std::vector<ScriptResumeFrame>& frames,
                                      std::size_t maximum_payload) {
    if (maximum_payload > ScriptScheduler::maximum_checkpoint_bytes)
        throw std::invalid_argument("resume payload limit exceeds the project hard bound");
    if (frames.size() > ScriptScheduler::maximum_stack_frames)
        throw std::length_error("resume input exceeds 33 frames");

    std::size_t payload = 0;
    for (const auto& frame : frames) {
        validate_file(frame.file);
        if (frame.index < 0)
            throw std::out_of_range("resume index cannot be negative");
        charge(frame.file.size(), maximum_payload, payload);
        if (frame.anchor)
            charge(validate_tag(*frame.anchor), maximum_payload, payload);
    }

    std::array<std::size_t, ScriptScheduler::maximum_stack_frames> counts{};
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const auto& frame = frames[i];
        const auto count = programs.program_size(frame.file);
        if (!count)
            throw std::out_of_range("resume file is not registered");
        const auto index = static_cast<std::size_t>(frame.index);
        if (index > *count || (frame.anchor && frame.anchor->line > 0 && index == *count))
            throw std::out_of_range("resume index exceeds its admitted program domain");
        counts[i] = *count;
    }

    ScriptResumePlan plan;
    plan.payload_bytes = payload;
    plan.frames.reserve(frames.size());
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const auto& frame = frames[i];
        auto index = static_cast<std::size_t>(frame.index);
        auto outcome = ScriptResumeOutcome::unanchored;
        if (frame.anchor && frame.anchor->line > 0) {
            if (matches(programs, frame, index, plan.block_comparisons)) {
                outcome = ScriptResumeOutcome::kept;
            } else {
                std::optional<std::size_t> first;
                for (std::size_t candidate = 0; candidate < counts[i]; ++candidate) {
                    if (matches(programs, frame, candidate, plan.block_comparisons)) {
                        first = candidate;
                        break;
                    }
                }
                if (!first)
                    throw std::invalid_argument("resume anchor has no complete program match");
                index = *first;
                outcome = ScriptResumeOutcome::relocated;
            }
        }
        plan.frames.push_back({{frame.file, index}, outcome});
    }
    return plan;
}
}
