#include "ngm/CaptureService.hpp"
#include "ngm/NsightRelease.hpp"

#include "ngm/File.hpp"
#include "ngm/Hash.hpp"
#include "ngm/Inspection.hpp"
#include "ngm/Nsight.hpp"
#include "ngm/NsightEvidence.hpp"
#include "ngm/Version.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <tuple>
#include <unistd.h>

namespace ngm {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;

void save(const fs::path& path, const Json& value) {
    std::ofstream output(path.string() + ".tmp", std::ios::binary);
    output.exceptions(std::ios::badbit | std::ios::failbit);
    output << value.dump(2) << '\n';
    output.close();
    fs::rename(path.string() + ".tmp", path);
}

Json process_json(const ProcessResult& process) {
    return {{"exit_code", process.exit_code ? Json(*process.exit_code) : Json(nullptr)},
            {"signal", process.signal ? Json(*process.signal) : Json(nullptr)},
            {"timed_out", process.timed_out},
            {"cancelled", process.cancelled},
            {"cleanup_confirmed", process.cleanup_confirmed},
            {"error", process.error}};
}

std::string relative_evidence(const fs::path& path, const fs::path& root) {
    return path.empty() ? std::string() : path.lexically_relative(root).generic_string();
}

Json observation_json(const NsightToolObservation& tool, const fs::path& root) {
    return {{"name", tool.name},
            {"path", tool.path ? Json(tool.path->string()) : Json(nullptr)},
            {"version", tool.version},
            {"build", tool.build},
            {"version_valid", tool.version_valid},
            {"help_valid", tool.help_valid},
            {"discovery_exit_one", tool.accepted_discovery_exit_one},
            {"version_process", process_json(tool.version_process)},
            {"help_process", process_json(tool.help_process)},
            {"version_stdout", relative_evidence(tool.version_stdout, root)},
            {"version_stderr", relative_evidence(tool.version_stderr, root)},
            {"help_stdout", relative_evidence(tool.help_stdout, root)},
            {"help_stderr", relative_evidence(tool.help_stderr, root)},
            {"problem", tool.problem}};
}

Json operation_json(const NsightOperationResult& result, const fs::path& root) {
    return {{"outcome", nsight_outcome_name(result.outcome)},
            {"process", process_json(result.process)},
            {"launched", result.launched},
            {"executable", result.executable.string()},
            {"arguments", result.arguments},
            {"stdout", relative_evidence(result.stdout_path, root)},
            {"stderr", relative_evidence(result.stderr_path, root)},
            {"output", relative_evidence(result.output_file, root)},
            {"output_bytes", result.output_bytes},
            {"message", result.message}};
}

std::map<std::string, std::string> isolated_environment(const CaptureServiceOptions& options,
                                                        const LaunchEnvironment& overlay, const fs::path& root) {
    auto environment = options.environment;
    // Preserve the existing default injection policy. Only an explicit validated
    // job overlay can disable the two qualified unwanted layers.
    environment.erase("VK_LOADER_LAYERS_DISABLE");
    for(const auto& [key, value] : overlay)
        environment[key] = value;
    // Nsight adds its layer directory to this search path. Materialize the XDG
    // defaults first so that injection does not hide system Vulkan drivers when
    // the caller supplied no value. Preserve explicit installation search paths.
    if(environment["XDG_DATA_DIRS"].empty()) {
        environment["XDG_DATA_DIRS"] = "/usr/local/share:/usr/share";
    }
    for(const auto& [name, relative] : std::map<std::string, std::string>{{"HOME", "home"},
                                                                          {"XDG_CONFIG_HOME", "config"},
                                                                          {"XDG_CACHE_HOME", "cache"},
                                                                          {"XDG_DATA_HOME", "data"},
                                                                          {"XDG_STATE_HOME", "state"},
                                                                          {"TMPDIR", "tmp"}}) {
        const auto directory = root / "raw/config" / relative;
        fs::create_directories(directory);
        environment[name] = directory.string();
    }
    return environment;
}

std::chrono::milliseconds remaining(const JobContext& context) {
    return std::max(std::chrono::milliseconds(1),
                    std::chrono::duration_cast<std::chrono::milliseconds>(context.deadline - JobClock::now()));
}

bool stopped(const JobContext& context) {
    return context.stop.stop_requested() || JobClock::now() >= context.deadline;
}

Json manifest_provenance(const Json& report) {
    // Full argv, caller provenance, and operation observations are retained in
    // raw/report.json. Their growth must not exhaust the compact manifest API.
    Json result{{"report_path", "raw/report.json"}};
    for(const auto* key : {"schema_version", "project_version", "evidence_origin", "backend", "job", "capture_settings",
                           "sdk", "readable_capture", "generated_cpp_project", "application_identity_observed",
                           "cleanup_confirmed", "worker_outcome", "profiled", "replayed", "replay_settings", "source",
                           "timing_settings", "timing_collected", "analysis_index"}) {
        if(report.contains(key)) {
            result[key] = report.at(key);
        }
    }
    if(report.contains("application")) {
        const auto& app = report.at("application");
        for(const auto* key : {"executable", "sha256_before_launch", "sha256_after_launch", "identity_scope",
                               "output_option", "output_path", "output_evidence_origin"}) {
            if(app.contains(key)) {
                result["application"][key] = app.at(key);
            }
        }
    }
    if(report.contains("nsight")) {
        for(const auto* tool : {"cli", "capture", "replay"}) {
            const auto& observation = report.at("nsight").at(tool);
            for(const auto* key : {"path", "version", "build"}) {
                result["nsight"][tool][key] = observation.at(key);
            }
        }
    }
    return result;
}

std::string failure_reason(const std::string& message) {
    auto result = Json::parse(Json(message).dump(-1, ' ', false, Json::error_handler_t::replace)).get<std::string>();
    constexpr std::string_view suffix = " [truncated]";
    if(result.size() > 4096) {
        auto end = 4096 - suffix.size();
        while(end && (static_cast<unsigned char>(result[end]) & 0xc0U) == 0x80U) {
            --end;
        }
        result.resize(end);
        result += suffix;
    }
    return result.empty() ? "Capture failed without a diagnostic" : result;
}

void retain_safe_cpp_failure_output(const fs::path& root, Json& report, const std::string& kind = "cpp") {
    // Only called after confirmed process cleanup, only on this attempt's
    // rejected generated output. Preserve regular evidence and never follow
    // links. Invalid entries cannot enter the artifact store's file inventory.
    const auto output = root / "raw" / kind;
    std::error_code error;
    const auto type = fs::symlink_status(output, error).type();
    if(type == fs::file_type::not_found || error == std::errc::no_such_file_or_directory) {
        return;
    }
    if(error) {
        throw std::runtime_error("Cannot inspect rejected " + kind + " output: " + error.message());
    }
    Json removed = Json::array();
    std::size_t removed_entries = 0;
    const auto discard = [&](const fs::path& path, const std::string& reason) {
        if(removed.size() < 32) {
            removed.push_back({{"path", path.lexically_relative(root).generic_string()}, {"reason", reason}});
        }
        removed_entries += fs::remove_all(path); // remove_all unlinks symlinks, never follows them.
    };
    if(type != fs::file_type::directory) {
        discard(output, "generated output root is not a directory");
    } else {
        std::size_t retained_entries = 0;
        for(auto it = fs::recursive_directory_iterator(output); it != fs::recursive_directory_iterator();) {
            const auto path = it->path();
            const auto kind = it->symlink_status().type();
            std::string reason;
            if(kind != fs::file_type::regular && kind != fs::file_type::directory) {
                reason = "non-regular generated output";
            } else if(kind == fs::file_type::regular && fs::hard_link_count(path) != 1) {
                reason = "multiply linked generated output";
            } else if(retained_entries >= 3500 || it.depth() > 8 ||
                      path.lexically_relative(output).native().size() > 384) {
                reason = "generated output exceeds retained entry, depth, or path limits";
            }
            if(!reason.empty()) {
                it.disable_recursion_pending();
                ++it;
                discard(path, reason);
            } else {
                ++retained_entries;
                ++it;
            }
        }
    }
    if(removed_entries != 0) {
        report["rejected_" + kind + "_output"] = {
            {"removed_entries", removed_entries},
            {"examples", std::move(removed)},
            {"policy", "After confirmed cleanup, rejected non-regular/over-limit entries in this attempt were removed. "
                       "Regular output within bounds and original process logs are retained. Symlink targets were not "
                       "followed."}};
    }
}

Json profile_index(const NsightProfileResult& collected, const fs::path& root, const JobContext& context,
                   const Json& requested, const char* origin) {
    const auto reference = [&](const fs::path& path) {
        return Json{{"path", relative_evidence(path, root)},
                    {"sha256", sha256_regular_file(path, context.deadline, context.stop)}};
    };
    Json tables = Json::object();
    for(const auto& [name, path] : collected.tables)
        tables[name] = reference(path);
    const auto& reproduction = collected.reproduction;
    Json index{{"schema_version", 1},
               {"evidence_origin", origin},
               {"job", context.identity},
               {"trace", reference(collected.trace_file)},
               {"reproduction", reference(collected.reproduction_file)},
               {"tables", std::move(tables)},
               {"producer", reproduction.product_version},
               {"gpu", reproduction.gpu},
               {"driver", reproduction.driver},
               {"settings", reproduction.settings},
               {"requested", requested},
               {"scope", "Live target auto-export. Positional values are not independent runs or min/mean/max. "
                         "No arbitrary physical unit scaling, GPU replay or application correctness inferred."}};
    if(std::string_view(origin) == "nsight_replay_gpu_trace") {
        index["replay_capture"] =
            collected.reproduction.replay_capture ? Json(*collected.reproduction.replay_capture) : Json(nullptr);
        index["process_executable"] = collected.reproduction.process_executable
                                          ? Json(*collected.reproduction.process_executable)
                                          : Json(nullptr);
    }
    return index;
}

Json cpp_index(const NsightCppCaptureResult& captured, const fs::path& root, const JobContext& context) {
    Json sources = Json::array();
    Json state_inputs = Json::array();
    const auto retain_identity = [&](const fs::path& path) {
        state_inputs.push_back({{"path", relative_evidence(path, root)},
                                {"bytes", fs::file_size(path)},
                                {"sha256", sha256_regular_file(path, context.deadline, context.stop)}});
    };
    for(const auto& source : captured.source_files) {
        sources.push_back(relative_evidence(captured.project_directory / source, root));
        retain_identity(captured.project_directory / source);
    }
    for(const auto* name : {"metadata.json", "Resources.h", "data.bin", "data.bin.rec"})
        retain_identity(captured.project_directory / name);
    Json index{{"schema_version", 1},
               {"evidence_origin", "nsight_generated_cpp"},
               {"job", context.identity},
               {"project_directory", relative_evidence(captured.project_directory, root)},
               {"metadata_path", relative_evidence(captured.project_directory / "metadata.json", root)},
               {"screenshot_path", relative_evidence(captured.project_directory / "screenshot.bmp", root)},
               {"database_path", relative_evidence(captured.project_directory / "data.bin", root)},
               {"source_files", std::move(sources)},
               {"recorded_state_inputs", {{"schema_version", 1}, {"files", std::move(state_inputs)}}},
               {"nsight_version", captured.metadata.nsight_version},
               {"nsight_version_build_id", captured.metadata.build_id},
               {"primary_api", captured.metadata.primary_api},
               {"primary_gpu", captured.metadata.primary_gpu},
               {"has_unsupported_operation", captured.metadata.has_unsupported_operation},
               {"inspection_scope", "Generated source and referenced data from this capture only. "
                                    "No automatic event-state reconstruction or database extraction. "
                                    "Setup resources are not arbitrary after-draw snapshots."},
               {"validation_scope", captured.operation.message}};
    return index;
}

struct Attempt {
    ArtifactStore* artifacts = nullptr;
    ArtifactWriter writer;
    ArtifactLease source_lease;
    Json provenance;
    bool started = false;

    ~Attempt() {
        if(!started && artifacts && !writer.id().empty()) {
            // Queued cancellation/deadline and rejected submission never own
            // a process. Retain a normal failed attempt, not a cleanup quarantine.
            try {
                provenance["worker_outcome"] = "not_started";
                provenance["cleanup_confirmed"] = true;
                save(writer.raw_directory() / "report.json", provenance);
                artifacts->update_provenance(writer, manifest_provenance(provenance));
                artifacts->publish_failure(
                    writer, "GPU job did not start: cancelled, expired, rejected, or shut down while queued");
            } catch(...) {
                // Storage failure leaves the writer's conservative recovery path.
            }
        }
    }
};

JobCompletion finish_attempt(ArtifactStore& artifacts, const std::shared_ptr<Attempt>& attempt,
                             const JobContext& context, JobCompletion completion) {
    auto& report = attempt->provenance;
    const auto root = attempt->writer.directory();
    if(stopped(context)) {
        completion.outcome = JobClock::now() >= context.deadline ? JobOutcome::timed_out : JobOutcome::cancelled;
        if(completion.error.empty()) {
            completion.error = "GPU job stopped during its deadline/cancellation boundary";
        }
    }
    report["cleanup_confirmed"] = completion.cleanup_confirmed;
    report["worker_outcome"] = completion.outcome == JobOutcome::succeeded ? "succeeded" : "failed";
    report["error"] = completion.error;
    // These are worker observations. The coordinator alone decides the final
    // job outcome when cancellation/deadline and completion race.
    try {
        save(root / "raw/report.json", report);
        artifacts.update_provenance(attempt->writer, manifest_provenance(report));
        if(!completion.cleanup_confirmed) {
            artifacts.quarantine(attempt->writer, failure_reason(completion.error));
        } else if(completion.outcome == JobOutcome::succeeded) {
            artifacts.publish_success(attempt->writer);
        } else {
            artifacts.publish_failure(attempt->writer, failure_reason(completion.error));
        }
    } catch(const std::exception& error) {
        completion.outcome = JobOutcome::failed;
        completion.error += std::string("; evidence publication: ") + error.what();
        // A quota failure before publication owns no live process and must not
        // become a permanent cleanup quarantine. A post-rename durability error
        // may already have published the bundle: preserve its immutable files.
        if(completion.cleanup_confirmed) {
            try {
                const auto current = artifacts.inspect(attempt->writer.id()).summary;
                if(current.status == "staging" || current.quarantined) {
                    report["worker_outcome"] = "failed";
                    report["error"] = completion.error;
                    try {
                        save(attempt->writer.raw_directory() / "report.json", report);
                    } catch(const std::exception& saving) {
                        // A long/failed output path may prevent saving the raw
                        // report while descriptor-relative store metadata still
                        // works. Retain any available files as a normal failure.
                        completion.error += std::string("; saving failure report: ") + saving.what();
                    }
                    artifacts.update_provenance(attempt->writer, manifest_provenance(report));
                    artifacts.publish_failure(attempt->writer, failure_reason(completion.error));
                }
            } catch(const std::exception& failure) {
                completion.error += std::string("; retaining failed evidence: ") + failure.what();
            }
        }
    }
    return completion;
}

JobCompletion execute_capture(const CaptureServiceOptions& options, ArtifactStore& artifacts,
                              const std::shared_ptr<Attempt>& attempt, const CaptureRequest& request,
                              const JobContext& context) {
    attempt->started = true;
    JobCompletion completion;
    completion.identity = context.identity;
    completion.cleanup_confirmed = true;
    completion.artifact_ids = {attempt->writer.id()};
    auto& report = attempt->provenance;
    report["job"] = context.identity;
    const auto root = attempt->writer.directory();
    bool readable_capture = false;
    bool generated_cpp_project = false;
    bool profiled = false;
    bool inspected_application = false;
    try {
        if(validate_launch_environment(request.launch_environment, options.environment, context.deadline,
                                       context.stop) != report.at("launch_environment").at("selection"))
            throw std::runtime_error("Launch environment selection changed after job submission; submit a new job");
        const auto environment = isolated_environment(options, request.launch_environment, root);
        report["environment"] = environment;
        report["application"]["sha256_before_launch"] =
            sha256_regular_file(request.executable, context.deadline, context.stop);
        report["application"]["identity_scope"] = "path contents before and after launch; running image unverified";
        inspected_application = true;
        fs::create_directories(root / "raw/logs/discovery");
        fs::create_directories(root / "raw/exports");
        save(root / "raw/report.json", report);
        NsightInspectionOptions inspection;
        inspection.installation_root = options.nsight_root;
        inspection.context = {root / "raw/logs/discovery", environment, remaining(context)};
        completion.cleanup_confirmed = false;
        const auto installation = inspect_nsight(inspection, context.stop);
        completion.cleanup_confirmed = installation.cleanup_confirmed;
        report["nsight"] = {{"interface_ready", installation.interface_ready},
                            {"problem", installation.problem},
                            {"cli", observation_json(installation.cli, root)},
                            {"capture", observation_json(installation.capture, root)},
                            {"replay", observation_json(installation.replay, root)}};
        if(!completion.cleanup_confirmed) {
            throw std::runtime_error("Nsight discovery left owned-process cleanup unconfirmed");
        }
        if(!installation.interface_ready) {
            throw std::runtime_error("Nsight interface unavailable: " + installation.problem);
        }
        if(stopped(context)) {
            throw std::runtime_error("Capture stopped before application launch");
        }
        fs::create_directories(root / "raw/logs/capture");
        if(request.format == CaptureFormat::Profile) {
            NsightProfileOptions profile;
            profile.context = {root / "raw/logs/capture", environment, remaining(context)};
            profile.executable = request.executable;
            profile.arguments = request.arguments;
            profile.working_directory = request.working_directory;
            profile.output_directory = root / "raw/profile";
            profile.settings = request.profile;
            completion.cleanup_confirmed = false;
            const auto collected = run_nsight_profile(installation, profile, context.stop);
            completion.cleanup_confirmed =
                !collected.operation.launched || collected.operation.process.cleanup_confirmed;
            report["profile"] = operation_json(collected.operation, root);
            if(collected.operation.outcome != NsightOutcome::Success) {
                if(completion.cleanup_confirmed)
                    retain_safe_cpp_failure_output(root, report, "profile");
                throw std::runtime_error("Profiling failed: " + collected.operation.message);
            }
            const auto index =
                profile_index(collected, root, context, report.at("capture_settings"), "nsight_gpu_trace");
            save(root / "derived/profile.json", index);
            report["profile_index"] = "derived/profile.json";
            profiled = true;
        } else if(request.format == CaptureFormat::Cpp) {
            NsightCppCaptureOptions capture;
            capture.context = {root / "raw/logs/capture", environment, remaining(context)};
            capture.executable = request.executable;
            capture.arguments = request.arguments;
            capture.working_directory = request.working_directory;
            capture.output_directory = root / "raw/cpp";
            capture.wait_frames = request.cpp_wait_frames;
            completion.cleanup_confirmed = false;
            const auto captured = run_nsight_cpp_capture(installation, capture, context.stop);
            completion.cleanup_confirmed = !captured.operation.launched || captured.operation.process.cleanup_confirmed;
            report["capture"] = operation_json(captured.operation, root);
            if(captured.operation.outcome != NsightOutcome::Success) {
                if(completion.cleanup_confirmed) {
                    retain_safe_cpp_failure_output(root, report);
                }
                throw std::runtime_error("C++ capture failed: " + captured.operation.message);
            }
            const auto index = cpp_index(captured, root, context);
            save(root / "derived/cpp-project.json", index);
            report["cpp_project_index"] = "derived/cpp-project.json";
            generated_cpp_project = true;
        } else {
            NsightCaptureOptions capture;
            capture.context = {root / "raw/logs/capture", environment, remaining(context)};
            capture.executable = request.executable;
            capture.arguments = request.arguments;
            capture.working_directory = request.working_directory;
            capture.capture_file = root / "raw/capture.ngfx-capture";
            capture.capture_frame = request.capture_frame;
            capture.frame_count = request.frame_count;
            switch(request.delimiter) {
                case CaptureDelimiter::Present:
                    capture.delimiter = NsightDelimiter::Present;
                    break;
                case CaptureDelimiter::GraphicsCaptureApi:
                    capture.delimiter = NsightDelimiter::GraphicsCaptureApi;
                    break;
                case CaptureDelimiter::VulkanFrameBoundary:
                    capture.delimiter = NsightDelimiter::VulkanFrameBoundary;
                    break;
            }
            completion.cleanup_confirmed = false;
            const auto captured = run_nsight_capture(installation, capture, context.stop);
            completion.cleanup_confirmed = !captured.launched || captured.process.cleanup_confirmed;
            report["capture"] = operation_json(captured, root);
            if(captured.outcome != NsightOutcome::Success) {
                throw std::runtime_error("Capture failed: " + captured.message);
            }
            report["capture"]["sha256"] = sha256_regular_file(capture.capture_file, context.deadline, context.stop);
            report["exports"] = Json::array();
            for(const auto kind : {NsightExportKind::Metadata, NsightExportKind::Functions, NsightExportKind::Objects,
                                   NsightExportKind::Logs, NsightExportKind::Screenshot}) {
                if(stopped(context)) {
                    throw std::runtime_error("Capture stopped before exports completed");
                }
                const std::string name(nsight_export_name(kind));
                fs::create_directories(root / "raw/logs" / name);
                NsightExportOptions export_options;
                export_options.context = {root / "raw/logs" / name, environment, remaining(context)};
                export_options.capture_file = capture.capture_file;
                export_options.capture_tool_version = installation.capture.version;
                export_options.capture_tool_build = installation.capture.build;
                export_options.kind = kind;
                export_options.output_file =
                    root / "raw/exports" / (name + (kind == NsightExportKind::Screenshot ? ".png" : ".raw"));
                completion.cleanup_confirmed = false;
                const auto exported = export_nsight_capture(installation, export_options, context.stop);
                completion.cleanup_confirmed = !exported.launched || exported.process.cleanup_confirmed;
                auto evidence = operation_json(exported, root);
                evidence["kind"] = name;
                evidence["evidence_origin"] = "nsight_export";
                report["exports"].push_back(std::move(evidence));
                if(!completion.cleanup_confirmed) {
                    throw std::runtime_error("Export left owned-process cleanup unconfirmed");
                }
                if(kind == NsightExportKind::Metadata) {
                    if(exported.outcome != NsightOutcome::Success) {
                        throw std::runtime_error("Saved capture could not be read by matching replay tools: " +
                                                 exported.message);
                    }
                    readable_capture = true;
                }
                // Optional exports retain their individual outcomes. A readable
                // capture does not assert that every inspection category exists.
            }
        }
        report["application"]["sha256_after_launch"] =
            sha256_regular_file(request.executable, context.deadline, context.stop);
        if(report["application"]["sha256_before_launch"] != report["application"]["sha256_after_launch"]) {
            throw std::runtime_error("Application executable changed during capture; rebuild and submit a fresh job");
        }
        completion.outcome = JobOutcome::succeeded;
    } catch(const std::exception& error) {
        completion.error = error.what();
        completion.outcome = JobOutcome::failed;
    }
    report["readable_capture"] = readable_capture;
    report["generated_cpp_project"] = generated_cpp_project;
    report["profiled"] = profiled;
    report["application_identity_observed"] = inspected_application;
    return finish_attempt(artifacts, attempt, context, std::move(completion));
}

std::string text_hash(const std::string& value) {
    return sha256(std::as_bytes(std::span(value.data(), value.size())));
}

Json replay_metadata_identity(const std::string& raw, const Json& producer) {
    const auto metadata = parse_nsight_metadata(raw);
    const auto* release = nsight_release(producer.at("version").get_ref<const std::string&>(),
                                         producer.at("build").get_ref<const std::string&>());
    if(!release || !release->replay || metadata.nsight_version != release->metadata_version ||
       metadata.nsight_version_build_id != release->build || metadata.primary_api != "Vulkan" ||
       metadata.has_unsupported_operation == true)
        throw std::invalid_argument("GPU replay requires matching qualified Vulkan capture metadata");
    Json identity{{"metadata_version", metadata.metadata_version}};
    const auto retain = [&](const char* name, const std::optional<std::string>& value) {
        identity[name] = value ? Json(*value) : Json(nullptr);
    };
    retain("uuid", metadata.uuid);
    retain("nsight_version", metadata.nsight_version);
    retain("nsight_version_build_id", metadata.nsight_version_build_id);
    retain("primary_api", metadata.primary_api);
    retain("primary_gpu", metadata.primary_gpu);
    retain("driver_version", metadata.driver_version);
    retain("process_name", metadata.process_name);
    retain("request_time", metadata.request_time);
    retain("captured_frame", metadata.captured_frame);
    retain("captured_frames", metadata.captured_frames);
    retain("resolution", metadata.resolution);
    return identity;
}

JobCompletion execute_replay(const CaptureServiceOptions& options, ArtifactStore& artifacts,
                             const std::shared_ptr<Attempt>& attempt, const ReplayRequest& request,
                             const std::optional<ReplayTimingRequest>& timing, const JobContext& context) {
    attempt->started = true;
    JobCompletion completion;
    completion.identity = context.identity;
    completion.cleanup_confirmed = true;
    completion.artifact_ids = {attempt->writer.id()};
    auto& report = attempt->provenance;
    report["job"] = context.identity;
    report["replayed"] = false;
    const auto root = attempt->writer.directory();
    try {
        if(stopped(context))
            throw std::runtime_error("Replay stopped before source snapshot");
        if(validate_launch_environment(request.launch_environment, options.environment, context.deadline,
                                       context.stop) != report.at("launch_environment").at("selection"))
            throw std::runtime_error("Launch environment selection changed after job submission; submit a new job");
        const auto environment = isolated_environment(options, request.launch_environment, root);
        report["environment"] = environment;
        // Snapshot only fixed, inventoried paths; the source stays leased from
        // submission through retirement of this worker, including queued jobs.
        for(const auto& [source, destination, limit, hash_field] :
            std::array<std::tuple<const char*, const char*, std::size_t, const char*>, 3>{
                {{"raw/report.json", "raw/input/report.json", NsightEvidenceLimits::maximum_bytes, "report_sha256"},
                 {"raw/exports/metadata.raw", "raw/input/metadata.raw", NsightEvidenceLimits::maximum_bytes,
                  "metadata_sha256"},
                 {"raw/capture.ngfx-capture", "raw/input/capture.ngfx-capture", 1024U * 1024U * 1024U,
                  "original_capture_sha256"}}}) {
            artifacts.snapshot_file(request.capture_id, source, attempt->writer, destination, limit, context.deadline,
                                    context.stop);
            const auto hash = sha256_regular_file(root / destination, context.deadline, context.stop);
            const auto& expected = report.at("source").at(hash_field);
            if(!expected.is_null() && expected != hash)
                throw std::runtime_error(std::string("Replay source changed since its retained identity: ") + source);
            if(std::string_view(hash_field) == "original_capture_sha256")
                report["source"]["observed_capture_sha256"] = hash;
        }
        const auto input = root / "raw/input/capture.ngfx-capture";
        const auto& producer = report.at("source").at("capture_tool");
        const auto expected_metadata = replay_metadata_identity(
            read_regular_file(root / "raw/input/metadata.raw", NsightEvidenceLimits::maximum_bytes), producer);
        fs::create_directories(root / "raw/logs/discovery");
        save(root / "raw/report.json", report);
        NsightInspectionOptions inspection;
        inspection.installation_root = options.nsight_root;
        inspection.context = {root / "raw/logs/discovery", environment, remaining(context)};
        completion.cleanup_confirmed = false;
        const auto installation = inspect_nsight(inspection, context.stop);
        completion.cleanup_confirmed = installation.cleanup_confirmed;
        report["nsight"] = {{"interface_ready", installation.interface_ready},
                            {"problem", installation.problem},
                            {"cli", observation_json(installation.cli, root)},
                            {"capture", observation_json(installation.capture, root)},
                            {"replay", observation_json(installation.replay, root)}};
        if(!completion.cleanup_confirmed || !installation.interface_ready)
            throw std::runtime_error("Replay discovery unavailable or cleanup unconfirmed: " + installation.problem);
        fs::create_directories(root / "raw/logs/metadata");
        fs::create_directories(root / "raw/exports");
        NsightExportOptions export_options;
        export_options.context = {root / "raw/logs/metadata", environment, remaining(context)};
        export_options.capture_file = input;
        export_options.capture_tool_version = producer.at("version");
        export_options.capture_tool_build = producer.at("build");
        export_options.kind = NsightExportKind::Metadata;
        export_options.output_file = root / "raw/exports/metadata.raw";
        completion.cleanup_confirmed = false;
        const auto exported = export_nsight_capture(installation, export_options, context.stop);
        completion.cleanup_confirmed = !exported.launched || exported.process.cleanup_confirmed;
        report["metadata_validation"] = operation_json(exported, root);
        if(exported.outcome != NsightOutcome::Success || !completion.cleanup_confirmed)
            throw std::runtime_error("Replay input metadata validation failed: " + exported.message);
        if(expected_metadata !=
           replay_metadata_identity(read_regular_file(export_options.output_file, NsightEvidenceLimits::maximum_bytes),
                                    producer))
            throw std::runtime_error("Fresh replay input metadata differs from the retained capture identity");
        if(stopped(context))
            throw std::runtime_error("Replay stopped before GPU launch");
        if(timing) {
            const auto target = nsight_replay_target(installation);
            const auto target_hash = sha256_regular_file(target, context.deadline, context.stop);
            report["replay_target"] = {
                {"path", target.string()},
                {"sha256_before", target_hash},
                {"identity_scope", "Path contents around both launches; running image identity unverified"}};
            fs::create_directories(root / "raw/logs/cpp");
            NsightCppCaptureOptions cpp;
            cpp.context = {root / "raw/logs/cpp", environment, remaining(context)};
            cpp.executable = target;
            cpp.arguments = {"--loop-count=20", "--present-app", "--verbose", input.string()};
            cpp.working_directory = input.parent_path();
            cpp.output_directory = root / "raw/cpp";
            const auto count = report.at("timing_settings").at("source_interval_count").get<std::uint64_t>();
            cpp.wait_frames = std::max(std::uint64_t{2}, count) + timing->interval_index;
            report["timing_settings"]["cpp_wait_frames"] = cpp.wait_frames;
            completion.cleanup_confirmed = false;
            const auto captured = run_nsight_cpp_capture(installation, cpp, context.stop);
            completion.cleanup_confirmed = !captured.operation.launched || captured.operation.process.cleanup_confirmed;
            report["cpp_capture"] = operation_json(captured.operation, root);
            if(captured.operation.outcome != NsightOutcome::Success || !completion.cleanup_confirmed) {
                if(completion.cleanup_confirmed)
                    retain_safe_cpp_failure_output(root, report);
                throw std::runtime_error("Timing C++ capture failed: " + captured.operation.message);
            }
            save(root / "derived/cpp-project.json", cpp_index(captured, root, context));
            report["generated_cpp_project"] = true;
            if(sha256_regular_file(input, context.deadline, context.stop) !=
                   report.at("source").at("observed_capture_sha256").get<std::string>() ||
               sha256_regular_file(target, context.deadline, context.stop) != target_hash)
                throw std::runtime_error("Timing input snapshot or replayer changed after C++ capture");
            if(stopped(context))
                throw std::runtime_error("Timing analysis stopped before profile collection");
            fs::create_directories(root / "raw/logs/profile");
            NsightReplayProfileOptions profile;
            profile.context = {root / "raw/logs/profile", environment, remaining(context)};
            profile.capture_file = input;
            profile.capture_tool_version = producer.at("version");
            profile.capture_tool_build = producer.at("build");
            profile.output_directory = root / "raw/profile";
            profile.interval_index = timing->interval_index;
            profile.architecture = timing->architecture;
            profile.duration_ms = timing->duration_ms;
            completion.cleanup_confirmed = false;
            const auto collected = run_nsight_replay_profile(installation, profile, context.stop);
            completion.cleanup_confirmed =
                !collected.operation.launched || collected.operation.process.cleanup_confirmed;
            report["profile"] = operation_json(collected.operation, root);
            if(collected.operation.outcome != NsightOutcome::Success || !completion.cleanup_confirmed) {
                if(completion.cleanup_confirmed)
                    retain_safe_cpp_failure_output(root, report, "profile");
                throw std::runtime_error("Timing replay profile failed: " + collected.operation.message);
            }
            report["replay_target"]["sha256_after"] = sha256_regular_file(target, context.deadline, context.stop);
            if(report.at("replay_target").at("sha256_after") != target_hash)
                throw std::runtime_error("Timing replayer changed during profiling");
            auto profile_data =
                profile_index(collected, root, context, report.at("timing_settings"), "nsight_replay_gpu_trace");
            profile_data["scope"] =
                "GPU Trace of this exact saved input. Reported times include replay/instrumentation; original live "
                "performance and draw association require separate evidence.";
            save(root / "derived/replay-profile.json", profile_data);
            const auto reference = [&](const fs::path& path) {
                return Json{{"path", relative_evidence(path, root)},
                            {"sha256", sha256_regular_file(path, context.deadline, context.stop)}};
            };
            Json index{{"schema_version", 1},
                       {"evidence_origin", "nsight_replay_timing"},
                       {"job", context.identity},
                       {"source", report.at("source")},
                       {"requested", report.at("timing_settings")},
                       {"replay_target", report.at("replay_target")},
                       {"cpp_index", reference(root / "derived/cpp-project.json")},
                       {"profile_index", reference(root / "derived/replay-profile.json")},
                       {"scope", "Same-input collection, not by itself a proved source-call/time association."}};
            save(root / "derived/timing-analysis.json", index);
            report["analysis_index"] = "derived/timing-analysis.json";
            report["profiled"] = true;
            report["timing_collected"] = true;
        } else {
            fs::create_directories(root / "raw/logs/replay");
            NsightReplayOptions replay;
            replay.context = {root / "raw/logs/replay", environment, remaining(context)};
            replay.capture_file = input;
            replay.capture_tool_version = producer.at("version");
            replay.capture_tool_build = producer.at("build");
            replay.loop_count = request.loop_count;
            completion.cleanup_confirmed = false;
            const auto replayed = run_nsight_replay(installation, replay, context.stop);
            completion.cleanup_confirmed = !replayed.launched || replayed.process.cleanup_confirmed;
            report["replay"] = operation_json(replayed, root);
            if(replayed.outcome != NsightOutcome::Success || !completion.cleanup_confirmed)
                throw std::runtime_error("GPU replay failed: " + replayed.message);
            report["replayed"] = true;
        }
        if(sha256_regular_file(input, context.deadline, context.stop) !=
           report.at("source").at("observed_capture_sha256").get<std::string>())
            throw std::runtime_error("Replay input snapshot changed during execution");
        completion.outcome = JobOutcome::succeeded;
    } catch(const std::exception& error) {
        completion.error = error.what();
        completion.outcome = JobOutcome::failed;
    }
    return finish_attempt(artifacts, attempt, context, std::move(completion));
}
std::pair<std::shared_ptr<Attempt>, JobClock::time_point>
make_replay_attempt(const CaptureServiceOptions& options, ArtifactStore& artifacts, const ReplayRequest& request,
                    const std::optional<ReplayTimingRequest>& timing) {
    if(request.timeout.count() < 1 || request.timeout > std::chrono::minutes(10) || request.loop_count < 1 ||
       request.loop_count > 600)
        throw std::invalid_argument("Replay requires timeout 1..600000 ms and loop_count 1..600");
    const auto deadline = JobClock::now() + request.timeout;
    const auto selection = validate_launch_environment(request.launch_environment, options.environment, deadline);
    auto source_lease = artifacts.lease(request.capture_id);
    // Reuse retained-capture validation, including complete status, native origin,
    // manifest/report/job agreement, matching producer and metadata export schema.
    const auto metadata = InspectionService(artifacts).metadata(request.capture_id);
    const auto raw_report = artifacts.read(request.capture_id, "raw/report.json", NsightEvidenceLimits::maximum_bytes);
    const auto source_report = Json::parse(raw_report);
    const auto raw_metadata =
        artifacts.read(request.capture_id, "raw/exports/metadata.raw", NsightEvidenceLimits::maximum_bytes);
    (void)replay_metadata_identity(raw_metadata, metadata.at("producer").at("capture_tool"));
    const auto original_hash = source_report.at("capture").value("sha256", Json(nullptr));
    if(!original_hash.is_null() &&
       (!original_hash.is_string() || original_hash.get_ref<const std::string&>().size() != 64))
        throw std::invalid_argument("Retained capture SHA-256 is invalid");
    auto attempt = std::make_shared<Attempt>();
    attempt->artifacts = &artifacts;
    attempt->source_lease = std::move(source_lease);
    attempt->provenance = {
        {"schema_version", 1},
        {"project_version", project_version()},
        {"evidence_origin", "nsight_gpu_replay"},
        {"backend", "documented_nsight_cli"},
        {"replay_settings", {{"loop_count", request.loop_count}, {"timeout_ms", request.timeout.count()}}},
        {"source",
         {{"capture_id", request.capture_id},
          {"job", source_report.at("job")},
          {"capture_tool", metadata.at("producer").at("capture_tool")},
          {"report_sha256", text_hash(raw_report)},
          {"metadata_sha256", text_hash(raw_metadata)},
          {"original_capture_sha256", original_hash},
          {"observed_capture_sha256", nullptr},
          {"identity_scope", original_hash.is_null()
                                 ? "Legacy source has no capture-time payload hash. Retained header/report and an "
                                   "observed snapshot hash are checked; original-byte authenticity is unverified."
                                 : "Snapshot must match the retained capture-time payload hash and fresh metadata. "
                                   "Recorded provenance is not producer authentication."}}},
        {"launch_environment", {{"requested", request.launch_environment}, {"selection", selection}}},
        {"scope", "Fresh matching Nsight GPU replay of a retained input. Original application is not launched. "
                  "Tool completion does not prove pixels, GPU event state, frame correspondence or timing accuracy."}};
    std::vector<std::string> required{"raw/input/capture.ngfx-capture", "raw/input/metadata.raw",
                                      "raw/input/report.json", "raw/exports/metadata.raw", "raw/report.json"};
    if(timing) {
        ProfileSettings controls;
        controls.architecture = timing->architecture;
        controls.duration_ms = timing->duration_ms;
        validate_profile_settings(controls);
        const auto& settings = source_report.at("capture_settings");
        if(settings != artifacts.inspect(request.capture_id).provenance.at("capture_settings") ||
           settings.value("delimiter", Json()) != "present" || !settings.at("frame_count").is_number_integer() ||
           settings.at("frame_count") < 1 || settings.at("frame_count") > 600 ||
           !settings.at("capture_frame").is_number_integer() || settings.at("capture_frame") < 2)
            throw std::invalid_argument("Timing analysis requires verified present-delimited source interval settings");
        const auto count = settings.at("frame_count").get<std::uint64_t>();
        if(count != 1 && count != 3)
            throw std::invalid_argument("Timing interval selection is qualified only for source counts 1 and 3; "
                                        "retain a matching capture with one of these counts");
        const auto first = settings.at("capture_frame").get<std::uint64_t>();
        if(timing->interval_index >= count || first > UINT64_MAX - (count - 1))
            throw std::invalid_argument("Timing interval is outside the retained source bounds");
        const auto header = parse_nsight_metadata(raw_metadata);
        if((count == 1 && (header.captured_frame != std::to_string(first) || header.captured_frames)) ||
           (count > 1 && (header.captured_frame ||
                          header.captured_frames != std::to_string(first) + " - " + std::to_string(first + count - 1))))
            throw std::invalid_argument("Timing source header does not match the qualified retained interval shape");
        attempt->provenance["evidence_origin"] = "nsight_replay_timing";
        attempt->provenance.erase("replay_settings");
        attempt->provenance["timing_settings"] = {
            {"interval_index", timing->interval_index},
            {"source_interval_count", count},
            {"architecture", timing->architecture},
            {"duration_ms", timing->duration_ms},
            {"timeout_ms", request.timeout.count()},
            {"cpp_loop_count", 20},
            {"profile_loop_count", NsightReplayProfileOptions::loop_count},
            {"time_every_action", true},
            {"hes_enabled", false},
            {"gpu_clocks", "unaltered"},
            {"metric_set", "Throughput Metrics"},
            {"trigger", timing->interval_index == 0 ? "replay_pass_start" : "replay_frame_ordinal"}};
        attempt->provenance["timing_collected"] = false;
        attempt->provenance["scope"] =
            "Fresh same-input replay profile and generated C++ collection. Original application not launched; "
            "call/timing association requires qualified retained analysis.";
        required.insert(required.end(),
                        {"derived/timing-analysis.json", "derived/cpp-project.json", "derived/replay-profile.json"});
    } else {
        required.push_back("raw/logs/replay/replay.stdout.txt");
    }
    artifacts.prune();
    attempt->writer = artifacts.begin(manifest_provenance(attempt->provenance), std::move(required), request.pin);
    return {attempt, deadline};
}
} // namespace

std::string_view capture_delimiter_name(CaptureDelimiter delimiter) {
    switch(delimiter) {
        case CaptureDelimiter::Present:
            return "present";
        case CaptureDelimiter::GraphicsCaptureApi:
            return "graphics_capture_api";
        case CaptureDelimiter::VulkanFrameBoundary:
            return "vk_frame_boundary";
    }
    throw std::invalid_argument("Capture delimiter must be present, graphics_capture_api or vk_frame_boundary");
}

CaptureDelimiter parse_capture_delimiter(std::string_view name) {
    if(name == "present") {
        return CaptureDelimiter::Present;
    }
    if(name == "graphics_capture_api") {
        return CaptureDelimiter::GraphicsCaptureApi;
    }
    if(name == "vk_frame_boundary") {
        return CaptureDelimiter::VulkanFrameBoundary;
    }
    throw std::invalid_argument("Capture delimiter must be present, graphics_capture_api or vk_frame_boundary");
}

CaptureService::CaptureService(CaptureServiceOptions options) :
    options_(std::move(options)), artifacts_(options_.artifacts) {}

CaptureService::~CaptureService() {
    jobs_.shutdown(std::chrono::seconds(5));
}

CaptureSubmission CaptureService::capture(CaptureRequest request) {
    const auto delimiter = capture_delimiter_name(request.delimiter);
    if((request.format != CaptureFormat::Graphics && request.format != CaptureFormat::Cpp &&
        request.format != CaptureFormat::Profile) ||
       (request.format != CaptureFormat::Profile && request.profile != ProfileSettings{}) ||
       (request.format != CaptureFormat::Graphics && request.frame_count != 1) ||
       (request.format == CaptureFormat::Profile && (request.delimiter != CaptureDelimiter::Present ||
                                                     request.capture_frame != 2 || request.cpp_wait_frames != 2)) ||
       (request.format == CaptureFormat::Cpp &&
        (request.delimiter != CaptureDelimiter::Present || request.capture_frame != 2 || request.cpp_wait_frames < 2 ||
         request.cpp_wait_frames > 1000000)) ||
       (request.format == CaptureFormat::Graphics && request.cpp_wait_frames != 2)) {
        throw std::invalid_argument(
            "C++ capture requires wait_frames 2..1000000 and no graphics delimiter/frame options");
    }
    if(request.timeout.count() < 1 || request.timeout > std::chrono::minutes(10) || request.capture_frame < 2 ||
       request.frame_count < 1 || request.frame_count > 600 || request.arguments.size() > 256 ||
       !request.application_provenance.is_object() || request.application_provenance.dump().size() > 65536) {
        throw std::invalid_argument("Capture requires timeout 1..600000 ms, frame >= 2, frame_count 1..600, at most "
                                    "256 arguments, and bounded provenance");
    }
    if(!request.executable.is_absolute() || !request.working_directory.is_absolute()) {
        throw std::invalid_argument("Application executable and working_directory must be absolute paths");
    }
    if(request.executable.string().find('\0') != std::string::npos ||
       request.working_directory.string().find('\0') != std::string::npos ||
       request.application_output_option.size() > 64 ||
       request.application_output_option.find('\0') != std::string::npos) {
        throw std::invalid_argument(
            "Capture paths/options must not contain NUL bytes; output option is limited to 64 bytes");
    }
    for(const auto& argument : request.arguments) {
        if(argument.size() > 4096 || argument.find('\0') != std::string::npos) {
            throw std::invalid_argument("Each application argument must be at most 4096 bytes without NUL bytes");
        }
    }
    request.executable = fs::canonical(request.executable);
    request.working_directory = fs::canonical(request.working_directory);
    if(!fs::is_regular_file(request.executable) || access(request.executable.c_str(), X_OK) != 0 ||
       !fs::is_directory(request.working_directory)) {
        throw std::invalid_argument("Application requires a regular executable file and existing working directory");
    }
    if(request.format == CaptureFormat::Profile)
        validate_profile_settings(request.profile);
    const auto launch_selection = validate_launch_environment(request.launch_environment, options_.environment);
    artifacts_.prune();
    Json provenance{{"schema_version", 1},
                    {"project_version", project_version()},
                    {"evidence_origin", request.format == CaptureFormat::Profile ? "nsight_gpu_trace"
                                        : request.format == CaptureFormat::Cpp   ? "nsight_cpp_capture"
                                                                                 : "nsight_capture"},
                    {"backend", "documented_nsight_cli"},
                    {"application",
                     {{"executable", request.executable.string()},
                      {"arguments", request.arguments},
                      {"working_directory", request.working_directory.string()}}},
                    {"caller_provided_application_provenance", request.application_provenance},
                    {"launch_environment",
                     {{"requested", request.launch_environment},
                      {"selection", launch_selection},
                      {"scope", "Validated launch selections; loaded library identity and "
                                "backend compatibility remain unverified"}}},
                    {"environment", nullptr},
                    {"capture_settings",
                     {{"capture_frame", request.capture_frame},
                      {"frame_count", request.frame_count},
                      {"delimiter", delimiter},
                      {"timeout_ms", request.timeout.count()}}},
                    {"sdk",
                     {{"status", request.delimiter == CaptureDelimiter::GraphicsCaptureApi
                                     ? "application_control_requested"
                                     : "application_control_not_requested"}}}};
    if(request.format == CaptureFormat::Cpp) {
        provenance["capture_settings"] = {
            {"format", "cpp"}, {"wait_frames", request.cpp_wait_frames}, {"timeout_ms", request.timeout.count()}};
        provenance["sdk"]["status"] = "not_applicable";
    }
    if(request.format == CaptureFormat::Profile) {
        provenance["capture_settings"] = {
            {"format", "profile"},
            {"delimiter", request.profile.delimiter},
            {"start_after", request.profile.start_after},
            {"limit", request.profile.limit},
            {"duration_ms", request.profile.duration_ms},
            {"architecture", request.profile.architecture},
            {"metric_set", request.profile.metric_set},
            {"time_every_action",
             request.profile.time_every_action.has_value() ? Json(*request.profile.time_every_action) : Json(nullptr)},
            {"hes_enabled",
             request.profile.hes_enabled.has_value() ? Json(*request.profile.hes_enabled) : Json(nullptr)},
            {"gpu_clocks", "unaltered"},
            {"multi_pass", false},
            {"timeout_ms", request.timeout.count()}};
        provenance["sdk"]["status"] = "not_applicable";
    }
    auto attempt = std::make_shared<Attempt>();
    attempt->artifacts = &artifacts_;
    attempt->provenance = provenance;
    const std::vector<std::string> required_outputs =
        request.format == CaptureFormat::Profile ? std::vector<std::string>{"derived/profile.json", "raw/report.json"}
        : request.format == CaptureFormat::Cpp
            ? std::vector<std::string>{"derived/cpp-project.json", "raw/report.json"}
            : std::vector<std::string>{"raw/capture.ngfx-capture", "raw/exports/metadata.raw", "raw/report.json"};
    attempt->writer = artifacts_.begin(manifest_provenance(provenance), required_outputs, request.pin);
    const auto artifact_id = attempt->writer.id();
    if(!request.application_output_option.empty()) {
        request.arguments.push_back(request.application_output_option);
        request.arguments.push_back((attempt->writer.raw_directory() / "application").string());
        attempt->provenance["application"]["arguments"] = request.arguments;
        attempt->provenance["application"]["output_option"] = request.application_output_option;
        attempt->provenance["application"]["output_path"] = "raw/application";
        attempt->provenance["application"]["output_evidence_origin"] = "application_provided";
    }
    JobRequest job;
    job.capture_id = artifact_id;
    job.deadline = JobClock::now() + request.timeout;
    job.worker = [this, attempt, request = std::move(request)](const JobContext& context) {
        return execute_capture(options_, artifacts_, attempt, request, context);
    };
    return {jobs_.submit(std::move(job)), artifact_id};
}

CaptureSubmission CaptureService::replay(ReplayRequest request) {
    auto [attempt, deadline] = make_replay_attempt(options_, artifacts_, request, std::nullopt);
    const auto artifact_id = attempt->writer.id();
    JobRequest job;
    job.capture_id = artifact_id;
    job.deadline = deadline;
    job.worker = [this, attempt, request = std::move(request)](const JobContext& context) {
        return execute_replay(options_, artifacts_, attempt, request, std::nullopt, context);
    };
    return {jobs_.submit(std::move(job)), artifact_id};
}

CaptureSubmission CaptureService::analyze_timing(ReplayTimingRequest request) {
    ReplayRequest base;
    base.capture_id = request.capture_id;
    base.loop_count = 20;
    base.timeout = request.timeout;
    base.pin = request.pin;
    base.launch_environment = request.launch_environment;
    auto [attempt, deadline] = make_replay_attempt(options_, artifacts_, base, request);
    const auto artifact_id = attempt->writer.id();
    JobRequest job;
    job.capture_id = artifact_id;
    job.deadline = deadline;
    job.worker = [this, attempt, base = std::move(base), request = std::move(request)](const JobContext& context) {
        return execute_replay(options_, artifacts_, attempt, base, request, context);
    };
    return {jobs_.submit(std::move(job)), artifact_id};
}

std::optional<JobSnapshot> CaptureService::status(const std::string& job_id) const {
    return jobs_.snapshot(job_id);
}
std::optional<JobSnapshot> CaptureService::wait(const std::string& job_id, std::chrono::milliseconds timeout) const {
    return jobs_.wait(job_id, timeout);
}
JobCancelResult CaptureService::cancel(const std::string& job_id) {
    return jobs_.cancel(job_id);
}
JobShutdownReport CaptureService::shutdown(std::chrono::milliseconds timeout) {
    return jobs_.shutdown(timeout);
}
ArtifactStore& CaptureService::artifacts() noexcept {
    return artifacts_;
}

std::map<std::string, std::string> capture_environment() {
    std::map<std::string, std::string> result{{"PATH", "/usr/bin:/bin"}, {"LANG", "C"}, {"LC_ALL", "C"}};
    for(const auto* name : {"DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "XDG_RUNTIME_DIR", "XDG_SESSION_TYPE",
                            "XDG_CURRENT_DESKTOP", "DBUS_SESSION_BUS_ADDRESS", "XDG_DATA_DIRS"}) {
        if(const auto* value = std::getenv(name); value && *value) {
            result[name] = value;
        }
    }
    return result;
}

void to_json(Json& json, const JobIdentity& value) {
    json = {{"job_id", value.job_id}, {"capture_id", value.capture_id}, {"attempt", value.attempt}};
}
void to_json(Json& json, const JobSnapshot& value) {
    json = {{"identity", value.identity},
            {"gpu_key", value.gpu_key},
            {"state", job_state_name(value.state)},
            {"stop_reason", value.stop_reason ? Json(job_stop_reason_name(*value.stop_reason)) : Json(nullptr)},
            {"worker_running", value.worker_running},
            {"finalization_pending", value.finalization_pending},
            {"cleanup_confirmed", value.cleanup_confirmed},
            {"gpu_reserved", value.gpu_reserved},
            {"error", value.error},
            {"artifact_ids", value.artifact_ids}};
    const auto endpoint = value.finished_at.value_or(JobClock::now());
    json["elapsed_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(endpoint - value.submitted_at).count();
}
void to_json(Json& json, const CaptureSubmission& value) {
    json = {{"identity", value.identity}, {"artifact_id", value.artifact_id}};
}
} // namespace ngm
