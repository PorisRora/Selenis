// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "capacity_defaults.hpp"
#include "selenis/image_loader.hpp"
#include "selenis/resources.hpp"
#include "selenis/surface_source_owner.hpp"
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace selenis {
// Active ownership of an immutable file layer in a Scene.
class SurfaceLayerUse {
public:
    const RgbaImage* image() const noexcept { return image_; }
protected:
    ~SurfaceLayerUse() = default;
private:
    friend class SurfaceCache;
    explicit SurfaceLayerUse(const RgbaImage* image) noexcept : image_(image) {}
    const RgbaImage* image_;
};

// Only the cache can construct this outcome after exhausted absent candidates.
// The strict C++ bind API throws it; the void Lua preload facade consumes it.
class SurfaceMissingError final : public std::runtime_error {
    friend class SurfaceCache;
    SurfaceMissingError() : std::runtime_error("surface resource does not exist") {}
};
struct SurfaceLimits {
    ImageLimits image;
    std::size_t max_resources = 256;
    std::size_t max_pending_jobs = 256;
    std::size_t max_encoded_bytes = capacity::encoded_bytes;
    // Embedding safety ceiling over cached plus reserved pixels. Unbounded by
    // default: Rev3294 CSurfaceManager never refuses an in-use surface, and its
    // only byte limit is the unreferenced-cache threshold below.
    std::size_t max_pixel_bytes = static_cast<std::size_t>(-1);
    // Compatibility cache threshold: named active/idle images plus successful
    // completed worker images awaiting adoption, measured in RGBA capacities.
    // Retired held pixels and maximum worker reservations use the total limit.
    std::size_t max_idle_pixel_bytes = 256 * 1024 * 1024;
    std::size_t max_failures = 128;
    std::size_t max_request_encoded_bytes = capacity::request_encoded_bytes;
    // Explicit embedding backpressure, bounded to 0..5000ms. Zero preserves
    // immediate rejection. Only async queue/candidate retry can wait for bytes;
    // synchronous decoding owns the codec lock and never waits for this budget.
    std::chrono::milliseconds encoded_admission_wait{0};
    // Known source-owner/image metadata, separate from the existing pixel
    // ceiling. Allocator/control-block overhead is not a process RSS bound.
    std::size_t max_source_metadata_bytes = 2 * 1024 * 1024;
    // Queue the first image-candidate pack extent without reading its payload.
    // Only providers with an explicit owned pack stream can use this path.
    bool defer_packed_reads = false;
};
enum class SurfaceSourceMode { exact_png, image_candidates };
enum class SurfaceBindResult { ready, pending };
enum class SurfaceFailureStage { provider, decode, publish };
struct SurfaceFailure {
    std::string key;
    std::uint64_t generation = 0;
    SurfaceFailureStage stage = SurfaceFailureStage::decode;
    std::string message;
};
struct SurfaceStats {
    std::size_t active_resources = 0;
    std::size_t idle_resources = 0;
    std::size_t active_leases = 0;
    std::size_t retained_resources = 0;
    std::size_t retained_pixel_bytes = 0;
    std::size_t cached_pixel_bytes = 0;
    std::size_t idle_pixel_bytes = 0;
    std::size_t pending_jobs = 0;
    std::size_t queued_jobs = 0;
    std::size_t decoding_jobs = 0;
    std::size_t completed_jobs = 0;
    std::size_t cancelled_jobs = 0;
    std::size_t encoded_bytes = 0;
    std::size_t reserved_pixel_bytes = 0;
    std::size_t failures = 0;
    std::size_t dropped_failures = 0;
    bool stopped = false;
    // Completed requests still await an owner observation or pump. A retry has no pixels
    // and requires owner-only candidate lookup before the worker can continue.
    std::size_t completed_ready_jobs = 0;
    std::size_t completed_retry_jobs = 0;
    std::size_t completed_error_jobs = 0;
    // Live lazy gray views share the ordinary resource/byte admission budget.
    // Gray pixel capacity participates in cached/retained pixel totals;
    // view-node and descriptor storage is reported separately as metadata.
    std::size_t ordinary_mask_views = 0;
    std::size_t ordinary_mask_pixel_bytes = 0;
    std::size_t ordinary_mask_metadata_bytes = 0;
    // Cache aliases retired by purge/reset still charge held pixels and slots.
    std::size_t retired_resources = 0;
    std::size_t retired_pixel_bytes = 0;
    bool worker_running = false;
    std::size_t source_metadata_bytes = 0;
    std::size_t reserved_source_metadata_bytes = 0;
    std::size_t prepared_source_edits = 0;
    std::size_t prepared_source_outputs = 0;
};
enum class SurfaceAsyncMode { required, if_cache_room };
enum class SurfaceEncodedAdmission { async_queue, candidate_retry, synchronous_decode };
enum class SurfaceEncodedRejectionReason { would_block, oversized_candidate, timeout };
struct SurfaceEncodedRejection {
    // Diagnostics retain at most 2048 bytes of the normalized requested key.
    std::string key;
    bool key_truncated = false;
    std::uint64_t generation = 0;
    SurfaceEncodedAdmission admission = SurfaceEncodedAdmission::async_queue;
    SurfaceEncodedRejectionReason reason = SurfaceEncodedRejectionReason::would_block;
    std::size_t candidate_size = 0;
    std::size_t candidate_capacity = 0;
    std::size_t used_encoded_bytes = 0;
    std::size_t max_encoded_bytes = 0;
    std::uint64_t waited_ms = 0;
    SurfaceStats state;
};
struct SurfaceDiagnostics {
    SurfaceLimits limits;
    SurfaceStats stats;
    std::optional<SurfaceEncodedRejection> last_encoded_rejection;
    std::size_t dropped_diagnostics = 0;
    std::size_t encoded_admission_waits = 0;
    std::uint64_t encoded_admission_wait_milliseconds = 0;
};
struct SurfacePixelEdit : MutableRgbaPixels {
    SurfaceSourceFormat format = SurfaceSourceFormat::rgba;
};

// Serial host API. A private worker reads pinned pack extents and decodes owned
// bytes. Provider lookup, publication, GPU and Lua stay with the owner.
class SurfaceCache final {
public:
    using Image = std::shared_ptr<const RgbaImage>;
    using ImageBank = std::map<std::string, Image, std::less<>>;
    using Decoder = std::function<RgbaImage(std::string_view, ImageLimits)>;
    explicit SurfaceCache(std::shared_ptr<const Resources> resources,
        SurfaceLimits limits = {}, Decoder decoder = {},
        SurfaceSourceMode source_mode = SurfaceSourceMode::exact_png);
    // A bounded backing pool for immutable files. It shares the cache's
    // pixel and resource ledger but does not keep their retired names active.
    SurfaceCache(std::shared_ptr<const Resources> resources, SurfaceLimits limits,
        Decoder decoder, SurfaceSourceMode source_mode, std::size_t idle_file_bytes);
    ~SurfaceCache();
    SurfaceCache(const SurfaceCache&) = delete;
    SurfaceCache& operator=(const SurfaceCache&) = delete;
    SurfaceCache(SurfaceCache&&) = delete;
    SurfaceCache& operator=(SurfaceCache&&) = delete;

    // Each bind acquires one lease. Pending same-key jobs can be consumed with
    // a total five-second owner wait, including owner-only candidate retries.
    // A different synchronous decode waits at most five seconds for the codec.
    // A nonfront unfinished request drops its async preload binding; front
    // requests and already successful completions retain it. Cancelled worker
    // nodes are not the live front.
    Image bind(std::string_view key);
    // Shared consumer ownership, without a preload lease. Missing is null;
    // pending same-key requests use the same bounded owner completion path.
    Image load_image(std::string_view key, ImageLoadLimits limits = {});
    // Prepare immutable PNGs for upcoming ordinary consumers using two decode
    // lanes. Only owner-published idle entries are made available. Cache
    // pressure and undecodable or mutable files use the regular load_image path.
    std::size_t predecode_images(const std::vector<std::string>& keys, ImageLoadLimits limits = {});
    // Discard the unused entries at the end of ordered replay, including on
    // unwind. This owner-thread operation never takes or cancels a preload lease.
    void retire_unused_predecoded_images() noexcept;
    // Keep a previously loaded named image active for a committed file layer.
    // Scene copies may share this one attachment without adding preload leases.
    std::shared_ptr<const SurfaceLayerUse> retain_layer_image(const Image& image);
    SurfaceSource load_source(std::string_view key, ImageLoadLimits limits = {});
    SurfaceSource bind_source(std::string_view key);
    // Pure lookup of an already adopted source identity. Never constructs an
    // owner, publishes a worker result, reads a provider or acquires a lease.
    SurfaceSource source_for_image(const Image& image) const;
    // Admit an independently created typed source into this cache's existing
    // retirement ledger. A source has one live cache budget authority.
    void track_source(const SurfaceSource& source);

    class PreparedSourceOutput final {
    public:
        ~PreparedSourceOutput();
        PreparedSourceOutput(PreparedSourceOutput&&) noexcept;
        PreparedSourceOutput& operator=(PreparedSourceOutput&&) noexcept;
        PreparedSourceOutput(const PreparedSourceOutput&) = delete;
        PreparedSourceOutput& operator=(const PreparedSourceOutput&) = delete;
        // Consume a privately rendered mutable image. Publication to a Group
        // or Scene remains the caller's separate validated commit boundary.
        // An admitted output has no named manager lease; it participates in
        // the same retained-source ledger as decoded and edited sources.
        SurfaceSource commit(RgbaImage image);
        bool valid() const noexcept;
    private:
        friend class SurfaceCache;
        struct State;
        explicit PreparedSourceOutput(std::unique_ptr<State>) noexcept;
        std::unique_ptr<State> state_;
    };
    // Reserve the complete output capacity, source metadata and one resource
    // slot BEFORE raster allocation. Zero capacity means dense width*height*4;
    // the producer must keep its actual vector capacity within that ceiling.
    // Several nested passes can hold tokens simultaneously. No callback,
    // raster work, provider or decoder runs under the cache mutex.
    // Abandoning a token releases its reservation; no source is published.
    PreparedSourceOutput prepare_source_output(unsigned width, unsigned height,
        SurfaceSourceFormat format, std::size_t pixel_capacity = 0);
    // Consume the same winning cached/pending image and owner completion path.
    // A lazy ordinary-gray view preserves resource identity while live;
    // missing and non-gray stay distinct, with existing typed loader failures.
    OrdinaryMaskLoadResult load_mask(std::string_view key, ImageLoadLimits limits = {},
        RenderLimits render_limits = {}, std::string_view requested_resource = {});
    SurfaceBindResult bind_async(std::string_view key,
        SurfaceAsyncMode mode = SurfaceAsyncMode::required);
    // Owner observation adopts a matching terminal completion. Never reads a
    // provider candidate or invokes the decoder; retry attempts remain pending.
    Image find(std::string_view key) const;
    // Cancels a pending request, otherwise releases one lease; missing is false.
    bool unbind(std::string_view key);
    bool unbind(const Image& image);
    std::size_t reference_count(std::string_view key) const;
    std::size_t reference_count(const Image& image) const;
    // Owning snapshots of all named entries; references do not acquire leases.
    ImageBank active_images() const;
    ImageBank idle_images() const;
    bool purge_idle(std::string_view key);
    bool purge_idle(const Image& image);
    std::size_t purge_idle();
    // Unlink idle aliases that decoded the named resource, including requests
    // that omitted its extension. Active bindings and pending jobs survive.
    void purge_idle_resource(std::string_view resource);
    // Remove oldest idle aliases above the configured cache threshold. Held
    // images remain in the separate, bounded retirement accounting.
    std::size_t correct_cache();
    // Adopt terminal completions first, then cancel queued/decoding/retry work.
    std::size_t clear_pending();
    bool is_loading(std::optional<std::string_view> key = {}) const;
    // Serial retry/publication boundary; observations and synchronous consumers
    // can also adopt terminal results without publishing unrelated requests.
    std::size_t pump_results();
    // Optional bounded host wait; does not publish results or call providers.
    bool wait_for_results(std::chrono::milliseconds timeout);
    std::vector<SurfaceFailure> take_failures();
    SurfaceStats stats() const;
    // One owner/mutex snapshot. Does not publish, retry, read resources or consume
    // failures. The last rejection survives the Lua exception-string boundary.
    SurfaceDiagnostics diagnostics() const;
    // Stop/join preserves queued requests and finishes an in-flight decode.
    // start_loading resumes those same generations. shutdown is final.
    void stop_loading();
    void start_loading();

    class PreparedSourceEdit final {
    public:
        // Thread-affine to the cache's serial owner. Shared budget authority
        // keeps completion safe even after the SurfaceCache wrapper is closed.
        ~PreparedSourceEdit();
        PreparedSourceEdit(PreparedSourceEdit&&) noexcept;
        PreparedSourceEdit& operator=(PreparedSourceEdit&&) noexcept;
        PreparedSourceEdit(const PreparedSourceEdit&) = delete;
        PreparedSourceEdit& operator=(const PreparedSourceEdit&) = delete;
        SurfaceSource source() const;
        bool replaces_source() const noexcept;
        // Source samples are busy until finish or destruction. A throw after
        // mutable pixel access still publishes the partial edited snapshot and
        // invalidates once; old immutable Image/DrawList snapshots survive.
        // Fixed storage view; the kernel cannot resize the vector or rewrite
        // source dimensions through this interface.
        SurfacePixelEdit pixels();
        void finish() noexcept;
    private:
        friend class SurfaceCache;
        struct State;
        explicit PreparedSourceEdit(std::unique_ptr<State>) noexcept;
        std::unique_ptr<State> state_;
    };
    // Performs selected manager release/count and the zero-count cache purge
    // before preparing edit storage. These ordinary side effects do not roll
    // back on later failure. For COW the caller assigns source() to the actual
    // layer before calling the pixel kernel. No mutex is held across the kernel.
    PreparedSourceEdit prepare_source_edit(const SurfaceSource& source);

    class PreparedOwnerReset final {
    public:
        ~PreparedOwnerReset();
        PreparedOwnerReset(PreparedOwnerReset&&) noexcept;
        PreparedOwnerReset& operator=(PreparedOwnerReset&&) noexcept;
        PreparedOwnerReset(const PreparedOwnerReset&) = delete;
        PreparedOwnerReset& operator=(const PreparedOwnerReset&) = delete;
        // No allocation, provider/decoder/Lua call, join or image publication.
        // Cancels old generations and retires aliases/leases in existing nodes.
        void commit() noexcept;
        bool valid() const noexcept;
    private:
        friend class SurfaceCache;
        struct State;
        explicit PreparedOwnerReset(std::unique_ptr<State>) noexcept;
        std::unique_ptr<State> state_;
    };
    // Prepare only at the final serial commit boundary: the token owns the
    // cache mutex and rejects reentry until commit or destruction. Dropping it
    // leaves the live owner unchanged. The cache must outlive its token.
    PreparedOwnerReset prepare_owner_reset();
    void reset_owner();
    // Cancels outstanding work and joins. Existing images/leases remain readable.
    void shutdown();
private:
    Image load(std::string_view key, bool acquire_lease, ImageLoadLimits limits);
    struct Impl;
    std::shared_ptr<Impl> impl_;
};
}
