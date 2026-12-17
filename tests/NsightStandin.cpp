#include "CppEvidenceFixture.hpp"
#include "DescriptorStateFixture.hpp"
#include "DrawStateFixture.hpp"
#include "PushStateFixture.hpp"
#include "ReplayTimingFixture.hpp"
#include "Vulkan13Fixture.hpp"
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
std::string environment(const char* name) {
    const auto* value = std::getenv(name);
    return value == nullptr ? "" : value;
}

std::string value(const std::vector<std::string>& arguments, std::string_view name) {
    for(std::size_t index = 0; index < arguments.size(); ++index) {
        if(arguments[index] == name && index + 1 < arguments.size()) {
            return arguments[index + 1];
        }
        const auto prefix = std::string(name) + '=';
        if(arguments[index].starts_with(prefix)) {
            return arguments[index].substr(prefix.size());
        }
    }
    return {};
}

bool has(const std::vector<std::string>& arguments, std::string_view name) {
    for(const auto& argument : arguments) {
        if(argument == name) {
            return true;
        }
    }
    return false;
}

[[noreturn]] void hang() {
    const auto child = fork();
    if(child < 0) {
        std::exit(7);
    }
    if(child == 0) {
        setsid();
        signal(SIGTERM, SIG_IGN);
        while(true) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    }
    signal(SIGTERM, SIG_IGN);
    {
        std::ofstream stream(environment("NGM_STANDIN_PIDS"));
        stream << getpid() << '\n' << child << '\n';
    }
    std::cout << "ready\n" << std::flush;
    while(true) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}

int launch_target(const std::vector<std::string>& arguments) {
    const auto executable = value(arguments, "--exe");
    auto working_directory = value(arguments, "--working-dir");
    if(working_directory.empty()) {
        working_directory = value(arguments, "--dir");
    }
    std::vector<std::string> target_arguments{executable};
    std::istringstream tokens(value(arguments, "--args"));
    for(std::string token; tokens >> token;) {
        target_arguments.push_back(std::move(token));
    }
    std::vector<char*> raw;
    for(auto& argument : target_arguments) {
        raw.push_back(argument.data());
    }
    raw.push_back(nullptr);
    const auto child = fork();
    if(child == 0) {
        if(chdir(working_directory.c_str()) != 0) {
            _exit(91);
        }
        execv(executable.c_str(), raw.data());
        _exit(92);
    }
    int status = 0;
    if(child < 0 || waitpid(child, &status, 0) < 0 || !WIFEXITED(status)) {
        return 93;
    }
    return WEXITSTATUS(status);
}
} // namespace

int main(int argc, char** argv) {
    const auto name = std::filesystem::path(argv[0]).filename().string();
    const std::vector<std::string> arguments(argv + 1, argv + argc);
    for(const auto* key : {"LD_LIBRARY_PATH", "VK_DRIVER_FILES", "VK_ICD_FILENAMES", "SDL_VIDEODRIVER",
                           "QT_QPA_PLATFORM", "DISABLE_VK_LAYER_LUNARG_override", "VK_LOADER_LAYERS_DISABLE",
                           "VK_LOADER_DEBUG", "HOME", "XDG_CONFIG_HOME", "TMPDIR"})
        std::cerr << "NGM_ENV " << key << '=' << environment(key) << '\n';
    if(name == "target with spaces") {
        std::ofstream stream(environment("NGM_TARGET_RECORD"), std::ios::app);
        stream << "pid=" << getpid() << "\ncwd=" << std::filesystem::current_path().string() << '\n';
        stream << "xdg_data_dirs=" << environment("XDG_DATA_DIRS") << '\n';
        for(const auto& argument : arguments) {
            stream << argument.size() << ':' << argument << '\n';
        }
        const auto evidence = value(arguments, "--many-evidence");
        if(!evidence.empty()) {
            std::filesystem::create_directories(evidence);
            for(int i = 0; i < 520; ++i)
                std::ofstream(std::filesystem::path(evidence) / (std::to_string(i) + ".txt")) << "application evidence";
        }
        std::cout << "target stdout\n";
        std::cerr << "target stderr\n";
        return 0;
    }
    const bool is_cli = name == "ngfx";
    const bool newer = environment("NGM_STANDIN_2026_4") == "1";
    const auto cli_version = newer ? "2026.4.1.0" : "2026.3.1.0";
    const auto metadata_version = newer ? "2026.4.1" : "2026.3.1";
    const auto build_id = newer ? "39480173" : "38722833";
    const bool capture = name == "ngfx-capture";
    const auto expected_data_dirs = environment("NGM_EXPECT_XDG_DATA_DIRS");
    if(!expected_data_dirs.empty() && environment("XDG_DATA_DIRS") != expected_data_dirs) {
        std::cerr << "stand-in received unexpected XDG_DATA_DIRS\n";
        return 83;
    }
    if(has(arguments, "--version")) {
        if(environment("NGM_BAD_VERSION_TOOL") == name) {
            std::cout << "not a recognizable version\n";
        } else {
            if(is_cli) {
                std::cout << "NVIDIA (R) Nsight Graphics CLI\n";
            }
            const bool mismatch = environment("NGM_MISMATCH_TOOL") == name;
            const bool old = environment("NGM_PROFILE_OLD_RELEASE") == "1";
            const auto version = mismatch ? "2025.1.0.0" : old ? "2026.2.0.0" : cli_version;
            const auto build = environment("NGM_MISMATCH_BUILD") == name ? "99999999" : old ? "37991608" : build_id;
            std::cout << (is_cli ? "Version " : "Version: ") << version << " (build " << build << ") (stand-in)\n";
        }
        return is_cli || environment("NGM_DISCOVERY_EXIT_ONE_TOOL") == name ? 1 : 0;
    }
    if(has(arguments, "--help") || has(arguments, "--help-all")) {
        if(environment("NGM_BAD_HELP_TOOL") == name) {
            std::cout << "unrelated program --help --version\n";
        } else if(is_cli) {
            std::cout << "NVIDIA Nsight Graphics [general_options] [activity_options]:\n--version --help --help-all\n";
            for(const auto* option : {"--activity",
                                      "--platform",
                                      "--exe",
                                      "--dir",
                                      "--output-dir",
                                      "--wait-frames",
                                      "--args",
                                      "--env",
                                      "--no-timeout",
                                      "--auto-export",
                                      "--architecture",
                                      "--metric-set-name",
                                      "--set-gpu-clocks",
                                      "--collect-screenshot",
                                      "--max-duration-ms",
                                      "--start-after-frames",
                                      "--start-after-submits",
                                      "--limit-to-frames",
                                      "--limit-to-submits",
                                      "--time-every-action",
                                      "--hes-enabled",
                                      "--start-with-ngfx-sdk"}) {
                if(environment("NGM_OMIT_CPP_OPTION") != option && environment("NGM_OMIT_PROFILE_OPTION") != option) {
                    std::cout << ' ' << option;
                }
            }
            std::cout << '\n';
        } else if(capture) {
            std::cout << "NVIDIA Nsight Graphics Capture CLI Tool\n--version --help --exe --working-dir --args "
                         "--output-file --output-dir --capture-frame --frame-count --delimiter-present "
                         "--delimiter-vk-frame-boundary-ext --delimiter-graphics-capture-api "
                         "--terminate-after-capture";
            if(environment("NGM_OMIT_CAPTURE_NO_BUNDLE_REPLAYER") != "1") {
                std::cout << " --no-bundle-replayer";
            }
            if(environment("NGM_PROFILE_OLD_RELEASE") != "1") {
                std::cout << " --no-low-disk-space-check";
            }
            std::cout << '\n';
        } else {
            std::cout << "NVIDIA Nsight Graphics Replayer CLI Tool\n--version --help";
            for(const auto* option : {"--metadata", "--metadata-functions", "--metadata-objects", "--metadata-logs",
                                      "--metadata-screenshot", "--loop-count", "--present-app", "--verbose"}) {
                if(environment("NGM_OMIT_REPLAY_OPTION") != option) {
                    std::cout << ' ' << option;
                }
            }
            std::cout << '\n';
        }
        return is_cli || environment("NGM_DISCOVERY_EXIT_ONE_TOOL") == name ? 1 : 0;
    }

    auto mode = environment("NGM_STANDIN_MODE");
    if(const auto* replay_mode = std::getenv("NGM_STANDIN_REPLAY_MODE");
       name == "ngfx-replay" && replay_mode != nullptr) {
        mode = replay_mode;
    }
    if(name == "ngfx-replay" && !value(arguments, "--loop-count").empty() &&
       !environment("NGM_STANDIN_BATCH_REPLAY_MODE").empty())
        mode = environment("NGM_STANDIN_BATCH_REPLAY_MODE");
    if(is_cli && !environment("NGM_STANDIN_CPP_MODE").empty()) {
        mode = environment("NGM_STANDIN_CPP_MODE");
    }
    if(is_cli && value(arguments, "--activity") == "GPU Trace Profiler" &&
       !environment("NGM_STANDIN_PROFILE_MODE").empty())
        mode = environment("NGM_STANDIN_PROFILE_MODE");
    if(is_cli && mode.empty() && std::filesystem::path(value(arguments, "--exe")).filename() == "ngfx-replay.bin")
        mode = "timing-analysis";
    std::cerr << "stand-in diagnostic only\n";
    if(mode == "hang") {
        hang();
    }
    if(mode == "fail") {
        std::cout << "Version: 2026.3.1.0 (build 38722833)\n";
        return 1;
    }
    if(is_cli && value(arguments, "--activity") == "GPU Trace Profiler") {
        namespace fs = std::filesystem;
        if(value(arguments, "--set-gpu-clocks") != "unaltered" || value(arguments, "--collect-screenshot") != "0" ||
           !has(arguments, "--auto-export") || value(arguments, "--platform") != "Linux (x86_64)")
            return 86;
        const auto target_exit = launch_target(arguments);
        if(target_exit || mode == "missing")
            return target_exit;
        const auto output = fs::path(value(arguments, "--output-dir"));
        const auto tables = output / "BASE_UNLOCKED";
        fs::create_directories(tables);
        std::ofstream(output / "synthetic.ngfx-gputrace") << "CPU synthetic trace, not Nsight binary evidence";
        if(mode == "duplicate-trace")
            std::ofstream(output / "second.ngfx-gputrace") << "duplicate";
        const bool sdk_start = has(arguments, "--start-with-ngfx-sdk");
        const bool frames = sdk_start || !value(arguments, "--start-after-frames").empty();
        const std::string unit = frames ? "frames" : "submits", suffix = frames ? " Frames" : " Submits";
        std::vector<std::string> target_options;
        std::istringstream tokens(value(arguments, "--args"));
        for(std::string token; tokens >> token;)
            target_options.push_back(std::move(token));
        const bool old = environment("NGM_PROFILE_OLD_RELEASE") == "1";
        std::ofstream(tables / "REPRO_INFO.xls")
            << "Product Version\t"
            << (mode == "wrong-producer" ? "2026.9.0.0"
                : old                    ? "2026.2.0.0"
                                         : cli_version)
            << " (build " << (old ? "37991608" : build_id) << ") (public-release)\n"
            << "Device Name\tCPU stand-in (not GPU evidence)" << value(target_options, "--profile-gpu")
            << "\nDriver Version\tsynthetic" << value(target_options, "--profile-driver") << "\nAPI\tVulkan\n"
            << "GPU Clocks\t" << (mode == "settings" ? "Base" : "Unaltered") << "\nMetric Set\t"
            << value(arguments, "--metric-set-name") << "\nMulti-Pass Metrics\tDisabled\nStart After\t"
            << (sdk_start ? (mode == "wrong-replay-trigger" ? "0 Frames" : "Replay Pass Start")
                          : value(arguments, "--start-after-" + unit) + suffix)
            << "\nLimited To\t" << value(arguments, "--limit-to-" + unit) << suffix << "\nMax Duration \t"
            << value(arguments, "--max-duration-ms") << " ms\n";
        if(mode != "missing-action-control") {
            std::ofstream(tables / "REPRO_INFO.xls", std::ios::app)
                << "Time Every Action\t"
                << ((has(arguments, "--time-every-action") != (mode == "wrong-action-control")) ? "Yes" : "No") << '\n';
        }
        if(fs::path(value(arguments, "--exe")).filename() == "ngfx-replay.bin") {
            const auto input = target_options.empty() ? std::string() : target_options.back();
            std::ofstream(tables / "REPRO_INFO.xls", std::ios::app)
                << "Graphics Capture File\t" << (mode == "wrong-replay-input" ? input + ".wrong" : input)
                << "\nProcess File Name\t"
                << (mode == "wrong-replay-target" ? "/wrong/replayer" : value(arguments, "--exe")) << '\n';
        }
        std::ofstream(tables / "FRAME.xls") << "GPU frame time\t0.5\n";
        std::ofstream(tables / "GPUTRACE_FRAME.xls") << "synthetic.metric\t1\nsecond.metric\t2\n";
        std::ofstream(tables / "D3DPERF_EVENTS.xls")
            << "event_text\ttime_ms\nsynthetic.work\t0.1\nsynthetic.work\t0.2\n";
        std::ofstream(tables / "GPUTRACE_REGIMES.xls")
            << "flattened_event_name\tsynthetic.metric\tsynthetic.metric\nsynthetic.work\t1\t2\nsynthetic.work\t3\t4\n";
        if(auto values = value(target_options, "--profile-values"); !values.empty()) {
            std::ofstream stream(tables / "GPUTRACE_REGIMES.xls");
            const auto label = has(target_options, "--profile-other-label") ? "other.work" : "synthetic.work";
            stream << "flattened_event_name\tsynthetic.metric" << value(target_options, "--profile-column") << '\n';
            std::istringstream items(values);
            for(std::string item; std::getline(items, item, ',');)
                stream << label << '\t' << item << '\n';
        }
        if(has(target_options, "--profile-undefined-regimes"))
            std::ofstream(tables / "GPUTRACE_REGIMES.xls")
                << "flattened_event_name\tsynthetic.metric\tsynthetic.metric\nsynthetic.work\tnan\t2\nall."
                   "undefined\tnan\tnan\n";
        if(mode == "header-only" || has(target_options, "--profile-header-only")) {
            std::ofstream(tables / "D3DPERF_EVENTS.xls") << "event_text\ttime_ms\n";
            std::ofstream(tables / "GPUTRACE_REGIMES.xls")
                << "flattened_event_name\tsynthetic.metric\tsynthetic.metric\n";
        }
        if(mode == "timing-analysis") {
            const auto ordinal = value(arguments, "--start-after-frames");
            const auto interval = ordinal.empty() ? 0 : std::stoull(ordinal);
            std::ofstream(tables / "D3DPERF_EVENTS.xls") << ngm::check::timing::event_table(interval);
            std::ofstream(tables / "GPUTRACE_REGIMES.xls") << ngm::check::timing::regime_table(interval);
        }
        if(const auto fixtures = environment("NGM_STANDIN_PROFILE_EXPORT_ROOT"); !fixtures.empty())
            for(const auto* table : {"FRAME.xls", "GPUTRACE_FRAME.xls", "D3DPERF_EVENTS.xls", "GPUTRACE_REGIMES.xls"})
                fs::copy_file(fs::path(fixtures) / (std::string(table) + ".tsv"), tables / table,
                              fs::copy_options::overwrite_existing);
        if(has(target_options, "--profile-wide-empty-header")) {
            std::ofstream wide(tables / "GPUTRACE_REGIMES.xls");
            wide << "flattened_event_name";
            for(unsigned column = 0; column < 64; ++column)
                wide << '\t' << std::string(4096, '"');
            wide << '\n';
        }
        if(mode == "malformed")
            std::ofstream(tables / "GPUTRACE_FRAME.xls") << "bad\tnan\n";
        if(mode == "oversize")
            std::ofstream(tables / "GPUTRACE_FRAME.xls") << std::string(16 * 1024 * 1024 + 1, 'x');
        if(mode == "hardlink")
            fs::create_hard_link(output / "synthetic.ngfx-gputrace", output / "linked-trace");
        if(mode == "symlink") {
            fs::remove(tables / "GPUTRACE_FRAME.xls");
            fs::create_symlink("FRAME.xls", tables / "GPUTRACE_FRAME.xls");
        }
        return 0;
    }
    if(is_cli) {
        if(value(arguments, "--activity") != "Generate C++ Capture" ||
           value(arguments, "--platform") != "Linux (x86_64)" || !has(arguments, "--no-timeout") ||
           value(arguments, "--env") != "NSIGHT_SUGGEST_GRAPHICS_CAPTURE=0" ||
           value(arguments, "--wait-frames").empty() ||
           !std::filesystem::is_directory(value(arguments, "--output-dir"))) {
            return 85;
        }
        const auto target_exit = launch_target(arguments);
        if(target_exit != 0 || mode == "missing") {
            return target_exit;
        }
        const auto project =
            std::filesystem::path(value(arguments, "--output-dir")) / "CppCaptures/cpu-synthetic-project";
        std::filesystem::create_directories(project);
        const bool vulkan13_case = value(arguments, "--args").find("--vulkan13-cpp") != std::string::npos;
        const bool push_case = value(arguments, "--args").find("--push-cpp") != std::string::npos;
        const bool descriptor_case = value(arguments, "--args").find("--descriptor-cpp") != std::string::npos;
        const bool state_case = vulkan13_case || descriptor_case || push_case ||
                                value(arguments, "--args").find("--state-cpp") != std::string::npos;
        struct Source {
            std::string path, text;
        };
        std::uint64_t timing_interval = 0;
        if(mode == "timing-analysis") {
            std::istringstream tokens(value(arguments, "--args"));
            std::string input;
            for(std::string token; tokens >> token;)
                input = std::move(token);
            std::ifstream capture_file(input);
            std::uint64_t count = 0;
            for(std::string line; std::getline(capture_file, line);)
                if(line.starts_with("frame_count="))
                    count = std::stoull(line.substr(12));
            const auto wait = std::stoull(value(arguments, "--wait-frames"));
            if((count != 1 && count != 3) || wait < std::max(std::uint64_t{2}, count))
                return 87;
            timing_interval = wait - std::max(std::uint64_t{2}, count);
        }
        const auto state_sources = mode == "timing-analysis" ? ngm::check::timing::sources<Source>(timing_interval)
                                   : vulkan13_case           ? ngm::check::vulkan13::sources<Source>()
                                   : descriptor_case         ? ngm::check::descriptor::sources<Source>()
                                   : push_case               ? ngm::check::push::sources<Source>()
                                                             : ngm::check::state::sources<Source>(true);
        for(const auto* file : {"CommandLists.h",        "ReplayProcedures.h",
                                "FrameReset00.cpp",      "ReplayProcedures.cpp",
                                "PerfMarkersReset.cpp",  "PerfMarkersSetup.cpp",
                                "WinResourcesReset.cpp", "WinResourcesSetup.cpp",
                                "Resources.h",           "Resources00.cpp",
                                "CommandList00.cpp",     "Frame0Part00.cpp",
                                "FrameSetup00.cpp",      "ReadOnlyDatabase.cpp",
                                "ReadOnlyDatabase.h",    "DataScope.cpp",
                                "DataScope.h",           "data.bin",
                                "data.bin.rec",          "cpu-synthetic-project.ngfx-cppcap"}) {
            if(mode == "missing-resource" && std::string_view(file) == "data.bin") {
                continue;
            }
            std::ofstream stream(project / file);
            stream << "// CPU stand-in generated project; not real Nsight source or serialized resource data\n";
            if(state_case || mode == "timing-analysis") {
                const auto source = std::find_if(state_sources.begin(), state_sources.end(),
                                                 [&](const auto& source) { return source.path == file; });
                if(source != state_sources.end()) {
                    stream << source->text;
                    continue;
                }
            }
            if(std::string_view(file) == "CommandList00.cpp")
                stream << ngm::check::cpp::recording(ngm::check::cpp::begin + ngm::check::cpp::draw +
                                                     ngm::check::cpp::end);
            if(std::string_view(file) == "Resources00.cpp")
                stream << ngm::check::cpp::resources;
        }
        {
            std::ofstream cmake(project / "CMakeLists.txt");
            cmake << "set(GeneratedReplayHeaders\n    CommandLists.h\n    ReplayProcedures.h\n    Resources.h\n)\n"
                     "add_library(GeneratedReplay ${ReplayExecutorLibraryType}\n"
                     "    CommandList00.cpp\n    Frame0Part00.cpp\n    FrameReset00.cpp\n    FrameSetup00.cpp\n"
                     "    PerfMarkersReset.cpp\n    PerfMarkersSetup.cpp\n    ReplayProcedures.cpp\n"
                     "    Resources00.cpp\n    WinResourcesReset.cpp\n    WinResourcesSetup.cpp\n";
            if(mode == "missing-partition") {
                cmake << "    CommandList01.cpp\n";
            }
            if(mode == "unsafe-cmake-path") {
                cmake << "    ../outside.cpp\n";
            }
            cmake << "\n${GeneratedReplayHeaders})\n";
        }
        if(mode == "missing-header") {
            std::filesystem::remove(project / "CommandLists.h");
        }
        {
            std::ofstream metadata(project / "metadata.json");
            metadata << R"({"metadata_version":1,"nsight_version":")" << metadata_version
                     << R"(","nsight_version_build_id":)" << (mode == "wrong-producer" ? "42" : build_id)
                     << R"(,"primary_api":"vulkan","primary_gpu":")"
                     << (mode == "timing-analysis" ? "CPU stand-in (not GPU evidence)" : "CPU stand-in")
                     << R"(",)"
                        R"("project_filename":"cpu-synthetic-project","has_unsupported_operation":false)"
                     << (mode == "duplicate-key" ? R"(,"metadata_version":1})" : "}");
        }
        if(mode == "ambiguous") {
            std::filesystem::create_directories(project.parent_path() / "second-project");
            std::filesystem::copy_file(project / "metadata.json",
                                       project.parent_path() / "second-project/metadata.json");
        }
        if(mode == "symlink") {
            std::filesystem::create_symlink(environment("NGM_TARGET_RECORD"), project / "linked-data");
        } else if(mode == "fifo") {
            mkfifo((project / "fifo-data").c_str(), 0600);
        } else if(mode == "too-many") {
            for(int index = 0; index < 4100; ++index) {
                std::ofstream(project / ("extra-" + std::to_string(index))) << "synthetic overflow\n";
            }
        }
        std::ofstream image(project / "screenshot.bmp", std::ios::binary);
        image << (mode == "bad-bmp" ? "XX" : "BM") << std::string(52, '\0');
        return 0;
    }
    if(capture) {
        if(has(arguments, "--no-low-disk-space-check") && environment("NGM_PROFILE_OLD_RELEASE") == "1") {
            return 81;
        }
        if(mode == "low-disk-dialog" && !has(arguments, "--no-low-disk-space-check")) {
            hang();
        }
        if(!has(arguments, "--terminate-after-capture") || !has(arguments, "--no-bundle-replayer") ||
           value(arguments, "--capture-frame").empty() || value(arguments, "--frame-count").empty() ||
           (!has(arguments, "--delimiter-present") && !has(arguments, "--delimiter-vk-frame-boundary-ext") &&
            !has(arguments, "--delimiter-graphics-capture-api"))) {
            return 81;
        }
        const auto target_exit = launch_target(arguments);
        if(target_exit != 0) {
            return target_exit;
        }
        if(mode == "missing") {
            return 0;
        }
        const auto output = std::filesystem::path(value(arguments, "--output-dir")) / value(arguments, "--output-file");
        if(mode == "symlink") {
            std::filesystem::create_symlink(environment("NGM_TARGET_RECORD"), output);
        } else if(mode == "fifo") {
            mkfifo(output.c_str(), 0600);
        } else {
            std::ofstream stream(output);
            if(mode != "empty") {
                stream << "CPU stand-in capture, not an Nsight capture\n";
                stream << "capture_frame=" << value(arguments, "--capture-frame") << '\n'
                       << "frame_count=" << value(arguments, "--frame-count") << '\n';
            }
        }
        return 0;
    }
    if(!is_cli && !capture && !value(arguments, "--loop-count").empty()) {
        if(!has(arguments, "--present-app") || !has(arguments, "--verbose") || arguments.empty() ||
           !std::filesystem::is_regular_file(arguments.back()))
            return 81;
        if(mode == "missing" || mode == "empty")
            return 0;
        if(mode == "metadata-only") {
            std::cout << "{\"metadata_version\":1}\n";
            return 0;
        }
        std::cout << "Initialization Complete:\n"
                     "> Initializing Execution Engine ................ 100%\n"
                     "Replay completed successfully\n";
        return 0;
    }
    if(mode == "missing" || mode == "empty") {
        return 0;
    }
    if(mode == "oversized") {
        std::cout << std::string(2048, 'x');
        return 0;
    }
    // Optional test-owned raw exports exercise the actual server/process
    // boundary. This stand-in never establishes real producer compatibility.
    for(const auto& [flag, kind] : std::vector<std::pair<std::string, std::string>>{
            {"--metadata", "metadata"}, {"--metadata-functions", "functions"}, {"--metadata-objects", "objects"}}) {
        const auto path = std::filesystem::path(argv[0]).parent_path() / "inspection-exports" / (kind + ".raw");
        if(has(arguments, flag) && std::filesystem::is_regular_file(path)) {
            std::ifstream input(path, std::ios::binary);
            std::cout << std::string(std::istreambuf_iterator<char>(input), {});
            return input.bad() ? 84 : 0;
        }
    }
    if(has(arguments, "--metadata-screenshot")) {
        std::ofstream stream(value(arguments, "--metadata-screenshot"));
        stream << "Opaque stand-in screenshot: no real format claim\n";
    } else if(has(arguments, "--metadata-objects")) {
        std::cout
            << (mode == "malformed"
                    ? "{unparseable JSON"
                    : R"([{"uid":7,"api":"Vulkan","object_name":"synthetic.buffer","type_name":"Buffer","access_flags":32}])");
    } else if(has(arguments, "--metadata-functions")) {
        std::cout << R"([{"event_index":10,"function_name":"CaptureBegin","thread_index":0,"sequence_id":0},)"
                     R"({"event_index":20,"function_name":"vkCmdDraw","thread_index":0},)"
                     R"({"event_index":42,"function_name":"vkQueuePresentKHR","thread_index":0,"sequence_id":4}])";
    } else if(has(arguments, "--metadata-logs")) {
        // Empty is a legitimate log export for a capture with no log entries.
    } else if(has(arguments, "--metadata")) {
        std::uint64_t frame = 0, count = 0;
        if(!arguments.empty()) {
            std::ifstream capture_file(arguments.back());
            for(std::string line; std::getline(capture_file, line);) {
                if(line.starts_with("capture_frame="))
                    frame = std::stoull(line.substr(14));
                if(line.starts_with("frame_count="))
                    count = std::stoull(line.substr(12));
            }
        }
        std::cout
            << R"({"metadata_version":1,"nsight_version":")" << metadata_version << R"(","nsight_version_build_id":")"
            << build_id
            << R"(",)"
               R"("primary_api":"Vulkan","process_name":"synthetic-cpu-target",)"
               R"("process_command_line":"synthetic-private-argv","process_environment":["synthetic-private-env"],)"
               R"("_metadata_collection_":{"warnings":["Synthetic stand-in; no GPU or Nsight validation"]})";
        if(frame && count == 1)
            std::cout << ",\"captured_frame\":\"" << frame << '"';
        else if(frame && count > 1)
            std::cout << ",\"captured_frames\":\"" << frame << " - " << frame + count - 1 << '"';
        std::cout << '}';
    } else {
        return 82;
    }
    return 0;
}
