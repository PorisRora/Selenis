// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/portable_layer_tree.hpp"
#include "portable_layer_identity.hpp"
#include "portable_value_io.hpp"
#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <utility>

namespace selenis {
namespace {
struct EntryView {
    std::string_view name;
    PortableSceneNodeId id = 0, parent = 0;
    std::int32_t sibling = 0;
    LayerTreeKind kind = LayerTreeKind::group;
    Point anchor;
    std::string_view sibling_name;
};
void valid_limits(PortableLayerTreeLimits limits) {
    if (!limits.payload_bytes || limits.payload_bytes > PortableLayerTreeLimits::maximum_payload_bytes)
        throw std::invalid_argument("invalid portable layer tree payload limit");
    // Retains the bounded name/parser and metadata admission domain.
    LayerTree checked(limits.tree);
}
template<class Entries> void valid_entries(const Entries& entries, std::uint64_t next_archive_id,
                                          std::uint64_t high_water, PortableLayerTreeLimits limits) {
    valid_limits(limits);
    if (!next_archive_id || next_archive_id > portable_layer_detail::maximum_union_ids + 1
        || high_water <= entries.size())
        throw std::invalid_argument("invalid portable layer tree allocation/archive high-water mark");
    if (entries.size() > limits.tree.max_nodes)
        throw std::length_error("portable layer tree node budget exceeded");
    std::map<std::string_view, const typename Entries::value_type*, std::less<>> names;
    std::set<PortableSceneNodeId> ids;
    std::set<std::tuple<PortableSceneNodeId, SiblingKeyKind, std::int32_t, std::string_view>> siblings;
    std::size_t metadata = 0;
    for (const auto& entry : entries) {
        if (!entry.id || entry.id >= next_archive_id || !ids.insert(entry.id).second
            || !names.emplace(entry.name, &entry).second)
            throw std::invalid_argument("duplicate/zero portable layer tree name or identity");
        if (entry.kind != LayerTreeKind::group && entry.kind != LayerTreeKind::wrapped)
            throw std::invalid_argument("unknown portable layer tree kind");
        if (!std::isfinite(entry.anchor.x) || !std::isfinite(entry.anchor.y)
            || std::abs(entry.anchor.x) > 1000000 || std::abs(entry.anchor.y) > 1000000)
            throw std::invalid_argument("portable layer tree anchor outside finite coordinate bounds");
        const auto path = LayerPath::parse(entry.name, limits.tree);
        const auto& terminal = path.components().back();
        if (entry.sibling != terminal.number || entry.sibling_name != terminal.identifier)
            throw std::invalid_argument("portable layer tree terminal order differs from its retained name");
        if (!siblings.emplace(entry.parent, terminal.kind, entry.sibling, entry.sibling_name).second)
            throw std::invalid_argument("duplicate portable layer tree sibling identity");
        const auto bytes = sizeof(LayerTree::Entries::value_type) + 2 * entry.name.size() + entry.sibling_name.size();
        if (bytes > limits.tree.max_metadata_bytes - metadata)
            throw std::length_error("portable layer tree metadata budget exceeded");
        metadata += bytes;
    }
    for (const auto& entry : entries) {
        const auto dot = entry.name.rfind('.');
        if (dot == entry.name.npos) {
            if (entry.parent) throw std::invalid_argument("portable layer tree root has a parent");
        } else {
            const auto parent = names.find(std::string_view(entry.name).substr(0, dot));
            if (parent == names.end() || parent->second->id != entry.parent
                || parent->second->kind != LayerTreeKind::group)
                throw std::invalid_argument("portable layer tree parent/path/type differs");
        }
    }
}
void validate(const PortableLayerTreeState& state, PortableLayerTreeLimits limits) {
    if (state.version != PortableLayerTreeState::current_version)
        throw std::invalid_argument("unsupported portable layer tree version");
    valid_entries(state.entries, state.next_archive_id, state.allocation_high_water, limits);
}
template<class Writer> void write(Writer& out, const PortableLayerTreeState& state) {
    out.number(state.version, 4); out.number(state.next_archive_id, 8);
    out.number(state.allocation_high_water, 8); out.number(state.entries.size(), 4);
    for (const auto& entry : state.entries) {
        out.text(entry.name); out.number(entry.id, 8); out.number(entry.parent, 8);
        out.number(static_cast<std::uint32_t>(entry.sibling), 4);
        out.number(static_cast<unsigned>(entry.kind), 1);
        out.real(entry.anchor.x); out.real(entry.anchor.y); out.text(entry.sibling_name);
    }
}
} // namespace

struct PortableLayerTreeImport::Data {
    explicit Data(LayerTreeLimits limits) : staged(limits), thread(std::this_thread::get_id()) {}
    LayerTree staged;
    std::shared_ptr<const unsigned char> owner;
    std::uint64_t revision = 0;
    std::thread::id thread;
};
PortableLayerTreeImport::PortableLayerTreeImport() = default;
PortableLayerTreeImport::~PortableLayerTreeImport() = default;
PortableLayerTreeImport::PortableLayerTreeImport(PortableLayerTreeImport&&) noexcept = default;
PortableLayerTreeImport& PortableLayerTreeImport::operator=(PortableLayerTreeImport&&) noexcept = default;
bool PortableLayerTreeImport::valid() const noexcept { return bool(data_); }

class PortableLayerTreeAccess final {
public:
    static PortableLayerTreeImport prepare(LayerTree& target, const PortableLayerTreeState& state,
                                          const PortableSceneBindings& bindings) {
        auto data = std::make_unique<PortableLayerTreeImport::Data>(target.limits_);
        for (const auto& saved : state.entries) {
            LayerTreeEntry entry{saved.name, portable_layer_detail::fresh_id(bindings, saved.id),
                portable_layer_detail::fresh_id(bindings, saved.parent), saved.sibling,
                saved.kind, saved.anchor, saved.sibling_name, LayerPath::parse(saved.name, target.limits_).components().back().kind};
            data->staged.metadata_bytes_ += sizeof(LayerTree::Entries::value_type)
                + 2 * entry.name.size() + entry.sibling_name.size();
            data->staged.entries_.try_emplace(saved.name, std::move(entry));
        }
        data->staged.next_id_ = std::max({target.next_id_, state.allocation_high_water,
                                         portable_layer_detail::validate_bindings(bindings)});
        // Owner creation is last: every graph/reference/allocation above has
        // succeeded before a previously unprepared target acquires a token owner.
        auto owner = target.portable_owner_;
        if (!owner) owner = std::make_shared<const unsigned char>(0);
        data->owner = owner;
        data->revision = target.portable_revision_;
        PortableLayerTreeImport result; result.data_ = std::move(data);
        target.portable_owner_ = std::move(owner);
        return result;
    }
    static bool can_commit(const LayerTree& target, const PortableLayerTreeImport& prepared) noexcept {
        return prepared.data_ && std::this_thread::get_id() == prepared.data_->thread
            && target.portable_owner_ == prepared.data_->owner
            && target.portable_revision_ == prepared.data_->revision;
    }
    static bool commit(LayerTree& target, PortableLayerTreeImport&& prepared) noexcept {
        if (!can_commit(target, prepared)) return false;
        target.swap(prepared.data_->staged);
        prepared.data_.reset();
        return true;
    }
};
PortableLayerTreeState export_portable_layer_tree_state(const LayerTree& tree,
    const PortableSceneCaptureBindings& captured, PortableLayerTreeLimits limits) {
    valid_limits(limits); portable_layer_detail::validate_capture(captured);
    if (tree.size() > limits.tree.max_nodes) throw std::length_error("portable layer tree node budget exceeded");
    PortableLayerTreeState state;
    state.next_archive_id = captured.next_id; state.allocation_high_water = tree.next_id();
    state.entries.reserve(tree.size());
    for (const auto& item : tree.entries()) {
        const auto& entry = item.second;
        state.entries.push_back({entry.name, portable_layer_detail::captured_id(captured, entry.id, "layer tree entry"),
            portable_layer_detail::captured_id(captured, entry.parent, "layer tree parent"), entry.sibling,
            entry.kind, entry.anchor, entry.sibling_name});
    }
    portable_layer_tree_payload_bytes(state, limits);
    return state;
}
PortableLayerTreeImport prepare_portable_layer_tree_import(LayerTree& target,
    const PortableLayerTreeState& state, const PortableSceneBindings& bindings, PortableLayerTreeLimits limits) {
    portable_layer_tree_payload_bytes(state, limits);
    limits.tree = target.limits(); validate(state, limits);
    portable_layer_detail::validate_bindings(bindings);
    for (const auto& entry : state.entries) {
        portable_layer_detail::fresh_id(bindings, entry.id);
        portable_layer_detail::fresh_id(bindings, entry.parent);
    }
    return PortableLayerTreeAccess::prepare(target, state, bindings);
}
bool can_commit_portable_layer_tree_import(const LayerTree& target, const PortableLayerTreeImport& prepared) noexcept {
    return PortableLayerTreeAccess::can_commit(target, prepared);
}
bool commit_portable_layer_tree_import(LayerTree& target, PortableLayerTreeImport&& prepared) noexcept {
    return PortableLayerTreeAccess::commit(target, std::move(prepared));
}
std::size_t portable_layer_tree_payload_bytes(const PortableLayerTreeState& state, PortableLayerTreeLimits limits) {
    validate(state, limits); portable_detail::ValueSize size(limits.payload_bytes); write(size, state); return size.size();
}
std::string encode_portable_layer_tree_state(const PortableLayerTreeState& state, PortableLayerTreeLimits limits) {
    portable_detail::ValueWriter writer(portable_layer_tree_payload_bytes(state, limits));
    write(writer, state); return std::move(writer).finish();
}
PortableLayerTreeState decode_portable_layer_tree_state(std::string_view payload, PortableLayerTreeLimits limits) {
    valid_limits(limits);
    if (payload.size() > limits.payload_bytes) throw std::length_error("portable layer tree payload budget exceeded");
    portable_detail::ValueReader in(payload); PortableLayerTreeState state;
    state.version = static_cast<std::uint32_t>(in.number(4));
    if (state.version != PortableLayerTreeState::current_version)
        throw std::invalid_argument("unsupported portable layer tree version");
    state.next_archive_id = in.number(8); state.allocation_high_water = in.number(8);
    const auto count = in.number(4);
    if (count > limits.tree.max_nodes) throw std::length_error("portable layer tree node budget exceeded");
    if (count > in.remaining() / 45) throw std::invalid_argument("truncated portable layer tree entries");
    std::vector<EntryView> views; views.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = 0; i < count; ++i) {
        EntryView entry; entry.name = in.text(limits.tree.max_name_bytes);
        entry.id = in.number(8); entry.parent = in.number(8); entry.sibling = in.integer();
        entry.kind = static_cast<LayerTreeKind>(in.number(1));
        entry.anchor = {in.real(), in.real()}; entry.sibling_name = in.text(limits.tree.max_name_bytes);
        views.push_back(entry);
    }
    if (in.remaining()) throw std::invalid_argument("trailing portable layer tree payload bytes");
    // Validate references and scalar topology using borrowed names. Owning name
    // buffers are allocated only after the whole wire graph has been admitted.
    valid_entries(views, state.next_archive_id, state.allocation_high_water, limits);
    state.entries.reserve(views.size());
    for (const auto& entry : views)
        state.entries.push_back({std::string(entry.name), entry.id, entry.parent, entry.sibling,
            entry.kind, entry.anchor, std::string(entry.sibling_name)});
    return state;
}
} // namespace selenis
