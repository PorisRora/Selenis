// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/isolated_file_store.hpp"
#include "selenis/portable_slot.hpp"
#include <memory>
#include <optional>

namespace selenis {
// Named BOWS slots in an embedding-owned store. savess writes separate PNGs.
class StorySlotStore final {
public:
    StorySlotStore(std::shared_ptr<IsolatedFileStore> store, std::string slot_namespace,
                   SlotLimits limits = {}, bool selected_directory = false);
    // Bounded byte read and native header check. Runtime owns archive parsing.
    std::optional<std::string> read(std::string_view slot_name, std::size_t max_bytes) const;
    void publish(std::string_view slot_name, std::string bytes);
private:
    std::string key(std::string_view slot_name) const;
    std::shared_ptr<IsolatedFileStore> store_;
    std::string namespace_;
    SlotLimits limits_;
    bool selected_directory_;
};
} // namespace selenis
