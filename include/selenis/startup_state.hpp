// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "contracts.hpp"
#include "variables.hpp"
#include <optional>

namespace selenis {
enum class StartupPlatform { not_selected, windows, android, darwin, linux_host };
// Actual embedding/Bridge metadata, never values copied from the reference
// build. Unsupported metadata is absent. These are not filesystem grants.
struct StartupMetadata {
    ScriptValue engine_version = std::string(version);
    std::optional<std::string> build_date;
    std::optional<std::int32_t> minimum_support_version;
    std::optional<std::int32_t> save_data_version;
    std::optional<std::string> data_path, save_path, copyright;
    StartupPlatform platform = StartupPlatform::not_selected;
    // Exact selected-platform s.* keys only. A provider must obtain these from
    // its real host. This bank never calls an OS/time/platform provider itself.
    std::map<std::string, ScriptValue> platform_values;
    std::int32_t screen_direction = 0;
};
// Fresh initialization only, before the existing project g/s persistence load.
// Restore=true must skip these assignments and fixed metadata publication.
void initialize_startup_defaults(VariableStore& variables);
// Atomically apply the ordinary fixed-bank/status/selected-platform boundary.
// Missing optional metadata deletes an old stale key instead of inventing it.
// This does not clear owners, initialize a VM, load Boot or implement full Init.
void set_fixed_system_variables(VariableStore& variables, const StartupMetadata& metadata);
// CommandReset's final main-bank cleanup is distinct from ordinary empty var
// deletion: preserve exact initial g./s. keys, including their raw typed bytes.
// This does not save, initialize owners or drop a caller's local variable bank.
void clear_startup_user_variables(VariableStore& variables);
}
