// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/variable_persistence.hpp"
#include "selenis/native_bow_serializer.hpp"
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace selenis {
namespace {
std::string bank_key(const std::optional<std::string>& dir, const char* name) {
    return dir && !dir->empty() ? IsolatedFileStore::key(IsolatedFileStore::key(*dir) + "/" + name) : name;
}
}
VariablePersistence::VariablePersistence(VariablePersistenceOptions options)
    : store_(std::move(options.store)), commit_observer_(std::move(options.commit_observer)),
      globals_(bank_key(options.native_directory, "saveg.dat")), system_(bank_key(options.native_directory, "system.dat")),
      fixed_save_path_(std::move(options.fixed_save_path)) {
    if (!store_) throw std::invalid_argument("variable persistence requires an explicit owned store");
}
bool VariablePersistence::admits_native_file(std::string_view path, std::string_view magic,
                                             std::vector<std::string>& protected_files) const {
    const auto prefix = store_->read_prefix(path, 16);
    if (!prefix || is_native_bow_magic(*prefix, magic)) return true;
    protected_files.emplace_back(path);
    return false;
}
VariableCommit VariablePersistence::save(VariableStore& variables, const ReadTracking& reads, bool force) {
    if (!force && !variables.global_dirty()) return VariableCommit::skipped_clean;
    variables.validate_persistent_text_budget();
    std::vector<std::string> protected_files;
    admits_native_file(globals_, "BOWG", protected_files);
    admits_native_file(system_, "BOWX", protected_files);
    protected_native_files_.swap(protected_files);
    if (!protected_native_files_.empty())
        throw std::invalid_argument("save directory contains a foreign global/system bank: " + protected_native_files_.front());
    std::vector<IsolatedFileStore::Replacement> files;
    files.reserve(2);
    files.push_back({globals_, encode_bowg_global_data(variables, reads, &native_read_history_)});
    files.push_back({system_, encode_bowx_system_data(variables)});
    store_->replace_group(std::move(files), commit_observer_);
    variables.clear_global_dirty();
    return VariableCommit::committed;
}
bool VariablePersistence::load(VariableStore& variables, ReadTracking& reads) {
    std::vector<std::string> protected_files;
    const auto read = [&](const std::string& path, const char* magic) -> std::optional<std::string> {
        if (admits_native_file(path, magic, protected_files)) return store_->read(path);
        return std::nullopt;
    };
    const auto globals = read(globals_, "BOWG");
    const auto system = read(system_, "BOWX");
    if (!globals && !system) {
        protected_native_files_.swap(protected_files);
        return false;
    }
    VariableStore staged(variables);
    ReadTracking staged_reads(reads);
    ReadTracking::History history;
    if (globals) decode_bowg_global_data(*globals, staged, staged_reads, &history);
    if (system) decode_bowx_system_data(*system, staged);
    if (fixed_save_path_) staged.set("s.savepath", ScriptValue(*fixed_save_path_));
    staged.inherit_global_dirty(variables);
    static_assert(std::is_nothrow_move_assignable_v<VariableStore>);
    variables = std::move(staged);
    reads.swap(staged_reads);
    if (globals) native_read_history_.swap(history);
    protected_native_files_.swap(protected_files);
    return true;
}
}
