// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/actual_cpu_layer_renderer.hpp"
#include "selenis/layer_group_owner.hpp"
#include "selenis/scene.hpp"
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

namespace selenis {
struct ActualGroupWarmRoute {
    // An actual render owner retained by the real projection record. With true
    // Group clone, this can be the ORIGINAL PropertyHolder backlink, not the
    // registry wrapper that receives mutations. Empty means explicit no-mirror.
    std::shared_ptr<LayerGroupOwner> render_owner;
    bool current=false,next=false;
};
// The embedding owns exact allocation -> render-owner/phase records, including
// attached graph provenance. resolve validates that record and actual factory/
// event qualification; current checks its captured revision/generation without
// allocation or callbacks. No name/Scene-kind/supplier inference is permitted.
class ActualGroupWarmProjection {
public:
    virtual ~ActualGroupWarmProjection()=default;
    virtual ActualGroupWarmRoute resolve(const ScenePreparedSurfaceOutput&) const=0;
    virtual bool current() const noexcept=0;
    virtual std::size_t declared_metadata_bytes() const=0;
};
// One real flatten publication object, retained by Runtime through its existing
// post-Slot/post-dispatch safe point. Construction and the owning retirement
// container are admitted by that caller BEFORE flatten can publish any output.
class ActualGroupWarmOutputs final : public SceneSurfaceOutputPublication {
public:
    // Combined peak credit, not a debit per callback: row array + this helper
    // storage + token Data, alongside old Runtime/event/property credits. Source
    // backing/leases stay in the same R ledger and are not billed as pixels here.
    using Admit=std::function<void(std::size_t)>;
    ActualGroupWarmOutputs(std::shared_ptr<ActualCpuLayerRenderer> renderer,
            std::shared_ptr<const ActualGroupWarmProjection> projection,Admit admit)
        : renderer_(std::move(renderer)),projection_(std::move(projection)),admit_(std::move(admit)) {
        if (!renderer_ || !projection_ || !admit_)
            throw std::invalid_argument("Group warm output needs the actual renderer/projection/budget authorities");
    }
    void admit(std::size_t count,std::size_t row_bytes) override {
        if (admitted_ || rows_ || published_ || count>maximum_rows
            || count>std::numeric_limits<std::size_t>::max()/sizeof(ScenePreparedSurfaceOutput)
            || row_bytes!=count*sizeof(ScenePreparedSurfaceOutput))
            throw std::logic_error("Group warm output row admission is repeated or inconsistent");
        const auto per_row=sizeof(Prepared)+LayerGroupWarmEdit::preparation_metadata_bytes();
        if (count>std::numeric_limits<std::size_t>::max()/per_row
            || count*per_row>std::numeric_limits<std::size_t>::max()-row_bytes)
            throw std::length_error("Group warm output metadata overflow");
        // Scene calls this BEFORE allocating its exact fixed-count row array.
        admit_(row_bytes+count*per_row);
        expected_=count;admitted_=true;
    }
    void prepare(const ScenePreparedSurfaceOutput* outputs,std::size_t count) override {
        if (!admitted_ || prepared_ || count!=expected_ || (count && !outputs))
            throw std::logic_error("Group warm output preparation lacks its exact prior admission");
        auto candidate=count ? std::make_unique<Prepared[]>(count) : nullptr;
        for (std::size_t index=0;index<count;++index) {
            if (!outputs[index].owner || !outputs[index].source)
                throw std::logic_error("actual rendered output lacks its allocation/source identity");
            candidate[index].output=outputs[index]; // Own all fields; caller pointer never escapes.
            if (outputs[index].source->editing())
                throw std::logic_error("rendered output is still being edited");
            // Producer-phase completed pixel LEASE, with no pixel scan, IO,
            // render, clock or getter warming. Pure lookup proves this exact
            // Source was adopted by the renderer's SAME actual R ledger.
            candidate[index].sample=outputs[index].source->sample();
            const auto& sample=candidate[index].sample;
            if (!sample.rgba || sample.owner.get()!=outputs[index].source.get()
                || sample.revision!=outputs[index].source->revision()
                || renderer_->sources()->source_for_image(sample.rgba)!=outputs[index].source)
                throw std::logic_error("rendered output does not belong to the actual renderer Source ledger");
            auto route=projection_->resolve(outputs[index]);
            if (!route.render_owner) {
                if (route.current || route.next)
                    throw std::logic_error("no-mirror output cannot select Group phases");
                continue; // Previous actual output is still retained in this row.
            }
            if ((!route.current && !route.next) || route.render_owner->renderer()!=renderer_)
                throw std::logic_error("Group warm route has no phase or another actual renderer");
            // Merge both selected phases into ONE token per actual owner. Two
            // independently prepared tokens would invalidate each other on commit.
            std::size_t selected=index;
            for (std::size_t old=0;old<index;++old)
                if (candidate[old].render_owner==route.render_owner) { selected=old;break; }
            auto& target=candidate[selected];
            target.render_owner=std::move(route.render_owner);
            const LayerSurfaceAlias alias{LayerSurfaceAvailability::available,{},outputs[index].source};
            const auto merge=[&](std::optional<LayerSurfaceAlias>& phase) {
                if (phase && phase->source_owner!=alias.source_owner)
                    throw std::logic_error("same actual Group phase has distinct rendered output identities");
                phase=alias;
            };
            if (route.current) merge(target.current);
            if (route.next) { merge(target.next); target.next_redrawn = target.next_redrawn || outputs[index].rasterized; }
        }
        for (std::size_t index=0;index<count;++index) if (candidate[index].render_owner)
            candidate[index].edit=candidate[index].render_owner->prepare_warm(
                candidate[index].current,candidate[index].next,candidate[index].next_redrawn);
        // No actual Group, Scene, event or allocation state has changed here.
        rows_=std::move(candidate);prepared_=true;
    }
    bool can_commit() const noexcept override {
        if (!prepared_ || published_ || !projection_->current()) return false;
        for (std::size_t index=0;index<expected_;++index) {
            if (rows_[index].output.source->editing()
                || rows_[index].output.source->revision()!=rows_[index].sample.revision) return false;
            if (rows_[index].render_owner
                && !rows_[index].render_owner->can_commit_warm(rows_[index].edit)) return false;
        }
        return true;
    }
    void publish() noexcept override {
        // Scene has already published allocation/source/cache fields. The
        // joint caller checked route qualification immediately beforehand;
        // rechecking that projection against post-Scene state could mistake
        // this intentional publication for an intervening foreign mutation.
        if (!prepared_ || published_) std::terminate();
        for (std::size_t index=0;index<expected_;++index)
            if (rows_[index].render_owner
                && !rows_[index].render_owner->commit_warm(std::move(rows_[index].edit))) std::terminate();
        published_=true;
    }
    // No-row means no rendered output, never an implicit clear. A command that
    // disables/resets a Group prepares explicit absent aliases in prepare_warm,
    // with its Scene/event edits before their same nonthrowing publication.
    std::size_t declared_metadata_bytes() const {
        std::size_t total=sizeof(*this)+projection_->declared_metadata_bytes();
        if (expected_>std::numeric_limits<std::size_t>::max()/sizeof(Prepared)
            || expected_*sizeof(Prepared)>std::numeric_limits<std::size_t>::max()-total)
            throw std::length_error("warm output retained storage overflow");
        total+=expected_*sizeof(Prepared);
        for (std::size_t i=0;i<expected_;++i) if (rows_ && rows_[i].render_owner) {
            const auto bytes=LayerGroupWarmEdit::preparation_metadata_bytes();
            if (bytes>std::numeric_limits<std::size_t>::max()-total)
                throw std::length_error("warm output token storage overflow");
            total+=bytes;
        }
        return total;
    }
    void retire() noexcept {
        rows_.reset(); // Releases our leases; R/old DrawLists may still own Sources.
        expected_=0;admitted_=prepared_=published_=false;
    }
private:
    static constexpr std::size_t maximum_rows=8192;
    struct Prepared {
        ScenePreparedSurfaceOutput output;
        SurfaceSourceSample sample;
        std::shared_ptr<LayerGroupOwner> render_owner;
        std::optional<LayerSurfaceAlias> current,next;
        bool next_redrawn = false;
        LayerGroupWarmEdit edit;
    };
    std::shared_ptr<ActualCpuLayerRenderer> renderer_;
    std::shared_ptr<const ActualGroupWarmProjection> projection_;
    Admit admit_;
    std::unique_ptr<Prepared[]> rows_;
    std::size_t expected_=0;
    bool admitted_=false,prepared_=false,published_=false;
};
} // namespace selenis
