// SPDX-License-Identifier: GPL-3.0-or-later
// Per-context resources for ordinary Stage draws. All GL operations require
// the owning renderer's private EGL context to be current.
template<class A, class B> bool same_scene_owner(const A& a, const B& b) noexcept {
    return !a.owner_before(b) && !b.owner_before(a);
}

inline bool immutable_scene_image(const DrawQuad* draw) noexcept {
    return draw && !draw->source_owner && !draw->captured_source_revision
        && draw->image && same_scene_owner(draw->image, draw->image->immutable_self);
}

struct RendererToken {};
struct GlesTexturePool;

struct GlesTextureBacking final : selenis::GpuRgbaBacking
#if SELENIS_HAS_SERICA
    , serica::GpuRgbaBacking
#endif
{
    std::weak_ptr<const RendererToken> renderer_token;
    std::weak_ptr<GlesTexturePool> pool;
    mutable GLuint texture = 0;
    mutable GLuint upright_texture = 0;
    unsigned width = 0, height = 0;
    bool pls_storage = false;
    bool target_validated = false;
    mutable bool sampled_in_scene = false;
    std::shared_ptr<std::uint64_t> readback_counter;
    mutable std::vector<unsigned char> retained_cpu_pixels;

    GlesTextureBacking(std::weak_ptr<const RendererToken> token, std::weak_ptr<GlesTexturePool> owner,
                       GLuint tex, unsigned w, unsigned h, bool pls, std::shared_ptr<std::uint64_t> counter = {}) noexcept
        : renderer_token(std::move(token)), pool(std::move(owner)), texture(tex),
          width(w), height(h), pls_storage(pls), readback_counter(std::move(counter)) {}
    ~GlesTextureBacking() override;
    bool content_available() const noexcept override {
        return !retained_cpu_pixels.empty() || (texture && !pool.expired());
    }
    void materialize_rgba(std::vector<unsigned char>& destination) const override;
};

struct GlesTexturePool : std::enable_shared_from_this<GlesTexturePool>
#if SELENIS_HAS_SERICA
    , serica::PsbGlesTargets
#endif
{
    const std::thread::id owner = std::this_thread::get_id();
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLSurface surface = EGL_NO_SURFACE;
    EGLContext context = EGL_NO_CONTEXT;
    std::shared_ptr<const RendererToken> renderer_token;
    GLuint read_fbo = 0;
    std::vector<unsigned char> read_buffer;

    struct PooledTexture {
        GLuint texture = 0;
        unsigned width = 0, height = 0;
        bool pls_storage = false;
        bool target_validated = false;
    };
    mutable std::mutex mutex;
    std::vector<PooledTexture> retired;
    std::vector<PooledTexture> free_list;
    std::size_t free_bytes = 0;
    std::vector<std::weak_ptr<const GlesTextureBacking>> live_backings;

    // Each pair belongs to this context. Its exact private level-zero RGBA
    // texture stays attached. The pool removes the FBO before deleting or
    // repurposing the texture, including on context evacuation and failure.
    struct CheckedTarget { GLuint texture=0, framebuffer=0; };
    std::array<CheckedTarget,4> checked_targets{};

    bool keep_checked_target(GLuint texture,GLuint framebuffer) noexcept {
        for (auto& held : checked_targets) if (!held.framebuffer) {
            held={texture,framebuffer};
            return true;
        }
        return false;
    }
    GLuint take_checked_target(GLuint texture) noexcept {
        for (auto& held : checked_targets) if (held.texture==texture && held.framebuffer) {
            const auto framebuffer=held.framebuffer;
            held={};
            return framebuffer;
        }
        return 0;
    }
    void delete_pooled_texture(GLuint texture) noexcept {
        if (const auto framebuffer=take_checked_target(texture))
            glDeleteFramebuffers(1,&framebuffer);
        glDeleteTextures(1,&texture);
    }

    GlesTexturePool(EGLDisplay d, EGLSurface s, EGLContext c, std::shared_ptr<const RendererToken> token) noexcept
        : display(d), surface(s), context(c), renderer_token(std::move(token)) {}

    void require_owner() const {
        if (owner != std::this_thread::get_id())
            throw std::logic_error("GLES texture backing requires its context owner thread");
    }

    void reclaim_retired_gl() {
        std::vector<PooledTexture> pending;
        {
            std::lock_guard<std::mutex> lock(mutex);
            pending.swap(retired);
        }
        live_backings.erase(
            std::remove_if(live_backings.begin(), live_backings.end(),
                           [](const auto& w) { return w.expired(); }),
            live_backings.end());
        constexpr std::size_t max_free_count = 16;
        constexpr std::size_t max_free_bytes = 128u << 20;
        for (auto& item : pending) {
            if (!item.texture) continue;
            const auto bytes = std::size_t(item.width) * item.height * 4;
            if (free_list.size() < max_free_count && bytes <= max_free_bytes - free_bytes) {
                free_list.push_back(item);
                free_bytes += bytes;
            } else {
                delete_pooled_texture(item.texture);
            }
        }
    }

    GLuint try_acquire_gl(unsigned width, unsigned height, bool pls_storage, GLuint* framebuffer = nullptr, bool* validated = nullptr) {
        reclaim_retired_gl();
        auto selected = free_list.end();
        for (auto it = free_list.begin(); it != free_list.end(); ++it) {
            if (it->width != width || it->height != height || it->pls_storage != pls_storage) continue;
            if (selected == free_list.end()) selected = it;
            const bool has_checked = std::any_of(checked_targets.begin(), checked_targets.end(),
                [texture = it->texture](const CheckedTarget& entry) {
                    return entry.texture == texture && entry.framebuffer;
                });
            // A caller without an FBO result has to detach and delete it.
            // Prefer a texture it can reuse without destroying that pairing.
            if (has_checked == (framebuffer != nullptr)) {
                selected = it;
                break;
            }
        }
        if (selected == free_list.end()) return 0;
        const GLuint tex = selected->texture;
        if (validated) *validated = selected->target_validated;
        const auto checked=take_checked_target(tex);
        if (framebuffer) *framebuffer=checked;
        else if (checked) glDeleteFramebuffers(1,&checked);
        free_bytes -= std::size_t(width) * height * 4;
        free_list.erase(selected);
        glBindTexture(GL_TEXTURE_2D, tex);
        texture_parameters();
        return tex;
    }

    std::shared_ptr<const GlesTextureBacking> wrap_gl(GLuint texture, unsigned width, unsigned height,
                                                      bool pls_storage, std::shared_ptr<std::uint64_t> readback_counter = {}, bool validated = false) {
        // Ownership transfers on entry, including an allocation failure
        // before the weak registry entry is installed.
        struct Unpublished {
            GlesTexturePool& pool;
            GLuint name;
            ~Unpublished(){if (name) pool.delete_pooled_texture(name);}
        } held{*this,texture};
        reclaim_retired_gl();
        auto backing = std::make_shared<GlesTextureBacking>(
            renderer_token, weak_from_this(), 0, width, height, pls_storage, readback_counter);
        live_backings.push_back(backing);
        backing->texture=std::exchange(held.name,GLuint(0));
        backing->target_validated = validated;
        return backing;
    }

    void read_texture_gl(GLuint tex, unsigned width, unsigned height,
                         std::vector<unsigned char>& destination, std::uint64_t* counter) {
        if (!read_fbo) {
            glGenFramebuffers(1, &read_fbo);
            if (!read_fbo) throw std::runtime_error("GL returned backing read FBO zero");
        }
        GLint prev_fbo = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, read_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
            glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prev_fbo));
            throw std::runtime_error("incomplete GLES backing readback FBO");
        }
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        const auto stride = std::size_t(width) * 4, bytes = stride * height;
        if (read_buffer.size() != bytes) read_buffer.resize(bytes);
        glReadPixels(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height),
                     GL_RGBA, GL_UNSIGNED_BYTE, read_buffer.data());
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prev_fbo));
        gl_check("read GLES backing RGBA frame");
        if (counter) *counter += bytes;
        std::vector<unsigned char> flipped(bytes);
        for (unsigned y = 0; y < height; ++y)
            std::memcpy(flipped.data() + y * stride, read_buffer.data() + (height - 1 - y) * stride, stride);
        destination.swap(flipped);
    }

    void evacuate_backing_gl(const GlesTextureBacking& backing) {
        if (!backing.texture && !backing.upright_texture) return;
        if (backing.texture && backing.retained_cpu_pixels.empty()) {
            read_texture_gl(backing.texture, backing.width, backing.height,
                            backing.retained_cpu_pixels, backing.readback_counter.get());
        }
        if (backing.texture) {
            delete_pooled_texture(backing.texture);
            backing.texture = 0;
        }
        if (backing.upright_texture) {
            delete_pooled_texture(backing.upright_texture);
            backing.upright_texture = 0;
        }
        backing.sampled_in_scene = false;
    }

#if SELENIS_HAS_SERICA
unsigned acquire(unsigned width, unsigned height, bool pls, bool& validated) override {
        return try_acquire_gl(width, height, pls, nullptr, &validated);
    }
    std::shared_ptr<const serica::GpuRgbaBacking> adopt(unsigned texture, unsigned width, unsigned height,
        bool pls, bool validated, std::shared_ptr<std::uint64_t> read_bytes) override {
        return wrap_gl(texture, width, height, pls, std::move(read_bytes), validated);
    }
#endif

    void evacuate_all_gl() {
        for (const auto& weak : live_backings) {
            if (const auto backing = weak.lock()) {
                evacuate_backing_gl(*backing);
            }
        }
        live_backings.clear();
        std::vector<PooledTexture> pending;
        {
            std::lock_guard<std::mutex> lock(mutex);
            pending.swap(retired);
        }
        for (auto& item : pending)
            if (item.texture) delete_pooled_texture(item.texture);
        for (auto& item : free_list)
            if (item.texture) delete_pooled_texture(item.texture);
        free_list.clear();
        free_bytes = 0;
        if (read_fbo) {
            glDeleteFramebuffers(1, &read_fbo);
            read_fbo = 0;
        }
        std::vector<unsigned char>{}.swap(read_buffer);
    }
};

inline GlesTextureBacking::~GlesTextureBacking() {
    if (!texture && !upright_texture) return;
    if (const auto owner = pool.lock()) {
        std::lock_guard<std::mutex> lock(owner->mutex);
        if (texture) owner->retired.push_back({texture, width, height, pls_storage, target_validated});
        if (upright_texture) owner->retired.push_back({upright_texture, width, height, false});
    }
    texture = 0;
    upright_texture = 0;
}

inline void GlesTextureBacking::materialize_rgba(std::vector<unsigned char>& destination) const {
    if (!retained_cpu_pixels.empty()) {
        destination = retained_cpu_pixels;
        return;
    }
    const auto owner = pool.lock();
    if (!owner || !texture)
        throw std::logic_error("GLES texture backing has retired before CPU materialization");
    owner->require_owner();
    CurrentScope current(owner->display);
    current.bind(owner->surface, owner->context);
    owner->read_texture_gl(texture, width, height, retained_cpu_pixels, readback_counter.get());
    current.finish();
    destination = retained_cpu_pixels;
}

struct SceneTextures {
    enum class Format { rgba, rule_alpha, ordinary_alpha };
    struct Key {
        const void* address;
        Format format;
        bool operator<(const Key& other) const noexcept {
            if (format != other.format) return format < other.format;
            return std::less<const void*>{}(address, other.address);
        }
    };
    static Key key(const RgbaImage* image) { return {image, Format::rgba}; }
    static Key key(const RuleTransitionMask* mask) { return {mask, Format::rule_alpha}; }
    static Key key(const OrdinaryMaskImage* mask) { return {mask, Format::ordinary_alpha}; }
    template<class Mask>
    using MaskSources = std::map<const Mask*, std::pair<std::size_t, std::shared_ptr<const Mask>>>;

    struct Entry {
        std::weak_ptr<const SurfaceSourceOwner> owner;
        std::weak_ptr<const void> backing;
        const SurfaceSourceOwner* owner_ptr;
        std::uint64_t revision, used;
        std::size_t bytes;
        GLuint texture;
        bool has_source_owner = true;
        bool matches(const DrawQuad* draw) const noexcept {
            if (!draw || !same_scene_owner(backing, draw->image)) return false;
            if (!has_source_owner) return immutable_scene_image(draw);
            return owner_ptr == draw->source_owner.get() && revision == draw->captured_source_revision
                && same_scene_owner(owner, draw->source_owner);
        }
    };
    using Entries = std::map<Key, Entry>;
    Entries entries;
    std::size_t bytes = 0, rgba_bytes = 0;

    Entries::iterator erase(Entries::iterator it) {
        glDeleteTextures(1,&it->second.texture);
        bytes -= it->second.bytes;
        if (it->first.format == Format::rgba) rgba_bytes -= it->second.bytes;
        return entries.erase(it);
    }
    void clear() { while (!entries.empty()) erase(entries.begin()); }
    void reserve_frame(const std::map<const RgbaImage*,std::size_t>& images,
                       const std::vector<const DrawQuad*>& qualified,
                       const MaskSources<RuleTransitionMask>& rules,
                       const MaskSources<OrdinaryMaskImage>& masks,
                       std::size_t spare_bytes, std::size_t spare_count) {
        // Current frame costs have already been admitted, including current
        // persistent hits. Only the other entries consume the spare budget.
        std::size_t idle_bytes = 0, idle_count = 0;
        const auto idle_mask = [](const auto& draws, auto* address, const Entry& entry) {
            const auto found = draws.find(address);
            return found == draws.end() || !same_scene_owner(entry.backing, found->second.second);
        };
        const auto idle = [&](const auto& row) {
            const auto [address, format] = row.first;
            switch (format) {
            case Format::rule_alpha:
                return idle_mask(rules, static_cast<const RuleTransitionMask*>(address), row.second);
            case Format::ordinary_alpha:
                return idle_mask(masks, static_cast<const OrdinaryMaskImage*>(address), row.second);
            case Format::rgba: {
                const auto found = images.find(static_cast<const RgbaImage*>(address));
                return found == images.end() || !row.second.matches(qualified[found->second]);
            }
            }
            return true;
        };
        for (auto it=entries.begin(); it!=entries.end();) {
            if ((it->second.has_source_owner && it->second.owner.expired()) || it->second.backing.expired()) it=erase(it);
            else {
                if (idle(*it)) { idle_bytes+=it->second.bytes; ++idle_count; }
                ++it;
            }
        }
        if (idle_bytes<=spare_bytes && idle_count<=spare_count) return;
        std::vector<Entries::iterator> victims;
        victims.reserve(idle_count);
        for (auto it=entries.begin();it!=entries.end();++it) if (idle(*it)) victims.push_back(it);
        std::sort(victims.begin(),victims.end(),[](auto a,auto b){return a->second.used<b->second.used;});
        for (auto victim:victims) {
            if (idle_bytes<=spare_bytes && idle_count<=spare_count) break;
            idle_bytes-=victim->second.bytes; --idle_count; erase(victim);
        }
    }
    GLuint find(const RgbaImage* image,const DrawQuad* draw,std::uint64_t frame) {
        const auto it=entries.find(key(image));
        if (it==entries.end() || !it->second.matches(draw)) return 0;
        it->second.used=frame; return it->second.texture;
    }
    template<class Mask>
    GLuint find_mask(const std::shared_ptr<const Mask>& mask, std::uint64_t frame) {
        const auto it = entries.find(key(mask.get()));
        if (it == entries.end() || !same_scene_owner(it->second.backing, mask)) return 0;
        it->second.used = frame;
        return it->second.texture;
    }
    template<class Mask>
    void publish_mask(const std::shared_ptr<const Mask>& mask, GLuint texture, std::uint64_t frame) {
        const auto id = key(mask.get());
        const auto prior = entries.find(id);
        if (prior != entries.end()) erase(prior);
        const auto size = mask->values.capacity();
        entries.emplace(id, Entry{{}, mask, nullptr, 0, frame, size, texture, false});
        bytes += size;
    }
    bool publish(const DrawQuad* draw,GLuint texture,std::uint64_t frame) {
        if (immutable_scene_image(draw)) {
            const auto& backing=draw->image;
            const auto prior=entries.find(key(backing.get()));
            if (prior!=entries.end()) erase(prior);
            const auto size=backing->pixels.size();
            entries.emplace(key(backing.get()),Entry{{},backing,nullptr,0,frame,size,texture,false});
            bytes+=size; rgba_bytes+=size; return true;
        }
        if (!draw || !draw->captured_source_revision
                || !same_scene_owner(draw->source_owner,draw->source_owner->weak_from_this())
                || draw->source_owner->revision()!=*draw->captured_source_revision) return false;
        // Never cache an invented pairing, a derived color-key image or a raw
        // RgbaImage. Foreign-thread or editing owners still use today's bytes
        // by means of the ordinary frame-local upload.
        std::shared_ptr<const RgbaImage> backing;
        try { backing=draw->source_owner->rgba_image(); }
        catch(const std::logic_error&) { return false; }
        if (backing!=draw->image || !same_scene_owner(backing,draw->image)) return false;
        const auto prior=entries.find(key(backing.get()));
        if (prior!=entries.end()) erase(prior);
        const auto size=backing->pixels.size();
        entries.emplace(key(backing.get()),Entry{draw->source_owner,backing,draw->source_owner.get(),
            *draw->captured_source_revision,frame,size,texture,true});
        bytes+=size; rgba_bytes+=size; return true;
    }
    Entries::iterator alias(const LayerSurfaceAlias& a) {
        if (a.availability!=LayerSurfaceAvailability::available) return entries.end();
        auto img=a.image;
        if (a.source_owner) {
            std::shared_ptr<const RgbaImage> backing;
            try { backing=a.source_owner->rgba_image(); }
            catch(const std::logic_error&) { return entries.end(); }
            if (img && (img!=backing || !same_scene_owner(img,backing))) return entries.end();
            img=std::move(backing);
        }
        if (!img) return entries.end();
        const auto it=entries.find(key(img.get()));
        if (it==entries.end() || !it->second.has_source_owner || !same_scene_owner(it->second.backing,img)) return entries.end();
        if (a.source_owner && (it->second.owner_ptr!=a.source_owner.get()
                || !same_scene_owner(it->second.owner,a.source_owner)
                || it->second.revision!=a.source_owner->revision())) return entries.end();
        return it;
    }
};

struct SceneTargets {
    GLuint fbo=0, target=0, back=0, white=0, transparent=0;
    unsigned width=0, height=0;
    static void discard_texture(GLuint& name) {
        if(name) { glDeleteTextures(1,&name); name=0; }
    }
    void clear() {
        if(fbo) { glDeleteFramebuffers(1,&fbo); fbo=0; }
        discard_texture(target); discard_texture(back); discard_texture(white); discard_texture(transparent);
        width=height=0;
    }
    void release_unused(unsigned w,unsigned h,bool need_back,bool need_white,bool need_transparent) {
        if(w!=width || h!=height) clear();
        if(!need_back) discard_texture(back);
        if(!need_white) discard_texture(white);
        if(!need_transparent) discard_texture(transparent);
    }
    static GLuint make(unsigned w,unsigned h,const unsigned char* pixels) {
        GLuint name=0;
        glGenTextures(1,&name);
        try {
            if(!name)throw std::runtime_error("GL returned scene texture zero");
            glBindTexture(GL_TEXTURE_2D,name); texture_parameters();
            glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,static_cast<GLsizei>(w),static_cast<GLsizei>(h),
                0,GL_RGBA,GL_UNSIGNED_BYTE,pixels);
            gl_check("allocate scene texture");
        } catch (...) { discard_texture(name); throw; }
        return name;
    }
    bool bind(unsigned w,unsigned h,bool need_back,bool need_white,bool need_transparent,
              GlesTexturePool* tex_pool=nullptr) {
        bool reused=fbo!=0;
        try {
            if (target) {
                glBindFramebuffer(GL_FRAMEBUFFER,fbo);
            } else {
                GLuint checked=0;
                target=tex_pool ? tex_pool->try_acquire_gl(w,h,false,&checked) : 0;
                if (checked) {
                    if (fbo) glDeleteFramebuffers(1,&fbo);
                    fbo=checked;
                    glBindFramebuffer(GL_FRAMEBUFFER,fbo);
                    gl_check("bind checked scene target");
                    reused=true;
                } else {
                    if (!target) target=make(w,h,nullptr);
                    const bool fresh=!fbo;
                    if (fresh) {
                        glGenFramebuffers(1,&fbo);
                        if (!fbo) throw std::runtime_error("GL returned scene framebuffer zero");
                    }
                    glBindFramebuffer(GL_FRAMEBUFFER,fbo);
                    glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,target,0);
                    if (glCheckFramebufferStatus(GL_FRAMEBUFFER)!=GL_FRAMEBUFFER_COMPLETE)
                        throw std::runtime_error("GL RGBA8 framebuffer incomplete");
                    if (fresh) for (const auto channel : {GL_RED_BITS,GL_GREEN_BITS,GL_BLUE_BITS,GL_ALPHA_BITS}) {
                        GLint bits=0;glGetIntegerv(channel,&bits);
                        if (bits<8) throw std::runtime_error("GL framebuffer lacks eight-bit RGBA components");
                    }
                    gl_check(fresh ? "configure scene target" : "reattach scene target");
                }
                width=w;height=h;
            }
            if (need_back && !back) back=make(w,h,nullptr);
            if (need_white && !white) {
                const unsigned char pixels[]={255,255,255,255};
                white=make(1,1,pixels);
            }
            if (need_transparent && !transparent) {
                const unsigned char pixels[]={0,0,0,0};
                transparent=make(1,1,pixels);
            }
        } catch (...) { clear(); throw; }
        return reused;
    }
    GLuint take_target(GlesTexturePool& pool) noexcept {
        const GLuint out = target;
        target = 0;
        if (fbo && pool.keep_checked_target(out,fbo)) {
            fbo=0;
            glBindFramebuffer(GL_FRAMEBUFFER,0);
        } else if (fbo) {
            glBindFramebuffer(GL_FRAMEBUFFER,fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,0,0);
        }
        return out;
    }
};
