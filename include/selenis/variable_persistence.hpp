// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "isolated_file_store.hpp"
#include "read_tracking.hpp"
#include "variables.hpp"
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace selenis {
enum class VariableCommit { skipped_clean, committed };
struct VariablePersistenceOptions {
    std::shared_ptr<IsolatedFileStore> store;
    IsolatedFileStore::ReplacementObserver commit_observer = {};
    std::optional<std::string> native_directory;
    std::optional<std::string> fixed_save_path;
};

// Native global/system banks published as one recoverable store transaction.
class VariablePersistence final {
public:
    explicit VariablePersistence(VariablePersistenceOptions options);
    VariableCommit save(VariableStore&, const ReadTracking&, bool force = false);
    bool load(VariableStore&, ReadTracking&);
    void clear_read_history() noexcept { native_read_history_.clear(); }
    const std::vector<std::string>& protected_native_files() const noexcept { return protected_native_files_; }
private:
    bool admits_native_file(std::string_view, std::string_view, std::vector<std::string>&) const;
    std::shared_ptr<IsolatedFileStore> store_;
    IsolatedFileStore::ReplacementObserver commit_observer_;
    std::string globals_, system_;
    std::optional<std::string> fixed_save_path_;
    std::vector<std::string> protected_native_files_;
    ReadTracking::History native_read_history_;
};
}
