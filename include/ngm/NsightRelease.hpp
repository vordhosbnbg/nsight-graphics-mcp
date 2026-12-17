#pragma once

#include <array>
#include <string>
#include <string_view>

namespace ngm {
// Bind each spelling of a producer to one exact public build. A newer CLI,
// a matching directory name or a shared helper hash cannot qualify an export.
struct NsightRelease {
    const char* cli_version;
    const char* metadata_version;
    const char* build;
    const char* worker_key;
    bool frame_boundary = false;
    bool recorded_state = false;
    bool multi_interval = false;
    bool replay = false;
    bool trace_markers = false;
    bool regime_nan = false;
    // The remaining four files in the draw-value source contract are identical.
    const char* vulkan_replay_sha256 = nullptr;
    const char* canonical_procedures_sha256 = nullptr;

    std::string profile(std::string_view suffix) const {
        return std::string("nsight-") + metadata_version + "-build-" + build + "-" + std::string(suffix);
    }
    std::string trace_version() const {
        return std::string(cli_version) + " (build " + build + ") (public-release)";
    }
};

inline constexpr std::array nsight_releases{
    NsightRelease{.cli_version = "2026.4.1.0",
                  .metadata_version = "2026.4.1",
                  .build = "39480173",
                  .worker_key = "2026_4",
                  .frame_boundary = true,
                  .recorded_state = true,
                  .multi_interval = true,
                  .replay = true,
                  .trace_markers = true,
                  .regime_nan = true,
                  .vulkan_replay_sha256 = "cacad481c213b3091e4c3dfda1efd64b535778434f400565c27aa4350b8a2595",
                  .canonical_procedures_sha256 = "bb05580e4f15be4e55a79f7e63ade7b5d476975be902ff4c9bcf1b7d1f891908"},
    NsightRelease{.cli_version = "2026.3.1.0",
                  .metadata_version = "2026.3.1",
                  .build = "38722833",
                  .worker_key = "2026_3",
                  .frame_boundary = true,
                  .recorded_state = true,
                  .multi_interval = true,
                  .replay = true,
                  .trace_markers = true,
                  .regime_nan = true,
                  .vulkan_replay_sha256 = "a4e0f9ddbb097b8bc131a55eb574e9306b74222a84ed5f67365bc3ad39a46bfa",
                  .canonical_procedures_sha256 = "f889fbdbc6bb134e95f67ad9942ea2b41230b3c25e6ee01f40b5ea590cb50108"},
    NsightRelease{"2026.2.0.0", "2026.2.0", "37991608", "2026_2"}};

inline constexpr const NsightRelease* nsight_release(std::string_view cli_version, std::string_view build) {
    for(const auto& release : nsight_releases)
        if(cli_version == release.cli_version && build == release.build)
            return &release;
    return nullptr;
}

inline const NsightRelease* trace_release(std::string_view producer) {
    for(const auto& release : nsight_releases)
        if(producer == release.trace_version())
            return &release;
    return nullptr;
}
} // namespace ngm
