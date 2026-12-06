// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "render_types.hpp"
#include "stage_viewport.hpp"
#include "layer_gpu_owner.hpp"
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>

namespace serica { class PsbFrameRenderer; }
namespace selenis {
namespace android_player { struct WindowOutputAccess; }
struct LayerShaderSource;
class LayerShaderBackendProgram;

class GlesContextLost final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Optional system EGL/GLES backend; this header needs no EGL or GL headers.
class GlesRenderer final : public LayerGpuResetServices, public SceneIntermediateRenderer {
    friend struct android_player::WindowOutputAccess;
public:
    struct Identity {
        std::string backend = "egl_gles2";
        std::string gl_vendor;
        std::string gl_renderer;
        std::string gl_version;
        // The EGL client version requested successfully can differ from GL_VERSION.
        unsigned context_client_version = 0;
    };

    struct Stats {
        std::uint64_t frames = 0, image_uploads = 0, image_upload_bytes = 0, image_cache_hits = 0;
        std::uint64_t mask_uploads = 0, mask_upload_bytes = 0, framebuffer_reuses = 0;
        std::size_t resident_image_bytes = 0, resident_texture_count = 0;
        double last_prepare_ms = 0, last_upload_ms = 0, last_draw_ms = 0;
        double last_readback_ms = 0, last_flip_ms = 0;
    };
    Stats stats() const;
    enum class MissingUserSampler { reject, transparent_black };
    struct Options {
        MissingUserSampler missing_user_sampler = MissingUserSampler::reject;
        bool prefer_gles3 = true;
    };
    GlesRenderer();
    explicit GlesRenderer(MissingUserSampler missing_user_sampler);
    explicit GlesRenderer(Options options);
    // Construction, calls and destruction must stay on the constructing thread.
    // A foreign-thread destructor terminates before touching EGL/GL.
    ~GlesRenderer() noexcept;
    GlesRenderer(const GlesRenderer&) = delete;
    GlesRenderer& operator=(const GlesRenderer&) = delete;
    GlesRenderer(GlesRenderer&&) = delete;
    GlesRenderer& operator=(GlesRenderer&&) = delete;

    PixelFrame render(const DrawList& list, RenderLimits limits = {});
    std::optional<RgbaImage> render_transition_surface(const DrawList&, RenderLimits);
    PixelFrame render_displayed(const DrawList& list, RenderLimits limits = {});
    bool present_window(const DrawList& list, void* native_window,
                        unsigned window_width, unsigned window_height,
                        RenderLimits limits = {});
    bool present_window(const DrawList& list, void* native_window,
                        const StageViewport& viewport, RenderLimits limits = {});
    void release_window();
    // Check after a failed draw or binding. Some GLES APIs fail before the
    // per-frame error check can report GL_CONTEXT_LOST_KHR.
    bool has_lost_context() const;
    // Only after a loss has been reported. Keep the existing embedding owners
    // and compiled layer shader handles while replacing context-owned objects.
    void recover_context();
    std::optional<StageFrameCapture> capture_displayed(RenderLimits limits = {});
    void set_persistent_thread_context(bool enabled);
    void recycle_frame_pixels(std::vector<unsigned char>&& pixels) noexcept;
    std::shared_ptr<serica::PsbFrameRenderer> psb_frame_renderer(RenderLimits limits = {}, bool allow_coherent_pls = true);
    void validate_intermediate(const DrawList&, unsigned raw_format, RenderLimits) const override;
    RgbaImage render_intermediate(const DrawList&, unsigned raw_format, RenderLimits = {}) override;
    bool allows_exact_preflight_reuse() const noexcept override { return true; }
    bool allows_exact_shader_preflight_reuse() const noexcept override { return true; }
    // Real GLSL ES compile/link, or optional in-process HLSL translation and
    // compile/link in this renderer's private context. Retained
    // handles survive registry replacement, but are invalid after its teardown.
    std::shared_ptr<const LayerShaderBackendProgram> compile_layer_shader(const LayerShaderSource& source);
    const Identity& identity() const;
    void set_reset_listener(const void* receiver, std::function<void(bool)> callback) override;
    void unset_reset_listener(const void* receiver) noexcept override;
    bool delete_source_cache(const LayerSurfaceAlias& source) override;
    // Deliver an existing renderer reset notification. This does not recreate
    // the context or claim platform device-loss recovery.
    void notify_layer_reset(bool full);
    std::size_t reset_listener_count() const;

private:
    enum class FrameOutput { scratch, displayed, window, transition };
    PixelFrame render_target(const DrawList&, unsigned raw_format, RenderLimits,
                             FrameOutput output = FrameOutput::scratch);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace selenis
