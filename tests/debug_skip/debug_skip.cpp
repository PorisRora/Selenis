// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/debug_skip.hpp"
#include <iostream>
#include <limits>
#include <stdexcept>
#include <utility>

using namespace selenis;
namespace {
int checks = 0;
void expect(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
    ++checks;
}
template<class Exception, class Function>
void rejects(Function function, const char* message) {
    bool rejected = false;
    try { function(); } catch (const Exception&) { rejected = true; }
    expect(rejected, message);
}
ScriptTag block(std::string name, std::int32_t line) {
    return {std::move(name), {}, "synthetic-debug-skip", line};
}
DebugSkipLabelQuery labels(const std::map<std::string, std::size_t>& table,
                          int& queries) {
    return [&table, &queries](std::string_view file, std::string_view label)
        -> std::optional<std::size_t> {
        ++queries;
        expect(file == "registered", "label query received the wrong selected file");
        const auto found = table.find(std::string(label));
        if (found == table.end()) return std::nullopt;
        return found->second;
    };
}
void target_precedence_and_real_blocks() {
    ScriptScheduler scheduler;
    scheduler.register_program("registered", {block("a", 7), block("b", 12),
                                               block("c", 12), block("d", 19)},
                               {{"finish", 4}, {"first", 0}});
    const std::map<std::string, std::size_t> table{{"finish", 4}, {"first", 0}};
    int queries = 0;
    const auto query = labels(table, queries);
    expect(!resolve_debug_skip(scheduler, {}), "empty request created a target");
    const auto disable = resolve_debug_skip(scheduler, {0.9, {}, {}});
    expect(disable && disable->index == 0 && !scheduler.started(),
           "zero request required a started program or changed state");
    expect(resolve_debug_skip(scheduler, {99999.0, {}, {}})->index == 99999,
           "an explicit index required a selected file");
    expect(scheduler.start("registered"), "real target fixture did not start");
    const auto checkpoint = scheduler.position();
    const auto explicit_index = resolve_debug_skip(scheduler, {2.9, 12.0, "finish"}, query);
    expect(explicit_index && explicit_index->index == 2
           && explicit_index->selected_by == DebugSkipSelection::index && queries == 0,
           "index did not truncate toward zero or override line and label");
    const auto first_line = resolve_debug_skip(scheduler, {-1.7, 12.8, "finish"}, query);
    expect(first_line && first_line->index == 1
           && first_line->selected_by == DebugSkipSelection::line && queries == 0,
           "line did not select the first exact matching raw block");
    const auto zero_line = resolve_debug_skip(scheduler, {{}, 7.0, "finish"}, query);
    expect(zero_line && zero_line->index == 0 && queries == 0,
           "line at first block did not preserve the native zero sentinel");
    const auto fallback = resolve_debug_skip(scheduler, {{}, 99.0, "finish"}, query);
    expect(fallback && fallback->index == 4
           && fallback->selected_by == DebugSkipSelection::label && queries == 1,
           "missing line did not fall back to the actual EOF label");
    const auto first_label = resolve_debug_skip(scheduler, {{}, {}, "first"}, query);
    expect(first_label && first_label->index == 0 && queries == 2,
           "label at index zero was treated as missing");
    expect(!resolve_debug_skip(scheduler, {{}, 99.0, "missing"}, query) && queries == 3,
           "unknown line/label invented a successful target");
    expect(!resolve_debug_skip(scheduler, {{}, {}, ""}, query) && queries == 3,
           "empty label called a provider or started skipping");
    expect(scheduler.position().file == checkpoint.file
           && scheduler.position().index == checkpoint.index && scheduler.status() == 0,
           "target resolution moved the cursor or changed execution status");
}
void bounded_failure_and_recovery() {
    ScriptScheduler scheduler;
    scheduler.register_program("registered", {block("a", 1), block("b", 2)});
    expect(scheduler.start("registered"), "failure fixture did not start");
    for (const auto value : {std::numeric_limits<double>::infinity(),
                             -std::numeric_limits<double>::infinity(),
                             std::numeric_limits<double>::quiet_NaN(), 2147483648.0}) {
        rejects<std::out_of_range>([&] { resolve_debug_skip(scheduler, {value, {}, {}}); },
                                  "invalid index was converted outside the finite int32 subset");
        rejects<std::out_of_range>([&] { resolve_debug_skip(scheduler, {{}, value, {}}); },
                                  "invalid line was converted outside the finite int32 subset");
    }
    expect(resolve_debug_skip(scheduler, {-2.0, {}, {}})->index == -2,
           "signed explicit index changed");
    expect(resolve_debug_skip(scheduler, {99999.0, {}, {}})->index == 99999,
           "beyond-EOF index was clamped");
    rejects<std::logic_error>([&] { resolve_debug_skip(scheduler, {{}, {}, "actual"}); },
                             "missing label provider became a silent noop");
    rejects<std::out_of_range>([&] {
        resolve_debug_skip(scheduler, {{}, {}, "bad"},
            [](std::string_view, std::string_view) { return std::optional<std::size_t>(3); });
    }, "label provider escaped the real registered extent");
    rejects<std::length_error>([&] {
        resolve_debug_skip(scheduler, {{}, {}, std::string(129, 'a')});
    }, "oversized label escaped project bounds");
    rejects<std::invalid_argument>([&] {
        resolve_debug_skip(scheduler, {{}, {}, std::string("a\0b", 3)});
    }, "embedded-NUL label escaped project bounds");
    const auto recovery = resolve_debug_skip(scheduler, {2.0, {}, {}});
    expect(recovery && recovery->index == 2 && scheduler.position().index == 0,
           "failed target requests damaged later resolution or moved the cursor");
}
void decisions_follow_actual_wait_producers() {
    ScriptScheduler scheduler;
    scheduler.register_program("registered", {block("a", 1), block("b", 2), block("c", 3)});
    expect(debug_skip_action(3, scheduler) == DebugSkipAction::none,
           "unstarted registry was treated as an active producer");
    expect(scheduler.start("registered"), "decision fixture did not start");
    scheduler.begin_step(100, false);
    expect(scheduler.next_block()->name == "a" && scheduler.position().index == 1,
           "decision fixture did not really advance its cursor");
    expect(debug_skip_action(1, scheduler) == DebugSkipAction::none,
           "ordinary running state completed before a native wait boundary");
    const ScriptTag timer{"wait", {{"time", "10"}}, "synthetic-debug-skip", 2};
    scheduler.wait(timer, 100);
    expect(scheduler.status() == 4 && scheduler.deadline() == 110,
           "real timer producer did not establish its wait");
    expect(debug_skip_action(3, scheduler) == DebugSkipAction::release_time_wait
           && scheduler.status() == 4 && scheduler.deadline() == 110,
           "pre-target timer decision changed producer state itself");
    expect(debug_skip_action(0, scheduler) == DebugSkipAction::none,
           "native zero sentinel remained active");
    expect(debug_skip_action(1, scheduler) == DebugSkipAction::complete,
           "advanced next index failed the native greater-or-equal test");
    scheduler.set_status(0);
    expect(scheduler.next_block()->name == "b", "explicit release did not continue real blocks");
    const ScriptTag click{"wait", {{"time", "10"}, {"input", "1"}}, "synthetic-debug-skip", 3};
    scheduler.wait(click, 100);
    expect(debug_skip_action(3, scheduler) == DebugSkipAction::none
           && debug_skip_action(2, scheduler) == DebugSkipAction::complete,
           "click wait invented absent text completion or used the wrong cursor comparison");
    scheduler.set_status(15);
    expect(debug_skip_action(2, scheduler) == DebugSkipAction::none,
           "terminal status incorrectly became a completion producer");
}
void current_file_and_owned_call_context() {
    ScriptScheduler scheduler;
    CommandQueue queue;
    VariableStore variables;
    scheduler.register_program("parent", {block("p0", 18), block("p1", 19)});
    scheduler.register_program("child", {block("c0", 17), block("c1", 18), block("c2", 19)});
    expect(scheduler.start("parent"), "owned context fixture did not start");
    scheduler.begin_step(100, false);
    expect(scheduler.next_block(queue, variables)->name == "p0", "caller cursor did not advance");
    queue.push(block("parentQ", 1));
    expect(scheduler.call("child", "", queue, variables), "real call context did not suspend its caller");
    variables.set("local", std::int32_t(42), VariableTarget::current);
    queue.push(block("childQ", 2));
    const auto before = scheduler.inspect_stack(queue);
    const auto target = resolve_debug_skip(scheduler, {{}, 18.0, {}});
    const auto after = scheduler.inspect_stack(queue);
    expect(target && target->index == 1 && target->selected_by == DebugSkipSelection::line,
           "line resolution searched a suspended caller instead of the selected child");
    expect(before.frames.size() == 2 && after.frames.size() == 2
           && before.frames[0].file == after.frames[0].file
           && before.frames[0].index == after.frames[0].index
           && after.frames[0].reserved_commands.size() == 1
           && after.frames[0].reserved_commands[0].name == "parentQ"
           && after.frames[1].file == "child" && after.frames[1].index == 0
           && after.frames[1].reserved_commands.size() == 1
           && after.frames[1].reserved_commands[0].name == "childQ"
           && scheduler.call_depth() == 1 && variables.scope_depth() == 1
           && variables.peek("local") == ScriptValue(std::int32_t(42)),
           "pure target resolution changed owned call/FIFO/local context");
    scheduler.return_from_call(queue, variables);
    expect(scheduler.position().file == "parent" && scheduler.position().index == 1
           && queue.pop().name == "parentQ" && scheduler.call_depth() == 0
           && variables.scope_depth() == 0 && !variables.peek("local"),
           "target resolution damaged the real caller restoration path");
}
}
int main() {
    try {
        target_precedence_and_real_blocks();
        bounded_failure_and_recovery();
        decisions_follow_actual_wait_producers();
        current_file_and_owned_call_context();
        std::cout << "{\"scope\":\"synthetic_debug_skip_cpp\",\"native_checks\":" << checks
                  << ",\"native_engine_executed\":false,\"game_executed\":false,"
                     "\"runtime_binding_verified\":false,\"embedded_lua_assertions\":\"not_applicable\",\"status\":\"passed\"}\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
