#include "Check.hpp"
#include "McpClient.hpp"
#include "ngm/CaptureService.hpp"
#include "ngm/File.hpp"
#include "ngm/Inspection.hpp"
#include "ngm/ProfileInspection.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <thread>
#include <unistd.h>

namespace {
namespace fs = std::filesystem;
using ngm::check::require;
using Json = nlohmann::json;
using namespace std::chrono_literals;
struct Scratch {
    fs::path path;
    Scratch() {
        auto pattern = (fs::temp_directory_path() / "ngm-profile-XXXXXX").string();
        const auto p = mkdtemp(pattern.data());
        require(p != nullptr, "create scratch directory");
        path = p;
    }
    ~Scratch() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};
void copy_executable(const fs::path& source, const fs::path& destination) {
    fs::create_directories(destination.parent_path());
    fs::copy_file(source, destination);
    fs::permissions(destination, fs::perms::owner_all);
}
ngm::JobSnapshot completed(ngm::CaptureService& service, const ngm::CaptureSubmission& job) {
    const auto state = service.wait(job.identity.job_id, 10s);
    require(state && ngm::job_terminal(state->state), "profile finishes before test deadline");
    require(state->identity == job.identity && state->cleanup_confirmed && !state->worker_running &&
                !state->gpu_reserved && !state->finalization_pending,
            "exact completion identity and owned cleanup");
    return *state;
}
template <typename Function>
void rejected(Function function) {
    try {
        function();
    } catch(const std::exception&) {
        return;
    }
    require(false, "invalid retained evidence must be rejected");
}
Json call(ngm::check::mcp::Client& client, const char* tool, Json args) {
    const auto response = client.request(20, "tools/call", {{"name", tool}, {"arguments", std::move(args)}});
    require(response.contains("result") && !response.at("result").value("isError", false),
            "MCP profile tool succeeds: " + response.dump());
    const auto& result = response.at("result");
    require(Json::parse(result.at("content")[0].at("text").get<std::string>()) == result.at("structuredContent"),
            "equivalent structured/text profile result");
    return result.at("structuredContent");
}
void initialize(ngm::check::mcp::Client& client) {
    require(client
                .request(1, "initialize",
                         {{"protocolVersion", "2025-06-18"},
                          {"capabilities", Json::object()},
                          {"clientInfo", {{"name", "profile-check"}, {"version", "1"}}}})
                .contains("result"),
            "initialize MCP");
    client.send({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
}
} // namespace

int main(int argc, char** argv) {
    return ngm::check::run([&] {
        require(argc == 3, "stand-in and actual server paths");
        Scratch scratch;
        const auto installation = scratch.path / "installation";
        for(const auto name : {"ngfx", "ngfx-capture", "ngfx-replay"})
            copy_executable(fs::absolute(argv[1]), installation / "host/linux-desktop-nomad-x64" / name);
        const auto target = scratch.path / "target with spaces";
        copy_executable(fs::absolute(argv[1]), target);
        ngm::CaptureServiceOptions options;
        options.nsight_root = installation;
        options.artifacts.root = scratch.path / "store";
        options.environment = {{"NGM_TARGET_RECORD", (scratch.path / "targets.txt").string()}};
        ngm::CaptureRequest request;
        request.format = ngm::CaptureFormat::Profile;
        request.executable = target;
        request.working_directory = scratch.path;
        // Happy-path submissions include queueing plus publication of the
        // 520-file application output below. Deadline behavior has separate
        // deliberately short cases; do not make this outcome depend on disk load.
        request.timeout = 15s;
        request.profile.architecture = "Ampere GA10x";
        request.pin = true;
        auto invalid_hes = request;
        invalid_hes.profile.hes_enabled = true;
        rejected([&] {
            ngm::CaptureService service(options);
            service.capture(invalid_hes);
        });
        std::string retained;
        std::string retained_empty;
        std::string retained_marker;
        Json retained_marker_result;
        const std::string marker_metric = "FE_A.TriageSCG.gr__cycles_active.avg.pct_of_peak_sustained_elapsed";
        {
            const auto exports = scratch.path / "marker-exports";
            fs::create_directory(exports);
            for(const auto* name : {"D3DPERF_EVENTS.xls", "GPUTRACE_REGIMES.xls"})
                fs::copy_file(fs::path(NGM_PROFILE_MARKER_FIXTURES) / (std::string(name) + ".tsv"),
                              exports / (std::string(name) + ".tsv"));
            std::ofstream(exports / "FRAME.xls.tsv") << "GPU frame time\t0.5\n";
            std::ofstream(exports / "GPUTRACE_FRAME.xls.tsv") << "synthetic.frame.metric\t1\n";
            auto marker_options = options;
            marker_options.environment["NGM_STANDIN_PROFILE_EXPORT_ROOT"] = exports.string();
            auto selected = request;
            selected.profile.delimiter = "frames";
            selected.profile.limit = 1;
            selected.profile.time_every_action = true;
            ngm::CaptureService service(marker_options);
            ngm::ProfileInspection inspect(service.artifacts());
            const auto collect = [&] {
                const auto job = service.capture(selected);
                require(completed(service, job).state == ngm::JobState::succeeded,
                        "native-format CPU marker profile publishes");
                return job.artifact_id;
            };
            retained_marker = collect();
            retained_marker_result = inspect.marker(retained_marker, 4, {marker_metric, "missing.metric"});
            require(retained_marker_result.at("coverage").at("status") == "available" &&
                        retained_marker_result.at("duration").at("unit") == "ms" &&
                        retained_marker_result.at("duration").at("value").is_number() &&
                        retained_marker_result.at("metrics")[0].at("status") == "available" &&
                        retained_marker_result.at("metrics")[0].at("unit").is_null() &&
                        retained_marker_result.at("metrics")[0].at("aggregation").is_null() &&
                        retained_marker_result.at("metrics")[1].at("status") == "unavailable" &&
                        retained_marker_result.at("metrics")[1].at("value").is_null() &&
                        retained_marker_result.at("identities").at("draw_count").is_null() &&
                        retained_marker_result.at("metric_semantics").at("isolated_draw") == false,
                    "available marker range retains units, bounded raw counters and explicit unavailable semantics");
            const auto repeated = inspect.marker(retained_marker, 5, {marker_metric});
            require(repeated.at("coverage").at("status") == "unavailable" &&
                        repeated.at("duration").at("value").is_null() &&
                        repeated.at("selection").at("event_path_matches") == 2 &&
                        repeated.at("metrics")[0].at("value").is_null(),
                    "ambiguous marker paths never become a selected duration or counter");
            require(inspect.marker(retained_marker, 9).at("identities").at("draw_count").is_null(),
                    "valid multi-draw marker does not acquire inferred action membership");
            rejected([&] { inspect.marker(retained_marker, 10); });
            rejected([&] { inspect.marker(retained_marker, 4, {marker_metric, marker_metric}); });
            selected.profile.limit = 2;
            require(inspect.marker(collect(), 4).at("coverage").at("status") == "unsupported",
                    "multiple frame collection retains raw data without an inferred column identity");
            selected.profile.limit = 1;
            selected.profile.time_every_action = false;
            require(inspect.marker(collect(), 4).at("coverage").at("status") == "unsupported",
                    "unqualified per-action selection receives an explicit refusal");
            selected.profile.time_every_action = true;
            const auto original = ngm::read_regular_file(exports / "GPUTRACE_REGIMES.xls.tsv", 16384);
            auto modified = original;
            const auto name_end = modified.find('\t', modified.find('\n') + 1);
            const auto value_end = modified.find('\t', name_end + 1);
            modified.replace(name_end + 1, value_end - name_end - 1, "nan");
            std::ofstream(exports / "GPUTRACE_REGIMES.xls.tsv") << modified;
            const auto undefined = inspect.marker(collect(), 0, {marker_metric});
            require(undefined.at("coverage").at("status") == "available" &&
                        undefined.at("metrics")[0].at("status") == "unavailable" &&
                        undefined.at("metrics")[0].at("text") == "nan" &&
                        undefined.at("metrics")[0].at("value").is_null(),
                    "an undefined associated counter does not erase a valid duration or become zero");
            modified = original;
            const auto header_end = modified.find('\n');
            modified.replace(0, header_end, "flattened_event_name\t" + marker_metric + '\t' + marker_metric);
            std::ofstream(exports / "GPUTRACE_REGIMES.xls.tsv") << modified;
            const auto duplicate = inspect.marker(collect(), 4, {marker_metric});
            require(duplicate.at("coverage").at("status") == "available" &&
                        duplicate.at("metrics")[0].at("value").is_null() &&
                        duplicate.at("metrics")[0].at("reason").get<std::string>().find("multiple") !=
                            std::string::npos,
                    "duplicated metric columns do not silently choose a sample");
            auto newer_options = marker_options;
            newer_options.artifacts.root = scratch.path / "marker-2026-4-store";
            newer_options.environment["NGM_STANDIN_2026_4"] = "1";
            ngm::CaptureService newer_service(newer_options);
            const auto newer_job = newer_service.capture(selected);
            require(completed(newer_service, newer_job).state == ngm::JobState::succeeded &&
                        ngm::ProfileInspection(newer_service.artifacts())
                                .marker(newer_job.artifact_id, 4)
                                .at("coverage")
                                .at("status") == "available",
                    "matching 2026.4 single-frame export admits a unique marker");
            auto old_options = marker_options;
            old_options.artifacts.root = scratch.path / "marker-old-store";
            old_options.environment["NGM_PROFILE_OLD_RELEASE"] = "1";
            ngm::CaptureService old_service(old_options);
            const auto old_job = old_service.capture(selected);
            require(completed(old_service, old_job).state == ngm::JobState::succeeded &&
                        ngm::ProfileInspection(old_service.artifacts())
                                .marker(old_job.artifact_id, 4)
                                .at("coverage")
                                .at("status") == "unsupported",
                    "a compatible older raw profile does not acquire the new producer qualification");
        }
        {
            auto empty_options = options;
            empty_options.environment["NGM_STANDIN_PROFILE_MODE"] = "header-only";
            empty_options.environment["NGM_STANDIN_PROFILE_EXPORT_ROOT"] = NGM_PROFILE_TABLE_FIXTURES;
            ngm::CaptureService service(empty_options);
            const auto submitted = service.capture(request);
            require(completed(service, submitted).state == ngm::JobState::succeeded,
                    "valid header-only event/regime tables publish a successful partial-coverage profile");
            retained_empty = submitted.artifact_id;
            ngm::ProfileInspection inspection(service.artifacts());
            const auto metadata = inspection.metadata(retained_empty);
            for(const auto* name : {"event_durations", "regime_metrics"}) {
                require(metadata.at("table_coverage").at(name).at("status") == "unavailable" &&
                            metadata.at("table_coverage").at(name).at("rows") == 0,
                        "metadata reports missing action/regime evidence");
                const auto page = inspection.metrics(retained_empty, name, 0, 50, 0, 1);
                require(page.at("rows").empty() && page.at("total_rows") == 0 && page.at("next_offset").is_null() &&
                            page.at("coverage").at("status") == "unavailable" && page.at("columns").size() == 1,
                        "empty tables retain bounded headers without invented values");
            }
            const auto regimes = inspection.metrics(retained_empty, "regime_metrics", 0, 50, 0, 1);
            const auto tail = inspection.metrics(retained_empty, "regime_metrics", 0, 50, 145, 1);
            require(regimes.at("total_columns") == 146 && regimes.at("next_column_offset") == 1 &&
                        tail.at("columns")[0].at("column_index") == 145 && tail.at("next_column_offset").is_null(),
                    "all retained header columns remain independently pageable");
            require(
                inspection.metrics(retained_empty, "frame_metrics").at("total_rows") == 146 &&
                    inspection.metrics(retained_empty, "frame_duration").at("rows")[0].at("values")[0].at("value") ==
                        2.33344,
                "partial action coverage preserves frame metrics and duration");
            std::size_t offset = 0, count = 0;
            for(;;) {
                const auto page = inspection.metrics(retained_empty, "frame_metrics", offset, 50);
                count += page.at("rows").size();
                if(page.at("next_offset").is_null())
                    break;
                offset = page.at("next_offset").get<std::size_t>();
            }
            require(count == 146, "all retained frame-metric rows are retrievable through typed pagination");
        }
        {
            ngm::CaptureService service(options);
            const auto page = ngm::ProfileInspection(service.artifacts()).metrics(retained_empty, "event_durations");
            require(page.at("coverage").at("status") == "unavailable" && page.at("columns")[0].at("unit") == "ms" &&
                        service.artifacts().inspect(retained_empty).summary.pinned,
                    "missing coverage, exact header units and source pin survive restart");
        }
        {
            ngm::CaptureService service(options);
            const auto first = service.capture(request);
            auto frames = request;
            frames.profile.delimiter = "frames";
            frames.profile.start_after = 5;
            frames.application_output_option = "--many-evidence";
            const auto second = service.capture(frames);
            for(const auto& job : {first, second}) {
                const auto status = completed(service, job);
                require(status.state == ngm::JobState::succeeded, "successful profiling job: " + Json(status).dump());
                const auto info = service.artifacts().inspect(job.artifact_id);
                require(info.summary.status == "complete" && info.summary.pinned, "profile complete and pinned");
                const auto report = Json::parse(service.artifacts().read(job.artifact_id, "raw/report.json"));
                require(report.at("profiled") == true && report.at("readable_capture") == false &&
                            report.at("generated_cpp_project") == false,
                        "profile success is distinct from graphics capture and generated replay");
                const auto args = report.at("profile").at("arguments").get<std::vector<std::string>>();
                require(std::find(args.begin(), args.end(), "--set-gpu-clocks=unaltered") != args.end(),
                        "no clock change requested");
                ngm::ProfileInspection inspection(service.artifacts());
                const auto metadata = inspection.metadata(job.artifact_id);
                require(metadata.at("gpu") == "CPU stand-in (not GPU evidence)",
                        "observed identity is not a real compatibility claim");
                require(metadata.at("collection_controls").at("time_every_action").at("requested").is_null() &&
                            metadata.at("collection_controls").at("time_every_action").at("verification") ==
                                "observed_export" &&
                            metadata.at("collection_controls").at("hes_enabled").at("exported").is_null(),
                        "tool-default controls are distinguished from explicit requests and hardware verification");
                const auto page = inspection.metrics(job.artifact_id, "regime_metrics", 0, 1, 0, 1);
                require(page.at("total_rows") == 2 && page.at("total_columns") == 2 && page.at("next_offset") == 1 &&
                            page.at("next_column_offset") == 1 &&
                            page.at("rows")[0].at("values")[0].at("unit").is_null(),
                        "independent row/column pagination and unresolved units");
                const auto tail = inspection.metrics(job.artifact_id, "regime_metrics", 1, 1, 1, 1);
                require(tail.at("rows")[0].at("values")[0].at("value") == 4 && tail.at("next_offset").is_null(),
                        "last cell traversed");
                const auto times = inspection.metrics(job.artifact_id, "event_durations");
                require(times.at("rows")[0].at("label") == times.at("rows")[1].at("label") &&
                            times.at("rows")[0].at("values")[0].at("unit") == "ms",
                        "duplicate events retain explicit duration units");
                rejected([&] { inspection.metrics(job.artifact_id, "missing"); });
                rejected([&] { inspection.metrics(job.artifact_id, "frame_metrics", 0, 0); });
                retained = job.artifact_id;
            }
            // Same-length edits bypass file-size checks and must be rejected by
            // provenance/hash validation rather than silently qualifying evidence.
            auto lease = service.artifacts().lease(retained);
            const auto tamper = [&](const std::string& relative, const std::string& before, const std::string& after,
                                    auto query) {
                require(before.size() == after.size(), "same-size evidence corruption");
                const auto original = service.artifacts().read(retained, relative);
                auto altered = original;
                const auto at = altered.find(before);
                require(at != std::string::npos, "tamper marker exists");
                altered.replace(at, before.size(), after);
                const auto path = lease.directory() / relative;
                const auto permissions = fs::status(path).permissions();
                fs::permissions(path, fs::perms::owner_write, fs::perm_options::add);
                const auto write = [&](const std::string& bytes) {
                    std::ofstream file(path, std::ios::binary | std::ios::trunc);
                    file.exceptions(std::ios::badbit | std::ios::failbit);
                    file << bytes;
                };
                write(altered);
                bool refused = false;
                try {
                    query();
                } catch(const ngm::InspectionError&) {
                    refused = true;
                }
                write(original);
                fs::permissions(path, permissions);
                require(refused, "same-size altered evidence is refused");
            };
            ngm::ProfileInspection inspection(service.artifacts());
            const auto metadata = [&] { return inspection.metadata(retained); };
            tamper("raw/report.json", "\"interface_ready\": true", "\"interface_ready\": null", metadata);
            tamper("raw/report.json", "documented_nsight_cli", "documented_nsight_BAD", metadata);
            tamper("raw/report.json", "--set-gpu-clocks=unaltered", "--set-gpu-clocks=base00000", metadata);
            tamper("derived/profile.json", "REPRO_INFO.xls", "WRONG_INFO.xls", metadata);
            const auto metric_path = metadata().at("tables").at("event_durations").at("path").get<std::string>();
            tamper(metric_path, "0.1", "9.1", [&] { return inspection.metrics(retained, "event_durations"); });
            auto invalid = request;
            invalid.profile.architecture.clear();
            rejected([&] { service.capture(invalid); });
            invalid = request;
            invalid.profile.duration_ms = 10001;
            rejected([&] { service.capture(invalid); });
            invalid = request;
            invalid.capture_frame = 3;
            rejected([&] { service.capture(invalid); });
        }
        {
            auto offline = options;
            offline.nsight_root = scratch.path / "missing-tools";
            ngm::CaptureService service(offline);
            require(ngm::ProfileInspection(service.artifacts()).metadata(retained).at("profile_id") == retained,
                    "retained profile query works after restart without tools");
            require(ngm::ProfileInspection(service.artifacts())
                            .marker(retained_marker, 4, {marker_metric, "missing.metric"}) == retained_marker_result,
                    "exact marker result survives offline restart with immutable source exports");
            const auto source = scratch.path / "caller-import";
            fs::create_directory(source);
            std::ofstream(source / "note") << "not a server profile";
            const auto imported = service.artifacts().import_directory(source, Json::object(), {"note"}, true);
            rejected([&] { ngm::ProfileInspection(service.artifacts()).metadata(imported.summary.id); });
        }
        {
            ngm::CaptureService service(options);
            for(const bool per_action : {false, true}) {
                auto controlled = request;
                controlled.profile.time_every_action = per_action;
                controlled.profile.hes_enabled = false;
                const auto job = service.capture(controlled);
                require(completed(service, job).state == ngm::JobState::succeeded,
                        "explicit collection controls succeed");
                const auto report = Json::parse(service.artifacts().read(job.artifact_id, "raw/report.json"));
                const auto args = report.at("profile").at("arguments").get<std::vector<std::string>>();
                require((std::find(args.begin(), args.end(), "--time-every-action") != args.end()) == per_action &&
                            std::count(args.begin(), args.end(), "--hes-enabled=0") == 1 &&
                            report.at("capture_settings").at("time_every_action") == per_action &&
                            report.at("capture_settings").at("hes_enabled") == false,
                        "exact argument boundary and retained controls");
                const auto metadata = ngm::ProfileInspection(service.artifacts()).metadata(job.artifact_id);
                require(metadata.at("collection_controls").at("time_every_action").at("verification") ==
                                "verified_export" &&
                            metadata.at("collection_controls").at("time_every_action").at("exported") ==
                                (per_action ? "Yes" : "No") &&
                            metadata.at("collection_controls").at("hes_enabled").at("verification") == "not_exported",
                        "per-action export is verified; active HES is not fabricated");
            }
            auto future = request;
            future.profile.architecture = "Blackwell GB20x";
            future.profile.hes_enabled = true;
            const auto selected = service.capture(future);
            require(completed(service, selected).state == ngm::JobState::succeeded &&
                        ngm::ProfileInspection(service.artifacts())
                            .metadata(selected.artifact_id)
                            .at("collection_controls")
                            .at("hes_enabled")
                            .at("exported")
                            .is_null(),
                    "stand-in HES enable request does not qualify real hardware activation");
        }
        {
            ngm::CaptureService service(options);
            auto partial = request;
            partial.arguments = {"--profile-undefined-regimes"};
            const auto job = service.capture(partial);
            require(completed(service, job).state == ngm::JobState::succeeded,
                    "qualified undefined regime cells retain an inspectable profile");
            ngm::ProfileInspection inspect(service.artifacts());
            const auto coverage = inspect.metadata(job.artifact_id).at("table_coverage").at("regime_metrics");
            const auto page = inspect.metrics(job.artifact_id, "regime_metrics");
            const auto& missing = page.at("rows")[0].at("values")[0];
            require(coverage.at("status") == "partial" && coverage.at("available_values") == 1 &&
                        coverage.at("unavailable_values") == 3 && missing.at("value").is_null() &&
                        missing.at("text") == "nan" && missing.at("status") == "unavailable" &&
                        page.at("rows")[0].at("values")[1].at("value") == 2,
                    "per-cell missing coverage preserves adjacent finite values");
        }
        {
            auto older = options;
            older.artifacts.root = scratch.path / "old-undefined";
            older.environment["NGM_PROFILE_OLD_RELEASE"] = "1";
            ngm::CaptureService service(older);
            auto unsupported = request;
            unsupported.arguments = {"--profile-undefined-regimes"};
            require(completed(service, service.capture(unsupported)).state == ngm::JobState::failed,
                    "new undefined-token grammar is not silently qualified on the older producer");
        }
        for(const auto mode : {"wrong-action-control", "missing-action-control"}) {
            auto failure = options;
            failure.artifacts.root = scratch.path / mode;
            failure.environment["NGM_STANDIN_PROFILE_MODE"] = mode;
            ngm::CaptureService service(failure);
            auto controlled = request;
            controlled.profile.time_every_action = true;
            const auto job = service.capture(controlled);
            require(completed(service, job).state == ngm::JobState::failed,
                    "missing or mismatched per-action export refuses publication");
        }
        for(const auto mode : {"fail", "missing", "malformed", "settings", "wrong-producer", "duplicate-trace",
                               "oversize", "symlink", "hardlink"}) {
            auto failure = options;
            failure.artifacts.root = scratch.path / (std::string("failure-") + mode);
            failure.environment["NGM_STANDIN_PROFILE_MODE"] = mode;
            ngm::CaptureService service(failure);
            const auto job = service.capture(request);
            require(completed(service, job).state == ngm::JobState::failed, "bad profile result fails");
            const auto info = service.artifacts().inspect(job.artifact_id);
            require(info.summary.status == "failed" && !info.summary.quarantined,
                    "failed output retained after cleanup");
            rejected([&] { ngm::ProfileInspection(service.artifacts()).metadata(job.artifact_id); });
        }
        for(const auto& [key, value] : std::map<std::string, std::string>{
                {"NGM_OMIT_PROFILE_OPTION", "--set-gpu-clocks"}, {"NGM_MISMATCH_BUILD", "ngfx"}}) {
            auto unsupported = options;
            unsupported.artifacts.root = scratch.path / key;
            unsupported.environment[key] = value;
            ngm::CaptureService service(unsupported);
            const auto job = service.capture(request);
            require(completed(service, job).state == ngm::JobState::failed, "missing profile interface rejected");
            const auto report = Json::parse(service.artifacts().read(job.artifact_id, "raw/report.json"));
            require(!report.contains("profile") || report.at("profile").at("launched") == false,
                    "unsupported profiling never launches the target");
        }
        for(const auto* flag : {"--time-every-action", "--hes-enabled"}) {
            auto missing = options;
            missing.artifacts.root = scratch.path / (std::string("control-help") + flag);
            missing.environment["NGM_OMIT_PROFILE_OPTION"] = flag;
            ngm::CaptureService service(missing);
            auto controlled = request;
            controlled.profile.time_every_action = false;
            controlled.profile.hes_enabled = false;
            const auto job = service.capture(controlled);
            const auto status = completed(service, job);
            const auto report = Json::parse(service.artifacts().read(job.artifact_id, "raw/report.json"));
            require(status.state == ngm::JobState::failed,
                    std::string("explicit controls require matching help even when false: ") + flag + " " +
                        report.dump());
            require(report.at("profile").at("launched") == false, "unsupported control never launches the target");
        }
        for(const bool cancel : {false, true}) {
            auto hanging = options;
            hanging.artifacts.root = scratch.path / (cancel ? "cancel" : "timeout");
            hanging.environment["NGM_STANDIN_PROFILE_MODE"] = "hang";
            const auto pids = scratch.path / (cancel ? "cancel.pids" : "timeout.pids");
            hanging.environment["NGM_STANDIN_PIDS"] = pids.string();
            ngm::CaptureService service(hanging);
            auto timed = request;
            timed.timeout = cancel ? 5s : 500ms;
            const auto job = service.capture(timed);
            const auto deadline = std::chrono::steady_clock::now() + 4s;
            while(!fs::exists(pids) && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(1ms);
            require(fs::exists(pids), "profile owns a hanging tool and descendant");
            auto graphics = request;
            graphics.format = ngm::CaptureFormat::Graphics;
            graphics.profile = {};
            const auto queued = service.capture(graphics);
            require(service.status(queued.identity.job_id)->state == ngm::JobState::queued,
                    "capture shares profile GPU reservation");
            service.cancel(queued.identity.job_id);
            if(cancel)
                service.cancel(job.identity.job_id);
            require(completed(service, job).state == (cancel ? ngm::JobState::cancelled : ngm::JobState::timed_out),
                    "profile cancellation/deadline terminal state");
            require(completed(service, queued).state == ngm::JobState::cancelled, "queued cross-format cancellation");
        }
        {
            using ngm::check::mcp::Client;
            const std::vector<std::string> args{"--artifact-root", options.artifacts.root.string()};
            for(unsigned pass = 0; pass < 2; ++pass) {
                Client reader(fs::absolute(argv[2]), scratch.path, args);
                initialize(reader);
                require(call(reader, "profile_marker",
                             {{"profile_id", retained_marker},
                              {"event_row_index", 4},
                              {"metrics", {marker_metric, "missing.metric"}}}) == retained_marker_result,
                        "actual stdio marker result, source identity and restart stability");
                for(const auto& bad :
                    {Json{{"event_row_index", "4"}}, Json{{"metrics", {marker_metric, marker_metric}}}}) {
                    Json arguments{{"profile_id", retained_marker}, {"event_row_index", 4}};
                    arguments.update(bad);
                    const auto response =
                        reader.request(22, "tools/call", {{"name", "profile_marker"}, {"arguments", arguments}});
                    require(response.at("result").value("isError", false),
                            "marker input errors are bounded tool errors");
                }
                require(reader.finish() == 0, "read-only marker server exits cleanly");
            }
        }
        {
            using ngm::check::mcp::Client;
            const auto store = scratch.path / "mcp-store";
            const std::vector<std::string> args{"--nsight-root", installation.string(), "--artifact-root",
                                                store.string()};
            Client client(fs::absolute(argv[2]), scratch.path, args);
            initialize(client);
            for(const auto* key : {"time_every_action", "hes_enabled"}) {
                const auto invalid =
                    client.request(21, "tools/call",
                                   {{"name", "profile"},
                                    {"arguments",
                                     {{"executable", target.string()},
                                      {"working_directory", scratch.path.string()},
                                      {"settings", {{"architecture", "Ampere GA10x"}, {key, "false"}}}}}});
                require(invalid.at("result").value("isError", false) &&
                            invalid.at("result").at("content")[0].at("text").get<std::string>().starts_with(
                                "invalid_argument:"),
                        "nullable controls still reject non-boolean non-null tool arguments");
            }
            const auto default_controls =
                call(client, "profile",
                     {{"executable", target.string()},
                      {"working_directory", scratch.path.string()},
                      {"settings",
                       {{"architecture", "Ampere GA10x"}, {"time_every_action", nullptr}, {"hes_enabled", nullptr}}}});
            const auto defaults_deadline = std::chrono::steady_clock::now() + 5s;
            for(;;) {
                const auto state =
                    call(client, "job_status", {{"job_id", default_controls.at("identity").at("job_id")}});
                if(state.at("state") == "succeeded")
                    break;
                require(state.at("state") != "failed" && std::chrono::steady_clock::now() < defaults_deadline,
                        "explicit null preserves tool defaults");
                std::this_thread::sleep_for(1ms);
            }
            const auto submitted = call(
                client, "profile",
                {{"executable", target.string()},
                 {"working_directory", scratch.path.string()},
                 {"arguments", {"--profile-header-only", "--profile-wide-empty-header"}},
                 {"launch_environment", {{"SDL_VIDEODRIVER", "x11"}}},
                 {"settings", {{"architecture", "Ampere GA10x"}, {"time_every_action", true}, {"hes_enabled", false}}},
                 {"pin", true}});
            Json state;
            const auto deadline = std::chrono::steady_clock::now() + 5s;
            do {
                state = call(client, "job_status", {{"job_id", submitted.at("identity").at("job_id")}});
                if(state.at("state") == "succeeded" || state.at("state") == "failed")
                    break;
                std::this_thread::sleep_for(1ms);
            } while(std::chrono::steady_clock::now() < deadline);
            require(state.at("state") == "succeeded" && state.at("cleanup_confirmed") == true,
                    "actual MCP profile workflow succeeds");
            const auto id = submitted.at("artifact_id");
            const auto report =
                Json::parse(call(client, "artifact_read", {{"artifact_id", id}, {"path", "raw/report.json"}})
                                .at("text")
                                .get<std::string>());
            require(report.at("environment").at("SDL_VIDEODRIVER") == "x11" &&
                        report.at("launch_environment").at("requested").at("SDL_VIDEODRIVER") == "x11",
                    "actual stdio profile propagates its job overlay");
            require(call(client, "profile_metadata", {{"profile_id", id}}).at("producer").is_string(),
                    "typed profile metadata");
            const auto controls = call(client, "profile_metadata", {{"profile_id", id}}).at("collection_controls");
            require(controls.at("time_every_action").at("requested") == true &&
                        controls.at("time_every_action").at("verification") == "verified_export" &&
                        controls.at("hes_enabled").at("requested") == false &&
                        controls.at("hes_enabled").at("exported").is_null(),
                    "actual MCP carries typed control requests and independent export coverage");
            const auto empty = call(client, "profile_metrics", {{"profile_id", id}, {"table", "event_durations"}});
            require(empty.at("rows").empty() && empty.at("total_rows") == 0 &&
                        empty.at("coverage").at("status") == "unavailable" &&
                        empty.at("columns")[0].at("column_name") == "time_ms" &&
                        empty.at("columns")[0].at("unit") == "ms",
                    "actual MCP output schema carries header-only coverage and units");
            std::size_t columns = 0, column_offset = 0;
            for(;;) {
                const auto page = call(client, "profile_metrics",
                                       {{"profile_id", id},
                                        {"table", "regime_metrics"},
                                        {"column_offset", column_offset},
                                        {"column_limit", 64}});
                require(page.dump().size() < 256U * 1024U && page.at("rows").empty() &&
                            page.at("columns").size() < 64 && !page.at("columns").empty(),
                        "escaped maximum-size empty headers obey the MCP page and protocol budgets");
                for(const auto& header : page.at("columns"))
                    require(header.at("column_index") == columns++,
                            "byte-limited header pagination never skips a column");
                if(page.at("next_column_offset").is_null())
                    break;
                column_offset = page.at("next_column_offset").get<std::size_t>();
            }
            require(columns == 64, "all oversized escaped header names remain retrievable");
            require(
                call(client, "profile_metrics", {{"profile_id", id}, {"table", "frame_metrics"}}).at("rows").size() ==
                    2,
                "typed profile metric query");
            require(client.finish() == 0, "protocol-only stdout and clean server shutdown");
            Client restart(fs::absolute(argv[2]), scratch.path, {"--artifact-root", store.string()});
            initialize(restart);
            require(call(restart, "profile_metadata", {{"profile_id", id}}).at("profile_id") == id,
                    "retained MCP query after restart");
            require(call(restart, "profile_metrics", {{"profile_id", id}, {"table", "event_durations"}}) == empty,
                    "header-only MCP pagination, coverage and provenance are stable after restart");
            require(restart.finish() == 0, "restart clean exit");
        }
    });
}
