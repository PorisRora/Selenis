// SPDX-License-Identifier: GPL-3.0-or-later
#include "selenis/surfaces.hpp"
#include "image_load_request.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <future>
#include <iterator>
#include <limits>
#include <list>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace selenis {
namespace {
constexpr auto synchronous_wait_limit = std::chrono::seconds(5);
std::string checked_key(std::string_view value) {
    auto key = resource_key(value);
    if (key != value) throw std::invalid_argument("surface key must already be normalized");
    return key;
}
void check_limits(const SurfaceLimits& limits) {
    const auto& image = limits.image;
    if (!image.max_file_bytes || !image.max_dimension || !image.max_rgba_bytes || !image.max_chunks
        || !image.max_icc_bytes
        || !limits.max_resources || !limits.max_pending_jobs || !limits.max_encoded_bytes
        || !limits.max_pixel_bytes || !limits.max_failures || !limits.max_request_encoded_bytes
        || !limits.max_source_metadata_bytes)
        throw std::invalid_argument("surface limits must be positive except the idle budget");
    if (image.max_rgba_bytes > limits.max_pixel_bytes
        || limits.max_idle_pixel_bytes > limits.max_pixel_bytes)
        throw std::invalid_argument("surface image/idle budget exceeds the total pixel budget");
    if (limits.encoded_admission_wait.count() < 0
        || limits.encoded_admission_wait > std::chrono::seconds(5))
        throw std::invalid_argument("surface encoded admission wait must be between zero and 5000ms");
}
std::size_t validated_pixels(const RgbaImage& image, const ImageLimits& limits) {
    if (!image.width || !image.height || image.width > limits.max_dimension
        || image.height > limits.max_dimension)
        throw std::length_error("surface dimensions are outside the image limits");
    const auto width = static_cast<std::size_t>(image.width);
    const auto height = static_cast<std::size_t>(image.height);
    if (width > std::numeric_limits<std::size_t>::max() / height
        || width * height > std::numeric_limits<std::size_t>::max() / 4)
        throw std::length_error("surface pixel dimensions overflow");
    const auto bytes = width * height * 4;
    if (bytes > limits.max_rgba_bytes || image.pixels.capacity() > limits.max_rgba_bytes)
        throw std::length_error("surface pixels exceed the single image budget");
    if (image.pixels.size() != bytes)
        throw std::invalid_argument("surface decoder returned inconsistent RGBA pixels");
    return image.pixels.capacity();
}
ImageLoadLimits image_consumer_limits(const SurfaceLimits& limits, ImageLoadLimits requested) {
    if (!requested.image.max_file_bytes || !requested.image.max_dimension || !requested.image.max_rgba_bytes
        || !requested.image.max_chunks || !requested.image.max_icc_bytes || !requested.max_total_encoded_bytes)
        throw std::invalid_argument("surface consumer image limits must be positive");
    auto image = limits.image;
    image.max_file_bytes = std::min(image.max_file_bytes, requested.image.max_file_bytes);
    image.max_dimension = std::min(image.max_dimension, requested.image.max_dimension);
    image.max_rgba_bytes = std::min(image.max_rgba_bytes, requested.image.max_rgba_bytes);
    image.max_chunks = std::min(image.max_chunks, requested.image.max_chunks);
    image.max_icc_bytes = std::min(image.max_icc_bytes, requested.image.max_icc_bytes);
    return {image, std::min(limits.max_request_encoded_bytes, requested.max_total_encoded_bytes)};
}
std::size_t png_reservation_hint(const detail::ImageCandidate& candidate, const ImageLimits& limits) {
    char prefix[24];
    std::string_view header = candidate.encoded;
    if (candidate.packed_stream) {
        if (candidate.encoded_size() < sizeof(prefix)
            || candidate.packed_stream->read_at(0, prefix, sizeof(prefix)) != sizeof(prefix)) return 0;
        header = {prefix, sizeof(prefix)};
    }
    if (header.size() < sizeof(prefix) || header.substr(0, 8) != "\x89PNG\r\n\x1a\n"
        || header.substr(12, 4) != "IHDR") return 0;
    const auto be32 = [&](std::size_t start) {
        std::uint32_t value = 0;
        for (std::size_t i = start; i < start + 4; ++i)
            value = (value << 8) | static_cast<unsigned char>(header[i]);
        return value;
    };
    const auto width = be32(16), height = be32(20);
    if (!width || !height || width > limits.max_dimension || height > limits.max_dimension
        || width > limits.max_rgba_bytes / 4 / height) return 0;
    // The reservation uses the header size hint. The real decoder still
    // validates the entire PNG, structure, dimensions and allocated capacity.
    return std::size_t(width) * height * 4;
}
std::string_view read_candidate_bytes(const detail::ImageCandidate& candidate, std::unique_ptr<char[]>& payload) {
    if (!candidate.packed_stream || !candidate.encoded_size()) return candidate.encoded;
    payload.reset(new char[candidate.encoded_size()]);
    candidate.read_packed(payload.get());
    return {payload.get(), candidate.encoded_size()};
}
struct OperationGuard {
    bool& busy;
    const bool previous;
    explicit OperationGuard(bool& flag) : busy(flag), previous(flag) { busy = true; }
    ~OperationGuard() { busy = previous; }
};
SurfaceFailureStage image_failure_stage(std::exception_ptr error) noexcept {
    try { std::rethrow_exception(error); }
    catch (const ImageLoadError& caught) {
        if (caught.stage() == ImageLoadStage::decode) return SurfaceFailureStage::decode;
    } catch (...) {}
    return SurfaceFailureStage::provider;
}
}

struct SurfaceCache::Impl : std::enable_shared_from_this<SurfaceCache::Impl> {
    enum class JobState { queued, decoding, completed };
    struct MaskOwner {
        OrdinaryMaskImage value;
        Image source;
    };
    struct MaskView {
        std::weak_ptr<const OrdinaryMaskImage> mask;
        std::size_t pixels = 0, metadata = 0;
    };
    struct LayerUse final : SurfaceLayerUse {
        std::weak_ptr<Impl> cache;
        Image pixels;
        LayerUse(std::weak_ptr<Impl> owner, const Image& image) noexcept
            : SurfaceLayerUse(image.get()), cache(std::move(owner)), pixels(image) {}
        ~LayerUse();
    };

    struct Entry {
        Image image;
        std::size_t leases = 1;
        std::uint64_t idle_order = 0;
        // A winning candidate is not necessarily the requested cache key.
        // Like the existing key, this name is bounded by the resource slot.
        std::string resolved_name;
        std::list<MaskView> masks;
        bool retired = false;
        SurfaceSource source;
        std::size_t metadata = 0;
        std::weak_ptr<LayerUse> layer_use{};
        // Identity stays registered until the last owner's destructor settles.
        // It is compared under the cache lock and never dereferenced.
        const LayerUse* active_layer_use = nullptr;
        // Proof for decoded file pixels that outlive ordinary cache retirement.
        // The resolved key is kept separately in resolved_name.
        std::shared_ptr<const void> decoded_file_owner{};
        bool consumed_file = false;
        bool predecoded = false;
    };
    struct Job {
        std::string key;
        detail::ImageCandidate candidate;
        std::unique_ptr<detail::ImageLoadRequest> request;
        std::uint64_t generation = 0;
        JobState state = JobState::queued;
        bool cancelled = false;
        std::shared_ptr<RgbaImage> image;
        std::exception_ptr error;
        std::size_t encoded_capacity = 0;
        std::size_t pixel_capacity = 0;
        std::size_t encoded_size = 0;
        std::string resolved_name;
        SurfaceAsyncMode mode = SurfaceAsyncMode::required;
        SurfaceFailureStage error_stage = SurfaceFailureStage::decode;
        std::shared_ptr<const void> decoded_file_owner{};
    };
    std::shared_ptr<const Resources> resources;
    SurfaceLimits limits;
    const std::size_t idle_file_bytes;
    Decoder decoder;
    SurfaceSourceMode source_mode;
    const std::thread::id owner = std::this_thread::get_id();
    mutable std::mutex mutex;
    std::timed_mutex decoder_mutex;
    std::condition_variable changed;
    std::thread worker;
    // Retiring an alias never needs a new allocation. Old held versions and a
    // newly loaded version of the same name can coexist in these stable nodes.
    std::multimap<std::string, Entry, std::less<>> cache;
    // Stable nodes let the worker return without allocating a completion queue.
    std::list<Job> jobs;
    std::vector<SurfaceFailure> failures;
    std::size_t dropped_failures = 0;
    std::optional<SurfaceEncodedRejection> last_encoded_rejection;
    std::size_t dropped_diagnostics = 0;
    std::size_t encoded_admission_waits = 0;
    std::uint64_t encoded_admission_wait_milliseconds = 0;
    std::size_t encoded_bytes = 0;
    std::size_t reserved_pixels = 0;
    std::size_t cached_pixels = 0;
    std::size_t mask_views = 0, mask_pixels = 0, mask_metadata = 0;
    std::size_t source_metadata = 0, reserved_source_metadata = 0, prepared_source_edits = 0;
    std::size_t prepared_source_outputs = 0;
    std::size_t reserved_source_slots = 0;
    std::size_t leases = 0;
    std::uint64_t generation = 0;
    std::uint64_t idle_order = 0;
    bool stopped = false;
    bool worker_stopped = false;
    bool busy = false;

    struct SyncReservation {
        Impl& self;
        std::size_t encoded;
        std::size_t pixels;
        bool active = true;
        SyncReservation(Impl& cache_owner, const std::string& key, std::uint64_t id,
                        std::size_t size, std::size_t capacity, std::size_t maximum)
            : self(cache_owner), encoded(capacity), pixels(0) {
            std::lock_guard<std::mutex> lock(self.mutex);
            if (encoded > self.limits.max_encoded_bytes - self.encoded_bytes) {
                self.record_encoded_rejection(key, id, SurfaceEncodedAdmission::synchronous_decode,
                    size, capacity, capacity > self.limits.max_encoded_bytes
                        ? SurfaceEncodedRejectionReason::oversized_candidate
                        : SurfaceEncodedRejectionReason::would_block, 0);
                throw std::length_error("surface encoded buffer capacity limit exceeded");
            }
            pixels = self.make_pixel_room(maximum);
            self.encoded_bytes += encoded;
            self.reserved_pixels += pixels;
        }
        void release_locked() {
            self.encoded_bytes -= encoded;
            self.reserved_pixels -= pixels;
            active = false;
            self.changed.notify_all();
        }
        ~SyncReservation() {
            if (active) {
                std::lock_guard<std::mutex> lock(self.mutex);
                release_locked();
            }
        }
    };

    Impl(std::shared_ptr<const Resources> source, SurfaceLimits budget, Decoder codec,
         SurfaceSourceMode mode, std::size_t file_budget)
        : resources(std::move(source)), limits(budget),
          idle_file_bytes(file_budget),
          decoder(std::move(codec)), source_mode(mode) {
        if (!resources) throw std::invalid_argument("surface resources are null");
        check_limits(limits);
        if (idle_file_bytes > limits.max_pixel_bytes)
            throw std::invalid_argument("decoded file cache capacity exceeds the total pixel budget");
        if (mode != SurfaceSourceMode::exact_png && mode != SurfaceSourceMode::image_candidates)
            throw std::invalid_argument("invalid surface source mode");
        if (mode == SurfaceSourceMode::image_candidates && decoder)
            throw std::invalid_argument("image candidates cannot use an injected Surface decoder");
        if (!decoder) decoder = decode_png_rgba;
        failures.reserve(limits.max_failures);
        worker = std::thread([this] { work(); });
    }
    ~Impl() { stop(); }
    void check_owner() const {
        if (owner != std::this_thread::get_id())
            throw std::logic_error("surface API must run on its serial owner thread");
        if (busy) throw std::logic_error("surface API cannot reenter a provider or synchronous decoder");
    }
    void require_running() const {
        if (stopped) throw std::logic_error("surface cache has shut down");
    }
    std::uint64_t next_generation() {
        if (generation == std::numeric_limits<std::uint64_t>::max())
            throw std::length_error("surface generation exhausted");
        return ++generation;
    }
    auto current_job(std::string_view key) {
        return std::find_if(jobs.begin(), jobs.end(), [&](const Job& job) {
            return !job.cancelled && job.key == key;
        });
    }
    auto current_entry(std::string_view key) {
        const auto range = cache.equal_range(key);
        const auto found = std::find_if(range.first, range.second, [](const auto& row) {
            return !row.second.retired;
        });
        return found == range.second ? cache.end() : found;
    }
    auto current_entry(const Image& image) {
        return std::find_if(cache.begin(), cache.end(), [&](const auto& row) {
            return !row.second.retired && row.second.image == image;
        });
    }
    bool held(const Entry& entry) const noexcept {
        const auto internal_images = 1L + (entry.source && entry.source->owns_rgba(entry.image.get()) ? 1L : 0L);
        return entry.image.use_count() > internal_images
            || (entry.source && entry.source.use_count() > 1);
    }
    bool keeps_file_pixels(const Entry& entry) const noexcept {
        return entry.consumed_file && entry.decoded_file_owner
            && entry.image->pixels.capacity() <= idle_file_bytes;
    }
    auto erase_entry(std::multimap<std::string, Entry, std::less<>>::iterator entry) noexcept {
        cached_pixels -= entry->second.image->pixels.capacity();
        source_metadata -= entry->second.metadata;
        return cache.erase(entry);
    }
    void admit_source_metadata(std::size_t bytes) const {
        if (source_metadata > limits.max_source_metadata_bytes
            || reserved_source_metadata > limits.max_source_metadata_bytes-source_metadata
            || bytes > limits.max_source_metadata_bytes-source_metadata-reserved_source_metadata)
            throw std::length_error("surface source metadata limit exceeded");
    }
    void collect_mask_views(Entry& entry) noexcept {
        for (auto view=entry.masks.begin(); view!=entry.masks.end();) {
            if (!view->mask.expired()) { ++view; continue; }
            cached_pixels-=view->pixels; mask_pixels-=view->pixels;
            mask_metadata-=view->metadata; --mask_views;
            view=entry.masks.erase(view);
        }
    }
    void collect_mask_views() noexcept {
        for (auto entry = cache.begin(); entry != cache.end();) {
            collect_mask_views(entry->second);
            if (entry->second.retired && !keeps_file_pixels(entry->second) && !held(entry->second))
                entry = erase_entry(entry);
            else ++entry;
        }
    }
    std::size_t available_pixels() const noexcept {
        if (cached_pixels > limits.max_pixel_bytes
            || reserved_pixels > limits.max_pixel_bytes-cached_pixels) return 0;
        const auto available=limits.max_pixel_bytes-cached_pixels-reserved_pixels;
        return mask_metadata > available ? 0 : available-mask_metadata;
    }
    std::size_t active_count() {
        collect_mask_views();
        return mask_views + static_cast<std::size_t>(std::count_if(cache.begin(), cache.end(), [&](const auto& row) {
            return row.second.leases != 0 || held(row.second);
        }));
    }
    std::size_t pending_count() const {
        return reserved_source_slots + static_cast<std::size_t>(std::count_if(jobs.begin(), jobs.end(), [](const Job& job) {
            return !job.cancelled;
        }));
    }
    SurfaceStats stats_locked() {
        collect_mask_views();
        SurfaceStats result;
        for (const auto& row : cache) {
            if (row.second.retired) {
                ++result.retired_resources;
                result.retired_pixel_bytes += row.second.image->pixels.capacity();
            } else if (row.second.leases) ++result.active_resources;
            else ++result.idle_resources;
            if (held(row.second)) {
                ++result.retained_resources;
                result.retained_pixel_bytes += row.second.image->pixels.capacity();
            }
        }
        for (const auto& job : jobs) {
            if (job.cancelled) ++result.cancelled_jobs;
            else ++result.pending_jobs;
            if (job.state == JobState::queued) ++result.queued_jobs;
            else if (job.state == JobState::decoding) ++result.decoding_jobs;
            else {
                ++result.completed_jobs;
                if (job.error) ++result.completed_error_jobs;
                else if (job.image) ++result.completed_ready_jobs;
                else if (job.request) ++result.completed_retry_jobs;
            }
        }
        result.active_leases = leases;
        result.active_resources+=mask_views;
        result.retained_resources+=mask_views;
        result.retained_pixel_bytes+=mask_pixels;
        result.ordinary_mask_views=mask_views;
        result.ordinary_mask_pixel_bytes=mask_pixels;
        result.ordinary_mask_metadata_bytes=mask_metadata;
        result.cached_pixel_bytes = cached_pixels;
        result.idle_pixel_bytes = evictable_pixels();
        result.encoded_bytes = encoded_bytes;
        result.reserved_pixel_bytes = reserved_pixels;
        result.failures = failures.size();
        result.dropped_failures = dropped_failures;
        result.stopped = stopped;
        result.worker_running = !stopped && !worker_stopped;
        result.source_metadata_bytes = source_metadata;
        result.reserved_source_metadata_bytes = reserved_source_metadata;
        result.prepared_source_edits = prepared_source_edits;
        result.prepared_source_outputs = prepared_source_outputs;
        return result;
    }
    void record_encoded_rejection(std::string_view key, std::uint64_t id,
                                  SurfaceEncodedAdmission admission,
                                  std::size_t size, std::size_t capacity,
                                  SurfaceEncodedRejectionReason reason, std::uint64_t waited_ms) noexcept {
        try {
            SurfaceEncodedRejection record;
            record.key.assign(key.data(), std::min<std::size_t>(key.size(), 2048));
            record.key_truncated = key.size() > 2048;
            record.generation = id;
            record.admission = admission;
            record.reason = reason;
            record.candidate_size = size;
            record.candidate_capacity = capacity;
            record.used_encoded_bytes = encoded_bytes;
            record.max_encoded_bytes = limits.max_encoded_bytes;
            record.waited_ms = waited_ms;
            record.state = stats_locked();
            last_encoded_rejection = std::move(record);
        } catch (...) {
            if (dropped_diagnostics != std::numeric_limits<std::size_t>::max()) ++dropped_diagnostics;
        }
    }
    void admit_encoded(std::string_view key, std::uint64_t id,
                       SurfaceEncodedAdmission admission, std::size_t size, std::size_t capacity,
                       std::unique_lock<std::mutex>& lock,
                       std::optional<std::chrono::steady_clock::time_point> owner_deadline = {}) {
        const auto fits = [&] {
            if (capacity > limits.max_encoded_bytes - encoded_bytes) return false;
            if (!limits.defer_packed_reads) return true;
            const auto remaining = limits.max_encoded_bytes - encoded_bytes - capacity;
            // A later owned buffer must leave space for an earlier pack extent.
            // Otherwise the worker could need bytes only a later job releases.
            return std::none_of(jobs.begin(), jobs.end(), [remaining](const Job& job) {
                return job.state == JobState::queued && job.candidate.packed_stream
                    && job.encoded_size > remaining;
            });
        };
        if (fits()) return;
        auto reason = capacity > limits.max_encoded_bytes
            ? SurfaceEncodedRejectionReason::oversized_candidate
            : SurfaceEncodedRejectionReason::would_block;
        std::uint64_t waited_ms = 0;
        if (capacity <= limits.max_encoded_bytes && limits.encoded_admission_wait.count()) {
            const auto started = std::chrono::steady_clock::now();
            auto deadline = started + limits.encoded_admission_wait;
            if (owner_deadline) deadline = std::min(deadline, *owner_deadline);
            if (encoded_admission_waits != std::numeric_limits<std::size_t>::max()) ++encoded_admission_waits;
            // Only the worker releases bytes here. The owner retains one bounded
            // staged candidate; it does not publish, query Lua or read another file.
            changed.wait_until(lock, deadline, [&] {
                return stopped || fits();
            });
            waited_ms = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started).count());
            encoded_admission_wait_milliseconds += std::min(waited_ms,
                std::numeric_limits<std::uint64_t>::max() - encoded_admission_wait_milliseconds);
            require_running();
            if (fits()) return;
            reason = SurfaceEncodedRejectionReason::timeout;
        }
        record_encoded_rejection(key, id, admission, size, capacity, reason, waited_ms);
        throw std::length_error("surface encoded queue capacity limit exceeded");
    }
    void admit() {
        if (jobs.size() >= limits.max_pending_jobs)
            throw std::length_error("surface outstanding job limit exceeded");
        const auto pending = pending_count();
        if (pending >= limits.max_resources || active_count() >= limits.max_resources - pending)
            throw std::length_error("surface resource limit exceeded");
    }
    void check_cached_slot(const Entry& entry) {
        if (!entry.leases && !held(entry)) {
            const auto pending = pending_count();
            if (pending >= limits.max_resources || active_count() >= limits.max_resources - pending)
                throw std::length_error("surface resource slot is reserved by pending work");
        }
    }
    Image acquire(Entry& entry) {
        if (leases == std::numeric_limits<std::size_t>::max()
            || entry.leases == std::numeric_limits<std::size_t>::max())
            throw std::length_error("surface lease count overflow");
        check_cached_slot(entry);
        ++entry.leases;
        ++leases;
        return entry.image;
    }
    void record_failure(std::string_view key, std::uint64_t id,
        SurfaceFailureStage stage, std::exception_ptr error) noexcept {
        try {
            if (failures.size() >= limits.max_failures) throw std::length_error("failure log full");
            std::string message = "non-standard surface exception";
            try { if (error) std::rethrow_exception(error); }
            catch (const std::exception& caught) {
                const std::string_view text(caught.what());
                message.assign(text.data(), std::min<std::size_t>(text.size(), 2048));
            } catch (...) {}
            failures.push_back({std::string(key), id, stage, std::move(message)});
        } catch (...) {
            if (dropped_failures != std::numeric_limits<std::size_t>::max()) ++dropped_failures;
        }
    }
    std::optional<std::string> read(const std::string& key, std::uint64_t id,
                                    bool required = true, bool log_failure = true) {
        try {
            auto bytes = resources->read(key);
            if (!bytes) {
                if (required) throw SurfaceMissingError();
                return {};
            }
            if (bytes->size() > limits.image.max_file_bytes)
                throw std::length_error("surface encoded file limit exceeded");
            return bytes;
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex);
            if (log_failure) record_failure(key, id, SurfaceFailureStage::provider, std::current_exception());
            throw;
        }
    }
    std::optional<detail::ImageCandidate> read_candidate(detail::ImageLoadRequest& request, const std::string& key,
        std::uint64_t id, bool required = true, bool log_failure = true) {
        try {
            auto candidate = request.next();
            if (!candidate && required) throw SurfaceMissingError();
            return candidate;
        } catch (...) {
            const auto error = std::current_exception();
            std::lock_guard<std::mutex> lock(mutex);
            if (log_failure) record_failure(key, id, image_failure_stage(error), error);
            throw;
        }
    }
    std::shared_ptr<RgbaImage> decode(std::string_view bytes, ImageLimits image_limits) {
        auto image = decoder(bytes, image_limits);
        validated_pixels(image, image_limits);
        return std::make_shared<RgbaImage>(std::move(image));
    }
    auto erase_job(std::list<Job>::iterator job) {
        encoded_bytes -= job->encoded_capacity;
        reserved_pixels -= job->pixel_capacity;
        return jobs.erase(job);
    }
    // Clear only this named alias. Retired nodes retain accounting for live
    // Scene/DrawList/mask owners. Ordinary file loading can reattach retained
    // pixels after verifying the current immutable resource.
    auto retire_entry(std::multimap<std::string, Entry, std::less<>>::iterator entry,
                      bool keep_file_identity = false) noexcept {
        auto& value = entry->second;
        if (!keep_file_identity || idle_order == std::numeric_limits<std::uint64_t>::max())
            value.decoded_file_owner.reset();
        leases -= value.leases;
        value.leases = 0;
        collect_mask_views(value);
        if (keeps_file_pixels(value)) value.idle_order = ++idle_order;
        else if (!held(value)) return erase_entry(entry);
        value.retired = true;
        return std::next(entry);
    }
    std::shared_ptr<const void> immutable_file_owner(std::string_view resolved) const {
        const auto file = resources->immutable_identity(resolved);
        return file && file->key == resolved ? file->owner : nullptr;
    }
    auto retained_file(std::string_view key, std::string_view resolved,
                       const std::shared_ptr<const void>& file_owner, ImageLimits image_limits) {
        const auto range = cache.equal_range(key);
        for (auto it = range.first; it != range.second; ++it) {
            const auto& entry = it->second;
            if (entry.retired && entry.decoded_file_owner == file_owner && entry.resolved_name == resolved
                && entry.source && !entry.source->editing() && entry.source->owns_rgba(entry.image.get())
                && (held(entry) || keeps_file_pixels(entry))
                && entry.image->width <= image_limits.max_dimension && entry.image->height <= image_limits.max_dimension
                && entry.image->pixels.capacity() <= image_limits.max_rgba_bytes) return it;
        }
        return cache.end();
    }
    Image revive_retained_file(std::string_view key, const detail::ImageCandidate& candidate,
                              const std::shared_ptr<const void>& file_owner, ImageLimits image_limits,
                              bool acquire_lease) {
        std::lock_guard<std::mutex> lock(mutex);
        const auto encoded_capacity = candidate.packed_stream ? 0 : candidate.encoded.capacity();
        if ((!acquire_lease && idle_order == std::numeric_limits<std::uint64_t>::max())
            || encoded_capacity > limits.max_encoded_bytes - encoded_bytes) return {};
        const auto it = retained_file(key, candidate.key, file_owner, image_limits);
        if (it == cache.end()) return {};
        // The storage and its resource slot are already charged. Retire
        // the name normally again when the new layer releases the image.
        auto& entry = it->second;
        const Image retained = entry.image;
        if (acquire_lease) (void)acquire(entry);
        else {
            entry.idle_order = ++idle_order;
            entry.consumed_file = true;
        }
        entry.retired = false;
        return retained;
    }
    // Compatibility threshold usage includes a successful worker result before
    // its owner adopts the cache entry. Hard admission separately charges all
    // reservations, retired held images and mask storage. Call under mutex;
    // publication transfers a completed job to the cache before erasing it,
    // without a threshold query between those two operations.
    std::size_t threshold_pixels() const noexcept {
        std::size_t result = 0;
        for (const auto& row : cache)
            if (!row.second.retired) result += row.second.image->pixels.capacity();
        for (const auto& job : jobs)
            if (!job.cancelled && job.state == JobState::completed && !job.error && job.image)
                result += job.image->pixels.capacity();
        return result;
    }
    auto oldest_idle(bool only_unheld) {
        auto oldest = cache.end();
        for (auto entry = cache.begin(); entry != cache.end(); ++entry) {
            const auto& value = entry->second;
            const bool eligible = !value.retired || (only_unheld && keeps_file_pixels(value));
            if (eligible && !value.leases && !value.active_layer_use
                && (!only_unheld || !held(value))
                && (oldest == cache.end() || value.idle_order < oldest->second.idle_order)) oldest = entry;
        }
        return oldest;
    }
    void cancel(std::list<Job>::iterator job) {
        if (job->state == JobState::decoding) job->cancelled = true;
        else erase_job(job);
    }
    void idle_or_retire(std::multimap<std::string, Entry, std::less<>>::iterator found,
                        bool keep_file_identity = false) {
        if (threshold_pixels() > limits.max_idle_pixel_bytes
            || idle_order == std::numeric_limits<std::uint64_t>::max())
            retire_entry(found, keep_file_identity);
        else found->second.idle_order = ++idle_order;
        trim_idle();
    }
    void release_layer_use(const LayerUse* use) noexcept {
        std::lock_guard<std::mutex> lock(mutex);
        const auto found = std::find_if(cache.begin(), cache.end(), [&](const auto& row) {
            return row.second.active_layer_use == use;
        });
        if (found == cache.end()) return;
        auto& entry = found->second;
        entry.active_layer_use = nullptr;
        entry.layer_use.reset();
        if (!entry.retired && !entry.leases) idle_or_retire(found, true);
    }
    bool release_entry(std::multimap<std::string, Entry, std::less<>>::iterator found) {
        if (found == cache.end() || !found->second.leases) return false;
        auto& entry = found->second;
        if (entry.leases == 1 && idle_order == std::numeric_limits<std::uint64_t>::max())
            throw std::length_error("surface idle order exhausted");
        --entry.leases;
        --leases;
        if (!entry.leases) idle_or_retire(found, idle_file_bytes != 0);
        return true;
    }
    ImageBank image_bank(bool active) {
        publish_ready();
        collect_mask_views();
        ImageBank result;
        for (const auto& row : cache) {
            if (row.second.retired || bool(row.second.leases) != active) continue;
            check_cached_slot(row.second);
            result.emplace(row.first, row.second.image);
        }
        return result;
    }
    bool evict_oldest_idle() {
        collect_mask_views();
        const auto oldest = oldest_idle(true);
        if (oldest == cache.end()) return false;
        retire_entry(oldest);
        return true;
    }
    std::size_t make_pixel_room(std::size_t maximum) {
        collect_mask_views();
        // Drain as many unheld idle aliases as this reservation needs. A zero
        // lease count alone is insufficient: Scene/source/DrawList owners keep
        // both named and retired pixels charged until their last release.
        while (maximum > available_pixels()) {
            if (!evict_oldest_idle()) break;
        }
        const auto available = std::min(maximum, available_pixels());
        if (!available) throw std::length_error("surface pixel budget is exhausted");
        return available;
    }
    std::size_t evictable_pixels() const {
        std::size_t bytes = 0;
        for (const auto& row : cache)
            if ((!row.second.retired || keeps_file_pixels(row.second)) && !row.second.leases && !row.second.active_layer_use
                && !held(row.second))
                bytes += row.second.image->pixels.capacity();
        return bytes;
    }
    void trim_idle() {
        collect_mask_views();
        if (idle_file_bytes) {
            // Charge retained file entries even while a frame still owns them.
            // The frame can finish without another cache call.
            std::size_t file_bytes = 0;
            for (const auto& row : cache)
                if (row.second.retired && keeps_file_pixels(row.second))
                    file_bytes += row.second.image->pixels.capacity();
            while (file_bytes > idle_file_bytes) {
                auto oldest = cache.end();
                for (auto entry = cache.begin(); entry != cache.end(); ++entry)
                    if (entry->second.retired && keeps_file_pixels(entry->second)
                        && (oldest == cache.end() || entry->second.idle_order < oldest->second.idle_order))
                        oldest = entry;
                file_bytes -= oldest->second.image->pixels.capacity();
                retire_entry(oldest);
            }
        }
        while (evictable_pixels() > std::max(limits.max_idle_pixel_bytes, idle_file_bytes)
            || cache.size() > limits.max_resources-mask_views) {
            if (!evict_oldest_idle()) break;
        }
    }
    std::size_t correct_cache_locked() noexcept {
        collect_mask_views();
        std::size_t count = 0;
        while (threshold_pixels() > limits.max_idle_pixel_bytes) {
            const auto entry = oldest_idle(false);
            if (entry == cache.end()) break;
            retire_entry(entry, true);
            ++count;
        }
        if (idle_file_bytes) trim_idle();
        return count;
    }
    bool complete() const {
        return std::any_of(jobs.begin(), jobs.end(), [](const Job& job) {
            return !job.cancelled && job.state == JobState::completed;
        });
    }
    Image publish_job(Job& job, const ImageLimits& image_limits, std::size_t count, bool consumed_file = false) {
        if (!job.image) throw std::logic_error("surface completion has no image");
        validated_pixels(*job.image, image_limits);
        const auto pending = pending_count();
        if (pending > limits.max_resources || active_count() > limits.max_resources - pending)
            throw std::length_error("surface resource publication limit exceeded");
        if (count > std::numeric_limits<std::size_t>::max() - leases)
            throw std::length_error("surface lease count overflow");
        if (!count && idle_order == std::numeric_limits<std::uint64_t>::max())
            throw std::length_error("surface idle order exhausted");
        if (current_entry(job.key) != cache.end())
            throw std::logic_error("surface publication collides with a cached resource");
        const auto metadata = SurfaceSourceOwner::rgba_metadata_bytes();
        admit_source_metadata(metadata);
        auto source = SurfaceSourceOwner::from_owned_rgba(job.image, SurfaceSourceFormat::rgba, image_limits);
        source->bind_authority(shared_from_this());
        auto entry = cache.emplace(job.key, Entry{job.image, count, count ? 0 : idle_order + 1,
            job.resolved_name,{},false,std::move(source),metadata});
        entry->second.decoded_file_owner = job.decoded_file_owner;
        entry->second.consumed_file = consumed_file;
        cached_pixels += job.image->pixels.capacity();
        source_metadata += metadata;
        leases += count;
        if (!count) ++idle_order;
        trim_idle();
        return job.image;
    }
    // Adopt terminal results at an owner observation boundary. This never
    // reads another candidate: retries still require the explicit owner pump.
    std::size_t publish_ready(std::optional<std::string_view> key = {}) {
        OperationGuard operation(busy);
        std::size_t published = 0;
        for (auto job = jobs.begin(); job != jobs.end();) {
            if (job->cancelled || job->state != JobState::completed
                || (key && job->key != *key) || (!job->error && !job->image)) { ++job; continue; }
            const auto current = current_job(job->key);
            if (current != jobs.end() && current->generation == job->generation) {
                if (job->error) record_failure(job->key, job->generation, job->error_stage, job->error);
                else {
                    try { publish_job(*job, limits.image, 1); ++published; }
                    catch (...) { record_failure(job->key, job->generation, SurfaceFailureStage::publish,
                                                std::current_exception()); }
                }
            }
            job = erase_job(job);
        }
        return published;
    }
    void retry_candidate(Job& job, std::unique_lock<std::mutex>& lock,
                         std::optional<std::chrono::steady_clock::time_point> owner_deadline = {}) {
        // A completed attempt owns no decoder activity. Only the serial owner
        // fetches the next candidate, preserving the same request and generation.
        std::optional<detail::ImageCandidate> candidate;
        std::shared_ptr<const void> decoded_file_owner;
        std::exception_ptr error;
        lock.unlock();
        try {
            candidate = read_candidate(*job.request, job.key, job.generation, true, false);
            if (idle_file_bytes && !limits.image.max_preparation_bytes)
                decoded_file_owner = immutable_file_owner(candidate->key);
        }
        catch (...) { error = std::current_exception(); }
        lock.lock();
        if (error) {
            record_failure(job.key, job.generation, image_failure_stage(error), error);
            std::rethrow_exception(error);
        }
        try {
            const auto capacity = candidate->encoded.capacity();
            admit_encoded(job.key, job.generation, SurfaceEncodedAdmission::candidate_retry,
                          candidate->encoded.size(), capacity, lock, owner_deadline);
            job.encoded_size = candidate->encoded.size();
            job.candidate = std::move(*candidate);
            job.decoded_file_owner = std::move(decoded_file_owner);
            job.encoded_capacity = capacity;
            encoded_bytes += capacity;
            job.state = JobState::queued;
        } catch (...) {
            record_failure(job.key, job.generation, SurfaceFailureStage::publish, std::current_exception());
            throw;
        }
        changed.notify_all();
    }
    Image bind_pending(const std::string& key, std::uint64_t id, ImageLoadLimits requested,
                       bool acquire_lease, bool keep_async_lease, std::unique_lock<std::mutex>& lock) {
        // Owned jobs already checked these limits. Tighter structural limits
        // cannot be inferred from RGBA alone without rereading/redecoding.
        if (requested.image.max_file_bytes < limits.image.max_file_bytes
            || requested.image.max_chunks < limits.image.max_chunks
            || requested.image.max_icc_bytes < limits.image.max_icc_bytes
            || requested.max_total_encoded_bytes < limits.max_request_encoded_bytes)
            throw std::length_error("pending surface cannot validate tighter encoded or structure limits");
        OperationGuard operation(busy);
        // This total owner-wait bound is project policy, not a native timeout.
        const auto deadline = std::chrono::steady_clock::now() + synchronous_wait_limit;
        const auto timeout = [&] {
            // The nonfront native path removes the pending async binding before
            // synchronous loading. A timed-out adoption cannot later publish it.
            const auto job = current_job(key);
            if (!keep_async_lease && job != jobs.end() && job->generation == id) {
                cancel(job);
                changed.notify_all();
            }
            throw std::runtime_error("surface request exceeded the synchronous wait limit: " + key);
        };
        for (;;) {
            require_running();
            if (std::chrono::steady_clock::now() >= deadline) timeout();
            auto job = current_job(key);
            if (job == jobs.end() || job->generation != id)
                throw std::logic_error("surface request changed during synchronous bind");
            if (job->state != JobState::completed) {
                if (!changed.wait_until(lock, deadline, [&] {
                    const auto current = current_job(key);
                    return stopped || current == jobs.end()
                        || current->generation != id || current->state == JobState::completed;
                })) timeout();
                continue;
            }
            if (job->error) {
                const auto error = job->error;
                record_failure(key, id, job->error_stage, error);
                erase_job(job);
                std::rethrow_exception(error);
            }
            if (!job->image && job->request) {
                try { retry_candidate(*job, lock, deadline); }
                catch (...) { erase_job(job); throw; }
                continue;
            }
            try {
                if (job->encoded_size > requested.image.max_file_bytes
                    || (!job->request && job->encoded_size > requested.max_total_encoded_bytes))
                    throw ImageLoadError(ImageLoadErrorCode::budget_exceeded, ImageLoadStage::provider,
                        key, "surface encoded consumer budget exceeded");
                // A front request completes its async binding. A later request
                // drops that binding, matching native queue cancellation before
                // synchronous loading. Ordinary consumers only share pixels.
                const auto count = std::size_t{keep_async_lease ? 1u : 0u}
                    + std::size_t{acquire_lease ? 1u : 0u};
                auto image = publish_job(*job, requested.image, count, !acquire_lease);
                erase_job(job);
                return image;
            } catch (...) {
                record_failure(key, id, SurfaceFailureStage::publish, std::current_exception());
                erase_job(job);
                throw;
            }
        }
    }
    void work() {
        std::unique_lock<std::mutex> lock(mutex);
        for (;;) {
            changed.wait(lock, [&] {
                return stopped || worker_stopped || std::any_of(jobs.begin(), jobs.end(), [](const Job& job) {
                    return job.state == JobState::queued;
                });
            });
            if (stopped || worker_stopped) return;
            auto job = std::find_if(jobs.begin(), jobs.end(), [](const Job& value) {
                return value.state == JobState::queued;
            });
            if (job->mode == SurfaceAsyncMode::if_cache_room
                && threshold_pixels() >= limits.max_idle_pixel_bytes) {
                erase_job(job);
                changed.notify_all();
                continue;
            }
            const bool packed = bool(job->candidate.packed_stream);
            if (packed && job->encoded_size > limits.max_encoded_bytes - encoded_bytes) {
                // Still queued, so cancellation or stop can proceed while a
                // synchronous consumer holds the temporary bytes.
                changed.wait(lock);
                continue;
            }
            job->state = JobState::decoding;
            if (packed) {
                job->encoded_capacity = job->encoded_size;
                encoded_bytes += job->encoded_capacity;
            }
            std::shared_ptr<RgbaImage> image;
            std::exception_ptr error;
            auto error_stage = SurfaceFailureStage::decode;
            auto image_limits = limits.image;
            try {
                job->pixel_capacity = make_pixel_room(image_limits.max_rgba_bytes);
                reserved_pixels += job->pixel_capacity;
                image_limits.max_rgba_bytes = job->pixel_capacity;
            } catch (...) { error = std::current_exception(); }
            lock.unlock();
            std::unique_lock<std::timed_mutex> codec_lock(decoder_mutex, std::defer_lock);
            try {
                if (!error) {
                    std::unique_ptr<char[]> payload;
                    if (packed && job->encoded_size) error_stage = SurfaceFailureStage::provider;
                    const auto bytes = read_candidate_bytes(job->candidate, payload);
                    error_stage = SurfaceFailureStage::decode;
                    codec_lock.lock();
                    if (job->request) {
                        if (auto decoded = job->request->decode(job->candidate, bytes, job->pixel_capacity)) {
                            validated_pixels(decoded->image, image_limits);
                            image = std::make_shared<RgbaImage>(std::move(decoded->image));
                        }
                    } else image = decode(job->candidate.encoded, image_limits);
                }
            } catch (...) { error = std::current_exception(); }
            lock.lock();
            if (stopped || job->cancelled) {
                image.reset();
                erase_job(job);
            } else {
                reserved_pixels -= job->pixel_capacity;
                job->pixel_capacity = image ? image->pixels.capacity() : 0;
                reserved_pixels += job->pixel_capacity;
                job->image = std::move(image);
                if (job->image) job->resolved_name=std::move(job->candidate.key);
                job->error = error;
                job->error_stage = error_stage;
                encoded_bytes -= job->encoded_capacity;
                job->encoded_capacity = 0;
                std::string{}.swap(job->candidate.encoded);
                job->candidate.packed_stream.reset();
                job->state = JobState::completed;
            }
            // A synchronous decoder sees released bytes and the actual completed
            // pixel capacity, rather than a finished attempt's maximum reserve.
            if (codec_lock.owns_lock()) codec_lock.unlock();
            changed.notify_all();
        }
    }
    void stop() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopped = true;
            worker_stopped = true;
            for (auto job = jobs.begin(); job != jobs.end();) {
                if (job->state == JobState::decoding) { job->cancelled = true; ++job; }
                else job = erase_job(job);
            }
        }
        changed.notify_all();
        if (worker.joinable()) worker.join();
    }
    void reset_owner_locked() noexcept {
        for (auto job = jobs.begin(); job != jobs.end();) {
            if (job->state == JobState::decoding) { job->cancelled = true; ++job; }
            else job = erase_job(job);
        }
        for (auto entry = cache.begin(); entry != cache.end();) {
            entry = retire_entry(entry);
        }
        collect_mask_views();
        changed.notify_all();
    }
};

struct SurfaceCache::PreparedOwnerReset::State {
    Impl& owner;
    std::unique_lock<std::mutex> lock;
    explicit State(Impl& value) : owner(value), lock(value.mutex) {
        owner.require_running();
        if (owner.prepared_source_edits || owner.prepared_source_outputs)
            throw std::logic_error("surface reset requires completed source editing and output preparation");
        owner.busy = true;
    }
    ~State() { owner.busy = false; }
};
SurfaceCache::PreparedOwnerReset::PreparedOwnerReset(std::unique_ptr<State> state) noexcept
    : state_(std::move(state)) {}
SurfaceCache::PreparedOwnerReset::~PreparedOwnerReset() = default;
SurfaceCache::PreparedOwnerReset::PreparedOwnerReset(PreparedOwnerReset&&) noexcept = default;
SurfaceCache::PreparedOwnerReset& SurfaceCache::PreparedOwnerReset::operator=(PreparedOwnerReset&&) noexcept = default;
bool SurfaceCache::PreparedOwnerReset::valid() const noexcept { return bool(state_); }
void SurfaceCache::PreparedOwnerReset::commit() noexcept {
    if (!state_) return;
    state_->owner.reset_owner_locked();
    state_.reset();
}
SurfaceCache::PreparedOwnerReset SurfaceCache::prepare_owner_reset() {
    impl_->check_owner();
    return PreparedOwnerReset(std::make_unique<PreparedOwnerReset::State>(*impl_));
}
void SurfaceCache::reset_owner() {
    auto prepared = prepare_owner_reset();
    prepared.commit();
}

SurfaceCache::SurfaceCache(std::shared_ptr<const Resources> resources, SurfaceLimits limits, Decoder decoder,
                           SurfaceSourceMode source_mode)
    : SurfaceCache(std::move(resources), limits, std::move(decoder), source_mode, 0) {}
SurfaceCache::SurfaceCache(std::shared_ptr<const Resources> resources, SurfaceLimits limits, Decoder decoder,
                           SurfaceSourceMode source_mode, std::size_t idle_file_bytes)
    : impl_(std::make_shared<Impl>(std::move(resources), limits, std::move(decoder), source_mode,
                                  idle_file_bytes)) {}
SurfaceCache::~SurfaceCache() { impl_->stop(); }

SurfaceCache::Image SurfaceCache::bind(std::string_view value) {
    return load(value, true, {impl_->limits.image, impl_->limits.max_request_encoded_bytes});
}
SurfaceCache::Image SurfaceCache::load_image(std::string_view value, ImageLoadLimits limits) {
    return load(value, false, limits);
}
std::size_t SurfaceCache::predecode_images(const std::vector<std::string>& keys, ImageLoadLimits requested) {
    auto& self = *impl_;
    self.check_owner();
    if (keys.size() < 2 || self.source_mode != SurfaceSourceMode::image_candidates
        || requested.image.max_preparation_bytes || self.limits.image.max_preparation_bytes) return 0;
    // A tight embedding can need every byte for the next ordered operation.
    // In that case leave admission and eviction to its synchronous consumer.
    if (self.limits.max_pixel_bytes != std::numeric_limits<std::size_t>::max()
        || self.limits.max_resources > self.limits.max_source_metadata_bytes / SurfaceSourceOwner::rgba_metadata_bytes())
        return 0;
    const auto request_limits = image_consumer_limits(self.limits, requested);
    const auto idle_limit = std::max(self.limits.max_idle_pixel_bytes, self.idle_file_bytes);
    {
        std::lock_guard<std::mutex> lock(self.mutex);
        self.require_running();
        if (!idle_limit || !self.jobs.empty() || self.reserved_source_slots || self.reserved_pixels) return 0;
    }
    OperationGuard operation(self.busy);
    // A batch starts with an empty queue. Its reservations look like in-flight
    // work, so the regular worker cannot decode them or publish leases.
    struct ReleaseJobs {
        Impl& owner;
        ~ReleaseJobs() {
            std::lock_guard<std::mutex> lock(owner.mutex);
            while (!owner.jobs.empty()) owner.erase_job(owner.jobs.begin());
            owner.changed.notify_all();
        }
    } release{self};
    std::vector<Impl::Job*> batch;
    batch.reserve(std::min(keys.size(), self.limits.max_pending_jobs));
    for (const auto& value : keys) {
        try {
            const auto key = checked_key(value);
            {
                std::lock_guard<std::mutex> lock(self.mutex);
                if (self.jobs.size() >= self.limits.max_pending_jobs
                    || self.cache.size() + self.mask_views + self.jobs.size() >= self.limits.max_resources) break;
                if (self.current_entry(key) != self.cache.end() || self.current_job(key) != self.jobs.end()) continue;
            }
            auto request = std::make_unique<detail::ImageLoadRequest>(*self.resources, key, request_limits, true);
            std::shared_ptr<const void> file_owner;
            auto candidate = request->next_immutable(file_owner);
            if (!candidate) continue;
            {
                std::lock_guard<std::mutex> lock(self.mutex);
                if (self.retained_file(key, candidate->key, file_owner, request_limits.image) != self.cache.end()) continue;
            }
            const auto rgba = png_reservation_hint(*candidate, request_limits.image);
            if (!rgba) continue;
            const auto size = candidate->encoded_size();
            const auto capacity = candidate->packed_stream ? size : candidate->encoded.capacity();
            std::lock_guard<std::mutex> lock(self.mutex);
            const auto idle_used = self.evictable_pixels();
            if (idle_used >= idle_limit || self.reserved_pixels > idle_limit - idle_used
                || rgba > idle_limit - idle_used - self.reserved_pixels
                || rgba > self.available_pixels() || capacity > self.limits.max_encoded_bytes - self.encoded_bytes) continue;
            self.jobs.push_back({key, std::move(*candidate), std::move(request), self.next_generation(),
                Impl::JobState::decoding, false, {}, {}, capacity, rgba, size, {}});
            self.reserved_pixels += rgba;
            self.encoded_bytes += capacity;
            auto& job = self.jobs.back();
            job.decoded_file_owner = std::move(file_owner);
            batch.push_back(&job);
        } catch (const std::exception&) {
            // Its ordered consumer retains normal candidate retries and errors.
        }
    }
    if (batch.size() < 2) return 0;
    // Small pairs stay with the ordered decoder instead of starting a helper.
    constexpr std::size_t small_pair_pixels = 8 * 1024 * 1024;
    if (batch.size() == 2 && self.reserved_pixels <= small_pair_pixels) return 0;
    std::atomic<std::size_t> next{0};
    const auto decode = [&] {
        for (;;) {
            const auto index = next.fetch_add(1, std::memory_order_relaxed);
            if (index >= batch.size()) return;
            auto& job = *batch[index];
            try {
                std::unique_ptr<char[]> payload;
                const auto bytes = read_candidate_bytes(job.candidate, payload);
                if (auto decoded = job.request->decode(job.candidate, bytes, job.pixel_capacity)) {
                    auto limits = request_limits.image;
                    limits.max_rgba_bytes = job.pixel_capacity;
                    validated_pixels(decoded->image, limits);
                    job.image = std::make_shared<RgbaImage>(std::move(decoded->image));
                }
            } catch (...) {
                // Only completed pixels are eligible for publication.
            }
        }
    };
    auto other = std::async(std::launch::async, decode);
    decode();
    other.get();
    std::size_t published = 0;
    std::lock_guard<std::mutex> lock(self.mutex);
    for (auto job = self.jobs.begin(); job != self.jobs.end(); job = self.erase_job(job)) {
        if (!job->image) continue;
        job->resolved_name = std::move(job->candidate.key);
        try {
            (void)self.publish_job(*job, request_limits.image, 0);
            self.current_entry(job->key)->second.predecoded = true;
            ++published;
        } catch (const std::exception&) {
            // No preload lease or new error replaces a normal load on failure.
        }
    }
    self.trim_idle();
    return published;
}
void SurfaceCache::retire_unused_predecoded_images() noexcept {
    auto& self = *impl_;
    std::lock_guard<std::mutex> lock(self.mutex);
    for (auto entry = self.cache.begin(); entry != self.cache.end();) {
        auto& value = entry->second;
        if (std::exchange(value.predecoded, false) && !value.consumed_file && !value.leases)
            entry = self.retire_entry(entry);
        else ++entry;
    }
}
SurfaceCache::Impl::LayerUse::~LayerUse() {
    if (const auto live = cache.lock()) live->release_layer_use(this);
}
std::shared_ptr<const SurfaceLayerUse> SurfaceCache::retain_layer_image(const Image& image) {
    auto& self = *impl_;
    self.check_owner();
    std::lock_guard<std::mutex> lock(self.mutex);
    self.require_running();
    const auto found = self.current_entry(image);
    if (found == self.cache.end()) throw std::invalid_argument("ordinary layer image has no named cache entry");
    auto& entry = found->second;
    if (auto use = entry.layer_use.lock()) return use;
    auto use = std::make_shared<Impl::LayerUse>(impl_, entry.image);
    entry.consumed_file = true;
    entry.layer_use = use;
    entry.active_layer_use = use.get();
    return use;
}
SurfaceSource SurfaceCache::load_source(std::string_view value, ImageLoadLimits limits) {
    return source_for_image(load_image(value, limits));
}
SurfaceSource SurfaceCache::bind_source(std::string_view value) { return source_for_image(bind(value)); }
SurfaceSource SurfaceCache::source_for_image(const Image& image) const {
    auto& self = *impl_;
    self.check_owner();
    std::lock_guard<std::mutex> lock(self.mutex);
    const auto found = std::find_if(self.cache.begin(), self.cache.end(), [&](const auto& row) {
        return row.second.image == image && row.second.source;
    });
    return found == self.cache.end() ? SurfaceSource{} : found->second.source;
}
void SurfaceCache::track_source(const SurfaceSource& source) {
    auto& self = *impl_;
    self.check_owner();
    if (!source) throw std::invalid_argument("source owner is null");
    auto image = source->rgba_image();
    if (!image) throw std::invalid_argument("cache source tracking requires RGBX or RGBA storage");
    validated_pixels(*image, self.limits.image);
    std::lock_guard<std::mutex> lock(self.mutex);
    self.require_running();
    if (source->belongs_to(impl_)) {
        const auto found = std::find_if(self.cache.begin(), self.cache.end(), [&](const auto& row) {
            return row.second.source == source && row.second.image == image;
        });
        if (found != self.cache.end()) return;
    }
    // Validate the sole authority before allocating a ledger node. No pixel
    // copy or additional manager binding is implied by this admission.
    if (!source->can_bind_to(impl_))
        throw std::logic_error("source belongs to another live cache authority");
    self.admit();
    const auto metadata = source->metadata_bytes();
    self.admit_source_metadata(metadata);
    const auto bytes = image->pixels.capacity();
    if (self.make_pixel_room(bytes) < bytes)
        throw std::length_error("source pixels exceed the cache retirement budget");
    self.cache.emplace(std::string{}, Impl::Entry{image,0,0,{},{},true,source,metadata});
    source->bind_authority(impl_);
    self.cached_pixels += bytes;
    self.source_metadata += metadata;
}

struct SurfaceCache::PreparedSourceOutput::State {
    std::shared_ptr<Impl> authority;
    unsigned width, height;
    SurfaceSourceFormat format;
    std::size_t pixels, metadata;
    bool reserved = false;

    State(std::shared_ptr<Impl> owner, unsigned w, unsigned h,
          SurfaceSourceFormat raw, std::size_t capacity)
        : authority(std::move(owner)), width(w), height(h), format(raw),
          pixels(capacity), metadata(SurfaceSourceOwner::rgba_metadata_bytes() + sizeof(State)) {}
    void prepare() {
        auto& self = *authority;
        std::lock_guard<std::mutex> lock(self.mutex);
        self.require_running();
        self.admit();
        self.admit_source_metadata(metadata);
        if (self.make_pixel_room(pixels) < pixels)
            throw std::length_error("rendered source output exceeds the retained pixel peak");
        self.reserved_pixels += pixels;
        self.reserved_source_metadata += metadata;
        ++self.reserved_source_slots;
        ++self.prepared_source_outputs;
        reserved = true;
    }
    void release_locked() noexcept {
        if (!reserved) return;
        auto& self = *authority;
        self.reserved_pixels -= pixels;
        self.reserved_source_metadata -= metadata;
        --self.reserved_source_slots;
        --self.prepared_source_outputs;
        reserved = false;
        self.changed.notify_all();
    }
    SurfaceSource commit(RgbaImage image) {
        auto& self = *authority;
        self.check_owner();
        if (!reserved) throw std::logic_error("rendered source output was already consumed");
        if (image.width != width || image.height != height)
            throw std::invalid_argument("rendered source dimensions differ from their reservation");
        const auto capacity = validated_pixels(image, self.limits.image);
        if (capacity > pixels)
            throw std::length_error("rendered source capacity exceeds its preallocation reservation");
        // This creates a mutable object, with const outward snapshots. Never
        // cast an already published const image into editable storage.
        auto source = SurfaceSourceOwner::from_rgba(std::move(image), format, self.limits.image);
        const auto backing = source->rgba_image();
        std::lock_guard<std::mutex> lock(self.mutex);
        self.require_running();
        source->bind_authority(authority);
        self.cache.emplace(std::string{}, Impl::Entry{backing,0,0,{},{},true,source,source->metadata_bytes()});
        self.cached_pixels += capacity;
        self.source_metadata += source->metadata_bytes();
        release_locked();
        return source;
    }
    ~State() {
        if (reserved) {
            std::lock_guard<std::mutex> lock(authority->mutex);
            release_locked();
        }
    }
};
SurfaceCache::PreparedSourceOutput::PreparedSourceOutput(std::unique_ptr<State> state) noexcept
    : state_(std::move(state)) {}
SurfaceCache::PreparedSourceOutput::~PreparedSourceOutput() = default;
SurfaceCache::PreparedSourceOutput::PreparedSourceOutput(PreparedSourceOutput&&) noexcept = default;
SurfaceCache::PreparedSourceOutput& SurfaceCache::PreparedSourceOutput::operator=(PreparedSourceOutput&&) noexcept = default;
bool SurfaceCache::PreparedSourceOutput::valid() const noexcept { return state_ && state_->reserved; }
SurfaceSource SurfaceCache::PreparedSourceOutput::commit(RgbaImage image) {
    if (!state_) throw std::logic_error("rendered source output is no longer active");
    auto source = state_->commit(std::move(image));
    state_.reset();
    return source;
}
SurfaceCache::PreparedSourceOutput SurfaceCache::prepare_source_output(unsigned width, unsigned height,
    SurfaceSourceFormat format, std::size_t pixel_capacity) {
    auto& self = *impl_;
    self.check_owner();
    if (format != SurfaceSourceFormat::rgbx && format != SurfaceSourceFormat::rgba)
        throw std::invalid_argument("rendered source output requires explicit RGBX or RGBA format");
    if (!width || !height || width > self.limits.image.max_dimension || height > self.limits.image.max_dimension
        || std::size_t(width) > std::numeric_limits<std::size_t>::max() / height / 4)
        throw std::length_error("rendered source output dimensions exceed the pixel limits");
    const auto bytes = std::size_t(width) * height * 4;
    if (!pixel_capacity) pixel_capacity = bytes;
    if (pixel_capacity < bytes || pixel_capacity > self.limits.image.max_rgba_bytes)
        throw std::length_error("rendered source output capacity exceeds the single image limit");
    auto state = std::make_unique<PreparedSourceOutput::State>(impl_,width,height,format,pixel_capacity);
    state->prepare();
    return PreparedSourceOutput(std::move(state));
}

struct SurfaceCache::PreparedSourceEdit::State {
    std::shared_ptr<Impl> authority;
    SurfaceSource target;
    Image original;
    std::shared_ptr<RgbaImage> working;
    std::multimap<std::string, Impl::Entry, std::less<>>::iterator entry;
    std::size_t pixel_reservation = 0, metadata_reservation = 0;
    bool replacement = false, reserved = false, accounted = false, editing = false, accessed = false, finished = false;

    State(std::shared_ptr<Impl> owner, SurfaceSource source)
        : authority(std::move(owner)), target(std::move(source)) {}
    void prepare() {
        auto& self = *authority;
        original = target->rgba_image();
        OperationGuard operation(self.busy);
        std::unique_lock<std::mutex> lock(self.mutex);
        self.require_running();
        self.publish_ready();
        self.release_entry(self.current_entry(original));
        auto selected = self.current_entry(original);
        replacement = selected != self.cache.end() && selected->second.leases != 0;
        if (!replacement && selected != self.cache.end()) self.retire_entry(selected);
        // The release/delete above are the native ordinary ordering. Admission
        // failures below leave those effects intact and the old source readable.
        self.admit();
        const auto entry_metadata = replacement ? SurfaceSourceOwner::rgba_metadata_bytes() : sizeof(RgbaImage);
        metadata_reservation = entry_metadata + sizeof(State);
        self.admit_source_metadata(metadata_reservation);
        // Admit the whole decoder/source capacity ceiling before allocating a
        // writable copy. Actual accepted capacity replaces this conservative
        // reservation under the same lock after allocation and validation.
        const auto maximum = self.limits.image.max_rgba_bytes;
        pixel_reservation = self.make_pixel_room(maximum);
        if (pixel_reservation < maximum)
            throw std::length_error("source edit snapshot exceeds the retained pixel peak");
        self.reserved_pixels += pixel_reservation;
        self.reserved_source_metadata += metadata_reservation;
        ++self.reserved_source_slots;
        ++self.prepared_source_edits;
        reserved = true;
        accounted = true;
        lock.unlock();
        working = std::make_shared<RgbaImage>(*original);
        validated_pixels(*working, self.limits.image);
        if (replacement) {
            target = SurfaceSourceOwner::from_owned_rgba(working, target->format(), self.limits.image);
            target->bind_authority(authority);
        }
        lock.lock();
        self.require_running();
        const auto capacity = working->pixels.capacity();
        if (capacity > pixel_reservation) {
            const auto extra = capacity - pixel_reservation;
            if (self.make_pixel_room(extra) < extra)
                throw std::length_error("source edit capacity exceeds the retained pixel peak");
            self.reserved_pixels += extra;
            pixel_reservation += extra;
        }
        target->begin_edit();
        editing = true;
        entry = self.cache.emplace(std::string{}, Impl::Entry{working,0,0,{},{},true,
            replacement ? target : SurfaceSource{},entry_metadata});
        self.cached_pixels += capacity;
        self.source_metadata += entry_metadata;
        self.reserved_pixels -= pixel_reservation;
        self.reserved_source_metadata -= entry_metadata;
        metadata_reservation = sizeof(State);
        --self.reserved_source_slots;
        reserved = false;
    }
    void finish() noexcept {
        if (finished) return;
        auto& self = *authority;
        std::lock_guard<std::mutex> lock(self.mutex);
        if (editing) {
            if (!replacement && accessed) {
                // The old immutable buffers stay in these same ledger nodes.
                // Only the current backing keeps the source-state authority.
                for (auto& row : self.cache) {
                    auto& value = row.second;
                    if (value.source != target || value.image == working) continue;
                    self.source_metadata -= value.metadata - sizeof(RgbaImage);
                    value.metadata = sizeof(RgbaImage);
                    value.source.reset();
                    value.decoded_file_owner.reset();
                }
                const auto metadata = target->metadata_bytes();
                entry->second.source = target;
                self.source_metadata += metadata - entry->second.metadata;
                entry->second.metadata = metadata;
            }
            target->finish_edit(working, accessed);
        }
        if (reserved) {
            self.reserved_pixels -= pixel_reservation;
            --self.reserved_source_slots;
        }
        if (accounted) {
            self.reserved_source_metadata -= metadata_reservation;
            --self.prepared_source_edits;
        }
        finished = true;
        self.changed.notify_all();
    }
    ~State() { finish(); }
};
SurfaceCache::PreparedSourceEdit::PreparedSourceEdit(std::unique_ptr<State> state) noexcept
    : state_(std::move(state)) {}
SurfaceCache::PreparedSourceEdit::~PreparedSourceEdit() = default;
SurfaceCache::PreparedSourceEdit::PreparedSourceEdit(PreparedSourceEdit&&) noexcept = default;
SurfaceCache::PreparedSourceEdit& SurfaceCache::PreparedSourceEdit::operator=(PreparedSourceEdit&&) noexcept = default;
SurfaceSource SurfaceCache::PreparedSourceEdit::source() const {
    if (!state_ || state_->finished) throw std::logic_error("source edit is no longer active");
    state_->authority->check_owner();
    return state_->target;
}
bool SurfaceCache::PreparedSourceEdit::replaces_source() const noexcept { return state_ && state_->replacement; }
SurfacePixelEdit SurfaceCache::PreparedSourceEdit::pixels() {
    if (!state_ || state_->finished) throw std::logic_error("source edit is no longer active");
    state_->authority->check_owner();
    state_->accessed = true;
    // A transformed source is no longer the unmodified encoded PNG whose
    // gray8 provenance was established by the decoder. Old snapshots keep it.
    state_->working->opaque_gray8_source = false;
    const auto& image = *state_->working;
    return {{state_->working->pixels.data(),image.pixels.size(),std::size_t(image.width)*4,
             image.width,image.height},state_->target->format()};
}
void SurfaceCache::PreparedSourceEdit::finish() noexcept {
    if (state_) state_->finish();
    state_.reset();
}
SurfaceCache::PreparedSourceEdit SurfaceCache::prepare_source_edit(const SurfaceSource& source) {
    impl_->check_owner();
    track_source(source);
    auto state = std::make_unique<PreparedSourceEdit::State>(impl_, source);
    state->prepare();
    return PreparedSourceEdit(std::move(state));
}
OrdinaryMaskLoadResult SurfaceCache::load_mask(std::string_view value, ImageLoadLimits limits,
    RenderLimits render_limits, std::string_view requested_resource) {
    auto& self=*impl_;
    self.check_owner();
    const auto key=checked_key(value);
    const auto alias=requested_resource.empty() ? std::string_view(key) : requested_resource;
    if (alias.size() > 1024 || alias.find('\0') != alias.npos)
        throw std::invalid_argument("ordinary mask requested alias exceeds its byte domain");
    if (!render_limits.max_dimension || !render_limits.max_texture_bytes)
        throw std::invalid_argument("ordinary mask render limits must be positive");
    // This one call adopts existing pending work or loads the ordinary winning
    // image. Conversion never rereads a provider or invokes another decoder.
    auto source=load_image(key,limits);
    if (!source) return {};
    if (!source->opaque_gray8_source) return {OrdinaryMaskLoadKind::other_format,{}};
    OperationGuard operation(self.busy);
    std::lock_guard<std::mutex> lock(self.mutex);
    self.require_running(); self.collect_mask_views();
    auto found=self.current_entry(key);
    if (found==self.cache.end() || found->second.image!=source)
        found=std::find_if(self.cache.begin(),self.cache.end(),[&](const auto& row) {
            return row.second.image==source;
        });
    if (found==self.cache.end())
        throw std::logic_error("ordinary mask source version is no longer cached");
    auto& entry=found->second;
    for (const auto& view : entry.masks) if (auto mask=view.mask.lock()) {
        if (mask->requested_resource==alias) {
            // A hot view still obeys this caller's stricter renderer budget.
            validate_ordinary_mask_image(*mask,render_limits);
            return {OrdinaryMaskLoadKind::alpha8,std::move(mask)};
        }
    }
    const auto pending=self.pending_count();
    if (pending >= self.limits.max_resources || self.active_count() >= self.limits.max_resources-pending)
        throw std::length_error("ordinary mask resource slot is reserved by active or pending work");
    const auto pixels=source->pixels.size()/4;
    if (source->width > render_limits.max_dimension || source->height > render_limits.max_dimension
        || pixels > render_limits.max_texture_bytes)
        throw std::length_error("ordinary mask exceeds its renderer dimensions or pixel budget");
    auto owner=std::make_shared<Impl::MaskOwner>();
    owner->source=source; owner->value.width=source->width; owner->value.height=source->height;
    owner->value.retained_source_bytes=source->pixels.capacity();
    owner->value.requested_resource=alias; owner->value.resolved_resource=entry.resolved_name;
    // Charge known descriptor/weak-list storage and owned string capacities.
    // Allocator/control-block overhead is not a claimed process-memory metric;
    // the source-entry winning name has its existing bounded resource slot.
    const auto metadata=sizeof(Impl::MaskOwner)+sizeof(Impl::MaskView)+2*sizeof(void*)
        + owner->value.requested_resource.capacity()+owner->value.resolved_resource.capacity();
    const auto make_room = [&](std::size_t capacity) {
        if (metadata > self.limits.max_pixel_bytes || capacity > self.limits.max_pixel_bytes-metadata)
            throw std::length_error("ordinary mask pixels/metadata exceed the surface byte budget");
        const auto required=capacity+metadata;
        if (self.make_pixel_room(required) < required)
            throw std::length_error("ordinary mask source/view peak exceeds the surface byte budget");
    };
    make_room(pixels);
    owner->value.values.resize(pixels);
    for (std::size_t i=0;i<pixels;++i) owner->value.values[i]=source->pixels[i*4];
    validate_ordinary_mask_image(owner->value,render_limits);
    const auto capacity=owner->value.values.capacity();
    make_room(capacity); // Actual capacity may exceed the requested dense size.
    auto mask=std::shared_ptr<const OrdinaryMaskImage>(owner,&owner->value);
    // Publish weak storage before counters; allocation failure leaves all live
    // views intact. Holding the mutex keeps worker pixel reservations stable.
    entry.masks.push_back({mask,capacity,metadata});
    self.cached_pixels+=capacity; self.mask_pixels+=capacity;
    self.mask_metadata+=metadata; ++self.mask_views;
    self.trim_idle();
    return {OrdinaryMaskLoadKind::alpha8,std::move(mask)};
}
SurfaceCache::Image SurfaceCache::load(std::string_view value, bool acquire_lease, ImageLoadLimits requested) {
    auto& self = *impl_;
    self.check_owner();
    const auto request_limits = image_consumer_limits(self.limits, requested);
    const auto image_limits = request_limits.image;
    auto key = checked_key(value);
    std::uint64_t id;
    {
        std::unique_lock<std::mutex> lock(self.mutex);
        self.require_running();
        const auto found = self.current_entry(key);
        if (found != self.cache.end()) {
            validated_pixels(*found->second.image, image_limits);
            if (acquire_lease) return self.acquire(found->second);
            self.check_cached_slot(found->second);
            found->second.consumed_file = true;
            if (!found->second.leases && self.idle_order < std::numeric_limits<std::uint64_t>::max())
                found->second.idle_order = ++self.idle_order;
            return found->second.image;
        }
        const auto pending = self.current_job(key);
        if (pending != self.jobs.end()) {
            const bool packed = bool(pending->candidate.packed_stream);
            const bool front = (pending->state == Impl::JobState::completed && bool(pending->image))
                || std::none_of(self.jobs.begin(), pending, [packed](const Impl::Job& job) {
                    return !job.cancelled && (!packed || job.state != Impl::JobState::completed);
                });
            // A packed request still behind the worker's head can be loaded
            // directly by the foreground consumer without waiting for the FIFO.
            if (!packed || front || pending->state != Impl::JobState::queued)
                return self.bind_pending(key, pending->generation, request_limits, acquire_lease, front, lock);
            self.cancel(pending);
            self.changed.notify_all();
        }
        self.correct_cache_locked();
        self.admit();
        id = self.next_generation();
    }
    OperationGuard operation(self.busy);
    std::unique_lock<std::timed_mutex> codec_lock(self.decoder_mutex, std::defer_lock);
    const auto wait_for_decoder = [&] {
        if (!codec_lock.try_lock_for(synchronous_wait_limit))
            throw std::runtime_error("surface decoder exceeded the synchronous wait limit: " + key);
    };
    // Built-in image requests own separate codec states and their encoded
    // bytes. Keep the shared decoder barrier for injected decoders and for
    // limits that require a single pixel/workspace preparation at a time.
    const bool independent_request = self.source_mode == SurfaceSourceMode::image_candidates
        && self.limits.max_pixel_bytes == std::numeric_limits<std::size_t>::max()
        && !image_limits.max_preparation_bytes
        && !requested.image.max_preparation_bytes;
    if (!independent_request) wait_for_decoder();
    std::optional<Impl::SyncReservation> reservation;
    std::shared_ptr<RgbaImage> image;
    std::string resolved_name;
    std::shared_ptr<const void> decoded_file_owner;
    std::optional<detail::ImageLoadRequest> request;
    if (self.source_mode == SurfaceSourceMode::image_candidates)
        request.emplace(*self.resources, key, request_limits);
    // Stricter codec-structure or workspace limits still need the decoder's
    // original preflight. Each request selects and checks its encoded input
    // before it can reuse the decoded pixels of an immutable file.
    const bool can_reuse_file = request && (!acquire_lease || self.idle_file_bytes)
        && image_limits.max_chunks == self.limits.image.max_chunks
        && image_limits.max_icc_bytes == self.limits.image.max_icc_bytes
        && !image_limits.max_preparation_bytes && !requested.image.max_preparation_bytes;
    do {
        std::optional<detail::ImageCandidate> candidate;
        if (request) candidate = self.read_candidate(*request, key, id, acquire_lease, acquire_lease);
        else if (auto bytes = self.read(key, id, acquire_lease, acquire_lease))
            candidate.emplace(detail::ImageCandidate{std::move(*bytes), key, {}, true});
        if (!candidate) return {};
        if (can_reuse_file) {
            decoded_file_owner = self.immutable_file_owner(candidate->key);
            if (decoded_file_owner)
                if (auto retained = self.revive_retained_file(key, *candidate, decoded_file_owner, image_limits,
                                                              acquire_lease))
                    return retained;
        }
        if (!request && (candidate->encoded.size() > image_limits.max_file_bytes
            || candidate->encoded.size() > request_limits.max_total_encoded_bytes))
            throw ImageLoadError(ImageLoadErrorCode::budget_exceeded, ImageLoadStage::provider,
                key, "surface encoded consumer budget exceeded");
        if (independent_request && !codec_lock.owns_lock()) {
            bool encoded_room;
            {
                std::lock_guard<std::mutex> lock(self.mutex);
                encoded_room = candidate->encoded.capacity() <= self.limits.max_encoded_bytes - self.encoded_bytes;
            }
            // During this serial owner call, the worker can only release
            // encoded capacity. A tight queue retains the original wait.
            if (!encoded_room) wait_for_decoder();
        }
        reservation.emplace(self, key, id, candidate->encoded.size(), candidate->encoded.capacity(),
                            image_limits.max_rgba_bytes);
        auto decode_limits = image_limits;
        decode_limits.max_rgba_bytes = reservation->pixels;
        try {
            if (request) {
                if (auto decoded = request->decode(*candidate, reservation->pixels)) {
                    validated_pixels(decoded->image, decode_limits);
                    image = std::make_shared<RgbaImage>(std::move(decoded->image));
                }
            } else image = self.decode(candidate->encoded, decode_limits);
        } catch (...) {
            std::lock_guard<std::mutex> lock(self.mutex);
            if (acquire_lease) self.record_failure(key, id, SurfaceFailureStage::decode, std::current_exception());
            throw;
        }
        if (image) resolved_name=std::move(candidate->key);
        else reservation.reset();
    } while (!image);
    {
        std::lock_guard<std::mutex> lock(self.mutex);
        // The worker never publishes cache entries; host admission remains unchanged.
        try {
            self.admit();
            if (acquire_lease && self.leases == std::numeric_limits<std::size_t>::max())
                throw std::length_error("surface lease count overflow");
            if (!acquire_lease && self.idle_order == std::numeric_limits<std::uint64_t>::max())
                throw std::length_error("surface idle order exhausted");
            if (self.current_entry(key) != self.cache.end())
                throw std::logic_error("surface publication collides with a cached resource");
            const auto metadata = SurfaceSourceOwner::rgba_metadata_bytes();
            self.admit_source_metadata(metadata);
            auto source = SurfaceSourceOwner::from_owned_rgba(image, SurfaceSourceFormat::rgba, image_limits);
            source->bind_authority(impl_);
            auto entry = self.cache.emplace(std::move(key), Impl::Entry{image, acquire_lease ? std::size_t{1} : 0,
                acquire_lease ? 0 : self.idle_order + 1,std::move(resolved_name),{},false,std::move(source),metadata});
            entry->second.decoded_file_owner = std::move(decoded_file_owner);
            entry->second.consumed_file = !acquire_lease;
            self.cached_pixels += image->pixels.capacity();
            self.source_metadata += metadata;
            if (acquire_lease) ++self.leases;
            else ++self.idle_order;
            self.trim_idle();
            reservation->release_locked();
        } catch (...) {
            if (acquire_lease) self.record_failure(value, id, SurfaceFailureStage::publish, std::current_exception());
            throw;
        }
    }
    return image;
}

SurfaceBindResult SurfaceCache::bind_async(std::string_view value, SurfaceAsyncMode mode) {
    auto& self = *impl_;
    self.check_owner();
    if (mode != SurfaceAsyncMode::required && mode != SurfaceAsyncMode::if_cache_room)
        throw std::invalid_argument("invalid Surface async mode");
    auto key = checked_key(value);
    std::uint64_t id;
    {
        std::lock_guard<std::mutex> lock(self.mutex);
        self.require_running();
        self.publish_ready(key);
        const auto found = self.current_entry(key);
        if (found != self.cache.end()) {
            self.acquire(found->second);
            return SurfaceBindResult::ready;
        }
        if (self.current_job(key) != self.jobs.end()) return SurfaceBindResult::pending;
        self.correct_cache_locked();
        self.admit();
        id = self.next_generation();
    }
    OperationGuard operation(self.busy);
    std::unique_ptr<detail::ImageLoadRequest> request;
    if (self.source_mode == SurfaceSourceMode::image_candidates)
        request = std::make_unique<detail::ImageLoadRequest>(*self.resources, key,
            ImageLoadLimits{self.limits.image, self.limits.max_request_encoded_bytes}, self.limits.defer_packed_reads);
    auto candidate = request ? std::move(*self.read_candidate(*request, key, id))
        : detail::ImageCandidate{std::move(*self.read(key, id)), key, {}, true};
    std::shared_ptr<const void> decoded_file_owner;
    if (request && self.idle_file_bytes && !self.limits.image.max_preparation_bytes) {
        decoded_file_owner = self.immutable_file_owner(candidate.key);
        if (decoded_file_owner
            && self.revive_retained_file(key, candidate, decoded_file_owner, self.limits.image, true))
            return SurfaceBindResult::ready;
    }
    {
        std::unique_lock<std::mutex> lock(self.mutex);
        const auto size = candidate.encoded_size();
        const auto capacity = candidate.packed_stream ? 0 : candidate.encoded.capacity();
        if (!candidate.packed_stream || size > self.limits.max_encoded_bytes)
            self.admit_encoded(key, id, SurfaceEncodedAdmission::async_queue,
                               size, candidate.packed_stream ? size : capacity, lock);
        self.jobs.push_back({std::move(key), std::move(candidate), std::move(request), id,
            Impl::JobState::queued, false, {}, {}, capacity, 0, size,{},mode});
        self.jobs.back().decoded_file_owner = std::move(decoded_file_owner);
        self.encoded_bytes += capacity;
    }
    self.changed.notify_all();
    return SurfaceBindResult::pending;
}

SurfaceCache::Image SurfaceCache::find(std::string_view value) const {
    auto& self = *impl_;
    self.check_owner();
    const auto key = checked_key(value);
    std::lock_guard<std::mutex> lock(self.mutex);
    self.publish_ready(key);
    const auto found = self.current_entry(key);
    if (found == self.cache.end()) return {};
    self.check_cached_slot(found->second);
    return found->second.image;
}
bool SurfaceCache::unbind(std::string_view value) {
    auto& self = *impl_;
    self.check_owner();
    const auto key = checked_key(value);
    std::lock_guard<std::mutex> lock(self.mutex);
    self.publish_ready(key);
    const auto pending = self.current_job(key);
    if (pending != self.jobs.end()) {
        self.cancel(pending);
        self.changed.notify_all();
        return true;
    }
    return self.release_entry(self.current_entry(key));
}
bool SurfaceCache::unbind(const Image& image) {
    auto& self = *impl_;
    self.check_owner();
    std::lock_guard<std::mutex> lock(self.mutex);
    self.publish_ready();
    return self.release_entry(self.current_entry(image));
}
std::size_t SurfaceCache::reference_count(std::string_view value) const {
    auto& self = *impl_;
    self.check_owner();
    const auto key = checked_key(value);
    std::lock_guard<std::mutex> lock(self.mutex);
    self.publish_ready(key);
    const auto entry = self.current_entry(key);
    return entry == self.cache.end() ? 0 : entry->second.leases;
}
std::size_t SurfaceCache::reference_count(const Image& image) const {
    auto& self = *impl_;
    self.check_owner();
    std::lock_guard<std::mutex> lock(self.mutex);
    self.publish_ready();
    const auto entry = self.current_entry(image);
    return entry == self.cache.end() ? 0 : entry->second.leases;
}
SurfaceCache::ImageBank SurfaceCache::active_images() const {
    impl_->check_owner();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->image_bank(true);
}
SurfaceCache::ImageBank SurfaceCache::idle_images() const {
    impl_->check_owner();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->image_bank(false);
}
bool SurfaceCache::purge_idle(std::string_view value) {
    auto& self = *impl_;
    self.check_owner();
    const auto key = checked_key(value);
    std::lock_guard<std::mutex> lock(self.mutex);
    self.publish_ready(key);
    const auto candidates = self.cache.equal_range(key);
    for (auto entry = candidates.first; entry != candidates.second;)
        if (entry->second.retired) entry = self.retire_entry(entry);
        else ++entry;
    const auto entry = self.current_entry(key);
    if (entry == self.cache.end() || entry->second.leases) return false;
    self.retire_entry(entry);
    return true;
}
bool SurfaceCache::purge_idle(const Image& image) {
    auto& self = *impl_;
    self.check_owner();
    std::lock_guard<std::mutex> lock(self.mutex);
    self.publish_ready();
    for (auto entry = self.cache.begin(); entry != self.cache.end();)
        if (entry->second.retired && entry->second.image == image) entry = self.retire_entry(entry);
        else ++entry;
    const auto entry = self.current_entry(image);
    if (entry == self.cache.end() || entry->second.leases) return false;
    self.retire_entry(entry);
    return true;
}
std::size_t SurfaceCache::purge_idle() {
    auto& self = *impl_;
    self.check_owner();
    std::lock_guard<std::mutex> lock(self.mutex);
    self.publish_ready();
    std::size_t count = 0;
    for (auto entry = self.cache.begin(); entry != self.cache.end();) {
        if (entry->second.leases) { ++entry; continue; }
        if (!entry->second.retired) ++count;
        entry = self.retire_entry(entry);
    }
    return count;
}
void SurfaceCache::purge_idle_resource(std::string_view resource) {
    auto& self = *impl_;
    self.check_owner();
    const auto key = checked_key(resource);
    std::lock_guard<std::mutex> lock(self.mutex);
    for (auto entry = self.cache.begin(); entry != self.cache.end();) {
        const auto& value = entry->second;
        if (!value.leases && value.resolved_name == key)
            entry = self.retire_entry(entry);
        else
            ++entry;
    }
}
std::size_t SurfaceCache::correct_cache() {
    impl_->check_owner();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->publish_ready();
    return impl_->correct_cache_locked();
}
std::size_t SurfaceCache::clear_pending() {
    auto& self = *impl_;
    self.check_owner();
    std::lock_guard<std::mutex> lock(self.mutex);
    // Successful native worker completions have already left its queue. Adopt
    // only terminal results before cancelling still queued/decoding/retry work.
    self.publish_ready();
    std::size_t count = 0;
    for (auto job = self.jobs.begin(); job != self.jobs.end();) {
        if (job->cancelled) { ++job; continue; }
        ++count;
        if (job->state == Impl::JobState::decoding) { job->cancelled = true; ++job; }
        else job = self.erase_job(job);
    }
    self.changed.notify_all();
    return count;
}
bool SurfaceCache::is_loading(std::optional<std::string_view> value) const {
    auto& self = *impl_;
    self.check_owner();
    const auto key = value ? std::optional<std::string>(checked_key(*value)) : std::nullopt;
    std::lock_guard<std::mutex> lock(self.mutex);
    self.publish_ready(key ? std::optional<std::string_view>(*key) : std::nullopt);
    return std::any_of(self.jobs.begin(), self.jobs.end(), [&](const Impl::Job& job) {
        return !job.cancelled && (!key || job.key == *key);
    });
}
std::size_t SurfaceCache::pump_results() {
    auto& self = *impl_;
    self.check_owner();
    OperationGuard operation(self.busy);
    std::unique_lock<std::mutex> lock(self.mutex);
    std::size_t published = 0;
    for (auto job = self.jobs.begin(); job != self.jobs.end();) {
        if (job->cancelled || job->state != Impl::JobState::completed) { ++job; continue; }
        const auto current = self.current_job(job->key);
        if (current == self.jobs.end() || current->generation != job->generation) {
            job = self.erase_job(job);
            continue;
        }
        if (!job->error && !job->image && job->request) {
            try { self.retry_candidate(*job, lock); }
            catch (...) { job = self.erase_job(job); continue; }
            ++job;
            continue;
        }
        if (job->error) {
            self.record_failure(job->key, job->generation, job->error_stage, job->error);
        } else {
            try {
                self.publish_job(*job, self.limits.image, 1);
                ++published;
            } catch (...) {
                self.record_failure(job->key, job->generation, SurfaceFailureStage::publish,
                    std::current_exception());
            }
        }
        job = self.erase_job(job);
    }
    return published;
}
bool SurfaceCache::wait_for_results(std::chrono::milliseconds timeout) {
    auto& self = *impl_;
    self.check_owner();
    if (timeout.count() < 0 || timeout > std::chrono::seconds(60))
        throw std::invalid_argument("surface wait timeout must be between zero and 60 seconds");
    std::unique_lock<std::mutex> lock(self.mutex);
    self.changed.wait_for(lock, timeout, [&] { return self.stopped || self.complete() || self.jobs.empty(); });
    return self.complete();
}
std::vector<SurfaceFailure> SurfaceCache::take_failures() {
    auto& self = *impl_;
    self.check_owner();
    std::vector<SurfaceFailure> result;
    std::lock_guard<std::mutex> lock(self.mutex);
    result.swap(self.failures);
    return result;
}
SurfaceStats SurfaceCache::stats() const {
    auto& self = *impl_;
    self.check_owner();
    std::lock_guard<std::mutex> lock(self.mutex);
    return self.stats_locked();
}
SurfaceDiagnostics SurfaceCache::diagnostics() const {
    auto& self = *impl_;
    self.check_owner();
    std::lock_guard<std::mutex> lock(self.mutex);
    return {self.limits, self.stats_locked(), self.last_encoded_rejection, self.dropped_diagnostics,
            self.encoded_admission_waits, self.encoded_admission_wait_milliseconds};
}
void SurfaceCache::stop_loading() {
    auto& self = *impl_;
    self.check_owner();
    OperationGuard operation(self.busy);
    {
        std::lock_guard<std::mutex> lock(self.mutex);
        self.require_running();
        self.worker_stopped = true;
    }
    self.changed.notify_all();
    if (self.worker.joinable()) self.worker.join();
    std::lock_guard<std::mutex> lock(self.mutex);
    self.publish_ready();
}
void SurfaceCache::start_loading() {
    auto& self = *impl_;
    self.check_owner();
    std::lock_guard<std::mutex> lock(self.mutex);
    self.require_running();
    if (self.worker.joinable()) throw std::logic_error("Surface loader is already running");
    self.worker_stopped = false;
    try { self.worker = std::thread([&self] { self.work(); }); }
    catch (...) { self.worker_stopped = true; throw; }
    self.changed.notify_all();
}
void SurfaceCache::shutdown() {
    impl_->check_owner();
    impl_->stop();
}
}
