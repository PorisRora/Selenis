// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "emote_backend.hpp"
#include "selenis/images.hpp"
#include "selenis/serica_feature.hpp"
#include "selenis/surface_source_owner.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace serica { class EmotePlayer; }
namespace selenis {
inline constexpr std::size_t kMaxEmoteArchives = 16;
class SurfaceCache;

// The embedding supplies a real owning model/renderer implementation. No
// default renderer, model evaluation or successful unsupported operation is
// supplied here. A null player is an explicitly unloaded producer.
class EmoteSurfaceProducer {
public:
    virtual ~EmoteSurfaceProducer() = default;
    virtual serica::EmotePlayer* player() noexcept = 0;
    virtual void set_framebuffer_size(std::uint32_t width, std::uint32_t height) = 0;
    virtual std::uint32_t clock_ms() = 0;
    virtual void progress(float frame_step) = 0;
    // Fully write these dense, top-left, straight RGBA8 rows. The view is
    // call-only: do not retain it, resize its storage or publish it elsewhere.
    // A GPU producer owns target binding/clear/draw/readback/restoration and
    // conversion from its native pixel representation. Its internal device
    // allocations remain subject to its own budgets, not SurfaceCache's.
    virtual void render_surface(MutableRgbaPixels destination) = 0;
    virtual std::optional<RgbaImage> render_surface_image(std::uint32_t width, std::uint32_t height) {
        (void)width;
        (void)height;
        return std::nullopt;
    }
    // Return a genuinely independently owned producer/player. This is the
    // embedding's actual model clone, not Lua IEmotePlayer::clone's borrowed
    // return policy. It must not modify the original producer on failure.
    virtual std::unique_ptr<EmoteSurfaceProducer> clone() const = 0;
    // The Surface calls this only after its fresh output has been committed
    // and published. A producer may observe the completed immutable backing;
    // retained pixels continue to belong to the SurfaceCache.
    virtual void completed_frame(std::shared_ptr<const RgbaImage>) noexcept {}
    // After normal Display progress, the Surface offers its last acknowledged,
    // unedited backing. An empty candidate invalidates source-dependent caches.
    // Only an exact renderer-qualified frame may be reused; third-party
    // producers retain fresh rendering by default.
    virtual bool try_reuse_completed_frame(const std::shared_ptr<const RgbaImage>&) { return false; }
};

// Stable actual Surface identity; its completed outputs are immutable Source
// owners. An unchanged qualified frame can retain the same Source. Sharing this object is ordinary Surface sharing. Retaining an
// old source/image retains exactly that completed frame, never a live alias to
// future pixels. Returned Source owners are for read/projection, not external
// SurfaceCache editing. All calls/destruction belong to the constructing thread.
class EmoteSurface final {
public:
    static std::shared_ptr<EmoteSurface> create(std::shared_ptr<SurfaceCache> cache,
        std::unique_ptr<EmoteSurfaceProducer> producer, std::uint32_t width,
        std::uint32_t height);
    ~EmoteSurface();
    EmoteSurface(const EmoteSurface&) = delete;
    EmoteSurface& operator=(const EmoteSurface&) = delete;

    const void* identity() const noexcept;
    std::uint32_t width() const noexcept;
    std::uint32_t height() const noexcept;
    const std::shared_ptr<SurfaceCache>& cache() const noexcept;
    // Fixed outer object only; not producer/device heap, shared control blocks
    // or Source pixels/metadata already charged to the cache authority.
    std::size_t declared_metadata_bytes() const noexcept;
    // Call-only borrowed Player; a Lua handle must use the Player's lifetime
    // token rather than keep this Surface alive to prolong the Player.
    serica::EmotePlayer* player() const;
    SurfaceSource source() const;
    std::shared_ptr<const RgbaImage> image() const;
    // Surface publication serial, separate from each immutable Source's own
    // captured revision. A new/cold Surface has no source and revision zero.
    std::uint64_t revision() const;
    EmoteDisplayState display_state() const;
    void set_progress_enabled(bool enabled);
    void set_resource_key(std::string key);
    const std::string& get_resource_key() const noexcept { return resource_key_; }
    void set_library_keys(std::vector<std::string> keys);
    const std::vector<std::string>& get_library_keys() const noexcept { return library_keys_; }
    void set_model_digest(std::string digest);
    void set_model_digest_source(std::function<std::string()> source);
    const std::string& get_model_digest() const;
    // Called once on the candidate model before its restored property is installed.
    void restore_output(SurfaceSource source, EmoteDisplayState display, std::uint64_t revision);

    // Admit the full output/retention peak before allocation or producer work.
    // A fresh committed frame or an exact qualified reuse advances revision.
    // Display's clock commits after Progress, so a later render/commit failure
    // retains that clock even though it preserves the previous visible frame.
    void display();
    // A default clone has no model, output or clock. A stateful clone forks
    // its player and retains clock/progress, starting with a cold output.
    std::shared_ptr<EmoteSurface> clone(bool copy_state = true) const;
private:
    friend class LayerEmoteOwner;
    explicit EmoteSurface(std::shared_ptr<SurfaceCache>);
    EmoteSurface(std::shared_ptr<SurfaceCache>, std::unique_ptr<EmoteSurfaceProducer>,
                 std::uint32_t width, std::uint32_t height);
    void require_owner() const;
    const std::thread::id owner_;
    std::shared_ptr<SurfaceCache> cache_;
    std::unique_ptr<EmoteSurfaceProducer> producer_;
    std::uint32_t width_, height_;
    EmoteDisplayState display_;
    SurfaceSource source_;
    std::uint64_t revision_ = 0;
    std::string resource_key_;
    mutable std::string model_digest_;
    mutable std::function<std::string()> model_digest_source_;
    std::vector<std::string> library_keys_;
    bool metadata_sealed_ = false;
    mutable bool busy_ = false;
    std::uint64_t completed_source_revision_ = 0;
};
} // namespace selenis
