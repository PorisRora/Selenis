// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/emote_surface.hpp"
#include "serica/psb_player.hpp"
#include "selenis/resources.hpp"
#include <string_view>
#include <vector>
#include <utility>

namespace serica { enum class PsbArchiveRole; }
namespace selenis {
struct EmoteLayerRequest {
    std::string id;
    std::vector<std::string> files;
    int width = 0, height = 0;
    bool progress = true;
    std::pair<unsigned, unsigned> renderer_size{};
};

enum class PsbV2Encoding { filtered, plaintext };
std::pair<unsigned, unsigned> psb_canvas_size(const EmoteLayerRequest&, const serica::EmotePlayer&);

class PsbEmoteBackend {
public:
    explicit PsbEmoteBackend(PsbV2Encoding v2 = PsbV2Encoding::filtered) : v2_(v2) {}
    static constexpr std::string_view version = "Selenis PSB v4\nPlayer E-5";
    std::shared_ptr<EmoteSurface> load(const Resources&, std::string_view key,
        const EmoteLayerRequest&, std::shared_ptr<SurfaceCache>, std::function<std::uint32_t()> clock,
        std::shared_ptr<serica::PsbFrameRenderer> renderer = {});
    std::shared_ptr<EmoteSurface> load(const Resources&, const std::vector<std::string>& keys,
        const EmoteLayerRequest&, std::shared_ptr<SurfaceCache>, std::function<std::uint32_t()> clock,
        std::shared_ptr<serica::PsbFrameRenderer> renderer = {});
private:
    struct ArchiveDigest;
    std::pair<std::shared_ptr<const serica::PsbModel>, std::shared_ptr<ArchiveDigest>> load_archive(const Resources&,
        std::string_view key, serica::PsbArchiveRole, bool retain_bc3);
    struct Resident {
        std::optional<ImmutableResourceIdentity> identity;
        std::weak_ptr<const serica::PsbModel> model;
        std::size_t byte_charge;
        std::shared_ptr<ArchiveDigest> archive;
        bool retains_bc3;
        serica::PsbArchiveRole role;
        std::shared_ptr<const serica::PsbModel> warm_model;
    };
    void remember(std::vector<Resident>::iterator, const std::shared_ptr<const serica::PsbModel>&);
    PsbV2Encoding v2_;
    std::vector<Resident> residents_;
};
}
