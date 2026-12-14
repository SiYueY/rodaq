#include "dto.hpp"

#include <algorithm>
#include <cmath>

namespace rodaq::server {
namespace {

nlohmann::json observed_rate(const RateFacts& rate) {
    return rate.state() == RateState::Known ? nlohmann::json(rate.per_second())
                                            : nlohmann::json(nullptr);
}

nlohmann::json observed_count(bool observed, std::uint64_t count) {
    return observed ? nlohmann::json(count) : nlohmann::json(nullptr);
}

nlohmann::json output_summary_json(const OutputSummary* summary) {
    if (!summary) {
        return nullptr;
    }
    return nlohmann::json{
        {"unit_name", summary->unit_name},
        {"output_units", summary->output_units},
        {"policy_unused", summary->policy_unused},
        {"output_failures", summary->output_failures}};
}

nlohmann::json current_output_json(const SegmentOutputSnapshot* output) {
    if (!output) {
        return nullptr;
    }
    return nlohmann::json{
        {"segment_id", std::to_string(output->segment_id)},
        {"unit_name", output->output.unit_name},
        {"output_units", output->output.output_units},
        {"policy_unused", output->output.policy_unused},
        {"output_failures", output->output.output_failures},
        {"buffered_bytes", output->buffered_bytes},
        {"file_bytes", output->file_bytes},
        {"seal_reserve_bytes", output->seal_reserve_bytes},
        {"file_count", output->file_count},
        {"dir_count", output->dir_count},
        {"seal_ready", output->seal_ready},
        {"has_output_data", output->has_output_data},
        {"first_failure_status", static_cast<int>(output->first_failure_status)}};
}

nlohmann::json progress_time(const std::optional<WallTime>& time) {
    return time ? nlohmann::json(format_rfc3339_utc(*time)) : nlohmann::json(nullptr);
}

std::int64_t to_non_negative_ms(std::chrono::nanoseconds d) noexcept {
    if (d <= std::chrono::nanoseconds::zero()) {
        return 0;
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(d).count();
}

std::uint64_t ns_to_ms_u64(std::uint64_t ns) noexcept { return ns / 1000000ULL; }

std::string escape_json_pointer(std::string_view token) {
    std::string out;
    out.reserve(token.size());
    for (const char ch : token) {
        if (ch == '~') {
            out += "~0";
        } else if (ch == '/') {
            out += "~1";
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

std::string_view pipeline_condition_wire(const PipelineRuntimeSnapshot& pipe) noexcept {
    if (!pipe.facts) {
        return "idle";
    }
    const auto& f = *pipe.facts;
    if (f.prepare_status && *f.prepare_status != StatusCode::Ok) {
        return "failed";
    }
    if (f.writer_failure != StatusCode::Ok || f.acquisition_terminal_failure) {
        return "failed";
    }
    if (f.admission_open) {
        return "active";
    }
    if (!f.quiescent) {
        return "draining";
    }
    return "idle";
}

}  // namespace

std::string_view to_wire_string(VolumePressure pressure) noexcept {
    switch (pressure) {
        case VolumePressure::Normal:
            return "normal";
        case VolumePressure::Low:
            return "low";
        case VolumePressure::Critical:
            return "critical";
        case VolumePressure::Protected:
            return "protected";
    }
    return "protected";
}

std::string_view to_wire_string(BackendRole role) noexcept {
    switch (role) {
        case BackendRole::Acquisition:
            return "acquisition";
        case BackendRole::Storage:
            return "storage";
    }
    return "acquisition";
}

std::string_view to_wire_string(SupportStatus status) noexcept {
    switch (status) {
        case SupportStatus::Required:
            return "required";
        case SupportStatus::QualifiedCandidate:
            return "qualified_candidate";
        case SupportStatus::Deferred:
            return "deferred";
    }
    return "deferred";
}

std::string_view to_wire_string(QualificationStatus status) noexcept {
    switch (status) {
        case QualificationStatus::Qualified:
            return "qualified";
        case QualificationStatus::NotQualified:
            return "not_qualified";
    }
    return "not_qualified";
}

std::string_view to_wire_string(RecordRejectionReason reason) noexcept {
    switch (reason) {
        case RecordRejectionReason::GateClosed:
            return "gate_closed";
        case RecordRejectionReason::ObsoleteInstance:
            return "obsolete_instance";
        case RecordRejectionReason::StaleDescriptor:
            return "stale_descriptor";
        case RecordRejectionReason::DescriptorNotReady:
            return "descriptor_not_ready";
        case RecordRejectionReason::InvalidRecord:
            return "invalid_record";
        case RecordRejectionReason::RecordTooLarge:
            return "record_too_large";
        case RecordRejectionReason::ResourceExhausted:
            return "resource_exhausted";
    }
    return "invalid_record";
}

nlohmann::json serialize_freshness(SnapshotFreshness freshness, std::chrono::nanoseconds age) {
    if (freshness == SnapshotFreshness::NotObserved) {
        return nlohmann::json{{"state", "unknown"}, {"age_ms", nullptr}};
    }
    return nlohmann::json{
        {"state", freshness == SnapshotFreshness::Fresh ? "fresh" : "stale"},
        {"age_ms", to_non_negative_ms(age)}};
}

nlohmann::json serialize_system(
    ServerPhase phase, const SystemSnapshot& snapshot, std::uint64_t active_downloads,
    const std::optional<std::string>& deployment_error) {
    nlohmann::json volumes = nlohmann::json::array();
    for (const auto& vol : snapshot.volumes) {
        volumes.push_back(
            {{"name", vol.name},
             {"total_bytes", vol.total_bytes},
             {"free_bytes", vol.free_bytes},
             {"pressure", to_wire_string(vol.pressure)}});
    }
    const double cpu =
        std::isfinite(snapshot.resources.cpu_cores) && snapshot.resources.cpu_cores >= 0.0
            ? snapshot.resources.cpu_cores
            : 0.0;
    nlohmann::json out{
        {"server_phase", to_wire_string(phase)},
        {"core_ready", snapshot.core_ready},
        {"resources",
         {{"cpu_cores", cpu},
          {"rss_bytes", snapshot.resources.rss_bytes},
          {"threads", snapshot.resources.threads},
          {"open_fds", snapshot.resources.open_fds}}},
        {"volumes", std::move(volumes)},
        {"backlog",
         {{"commit_items", snapshot.backlog.commit_items},
          {"commit_bytes", snapshot.backlog.commit_bytes},
          {"pending_deletes", snapshot.backlog.pending_deletes},
          {"pending_delete_bytes", snapshot.backlog.pending_delete_bytes},
          {"delete_failure", snapshot.backlog.delete_failure == StatusCode::Ok
                                 ? nlohmann::json(nullptr)
                                 : nlohmann::json{{"code", map_core_status(Status(snapshot.backlog.delete_failure, {}), FailureDomain::Volume).code}, {"message", "Data deletion pending retry"}}},
          {"active_downloads", active_downloads}}},
        {"captured_at", format_rfc3339_utc(snapshot.captured_at)},
        {"snapshot_sequence", std::to_string(snapshot.snapshot_sequence)},
        {"freshness", serialize_freshness(snapshot.freshness, snapshot.age)}};
    if (deployment_error) {
        out["deployment_error"] = *deployment_error;
    }
    return out;
}

nlohmann::json serialize_capabilities(
    const SystemCapabilities& caps, const SystemSnapshot& snapshot, const ServerConfig& config) {
    nlohmann::json backends = nlohmann::json::array();
    for (const auto& b : caps.backends) {
        if (!b.role) {
            continue;
        }
        backends.push_back(
            {{"plugin_id", b.plugin_id},
             {"plugin_version", b.plugin_version},
             {"role", to_wire_string(*b.role)},
             {"installed", b.installed},
             {"allowed", b.allowed},
             {"support_status", to_wire_string(b.support_status)},
             {"qualification_status", to_wire_string(b.qualification_status)}});
    }
    nlohmann::json output_roots = nlohmann::json::array();
    for (const auto& name : caps.output_roots) {
        std::uint64_t free_bytes = 0;
        VolumePressure pressure = VolumePressure::Protected;
        for (const auto& vol : snapshot.volumes) {
            if (vol.name == name) {
                free_bytes = vol.free_bytes;
                pressure = vol.pressure;
                break;
            }
        }
        output_roots.push_back(
            {{"name", name},
             {"allowed", true},
             {"writable", pressure != VolumePressure::Protected},
             {"free_bytes", free_bytes},
             {"pressure", to_wire_string(pressure)}});
    }
    nlohmann::json profiles = nlohmann::json::array();
    for (const auto& p : caps.resource_profiles) {
        profiles.push_back(
            {{"name", p.name},
             {"allowed", true},
             {"max_streams_per_pipeline", p.max_streams_per_pipeline},
             {"max_segment_physical_bytes", p.max_segment_physical_bytes}});
    }
    const auto effective_page =
        std::min<std::uint32_t>(config.http.max_page_size, caps.limits.max_page_size);
    const auto effective_poll = std::max(
        std::chrono::duration_cast<std::chrono::nanoseconds>(config.http.recommended_polling_floor),
        caps.limits.recommended_polling_floor);
    return nlohmann::json{
        {"application_version", caps.application_version},
        {"backends", std::move(backends)},
        {"output_roots", std::move(output_roots)},
        {"resource_profiles", std::move(profiles)},
        {"api_limits",
         {{"max_request_body_bytes", config.http.max_request_body_bytes},
          {"max_page_size", effective_page},
          {"recommended_polling_floor_ms", to_non_negative_ms(effective_poll)}}}};
}

nlohmann::json serialize_task_data(const TaskSnapshot& snapshot) {
    nlohmann::json name_val =
        snapshot.name.empty() ? nlohmann::json(nullptr) : nlohmann::json(snapshot.name);
    nlohmann::json cur_op =
        snapshot.current_operation
            ? nlohmann::json(to_string(snapshot.current_operation->operation_id))
            : nlohmann::json(nullptr);
    return nlohmann::json{
        {"task_id", to_string(snapshot.task_id)},
        {"name", std::move(name_val)},
        {"config_version", snapshot.active_config_version},
        {"desired_state", to_wire_string(snapshot.desired_state)},
        {"execution_condition", to_wire_string(snapshot.execution_condition)},
        {"control_generation", std::to_string(snapshot.control_generation)},
        {"current_operation_id", std::move(cur_op)},
        {"data_impact", to_wire_string(snapshot.data_impact)},
        {"captured_at", format_rfc3339_utc(snapshot.captured_at)},
        {"snapshot_sequence", std::to_string(snapshot.snapshot_sequence)},
        {"freshness", serialize_freshness(snapshot.freshness, snapshot.age)}};
}

nlohmann::json serialize_task_create(TaskId task_id, const std::string& config_version) {
    return nlohmann::json{{"task_id", to_string(task_id)}, {"config_version", config_version}};
}

nlohmann::json serialize_task_page(const TaskPage& page) {
    nlohmann::json items = nlohmann::json::array();
    for (const auto& item : page.items) {
        nlohmann::json name_val =
            item.task.name.empty() ? nlohmann::json(nullptr) : nlohmann::json(item.task.name);
        nlohmann::json cur_op =
            item.task.current_operation
                ? nlohmann::json(to_string(item.task.current_operation->operation_id))
                : nlohmann::json(nullptr);
        nlohmann::json commit_lag_ms = item.commit_lag
                                           ? nlohmann::json(to_non_negative_ms(*item.commit_lag))
                                           : nlohmann::json(nullptr);
        items.push_back(
            {{"task_id", to_string(item.task.task_id)},
             {"name", std::move(name_val)},
             {"config_version", item.task.active_config_version},
             {"desired_state", to_wire_string(item.task.desired_state)},
             {"execution_condition", to_wire_string(item.task.execution_condition)},
             {"control_generation", std::to_string(item.task.control_generation)},
             {"current_operation_id", std::move(cur_op)},
             {"data_impact", to_wire_string(item.data_impact)},
             {"runtime_summary",
              {{"accepted_records_per_second", observed_rate(item.accepted_records_per_second)},
               {"commit_lag_ms", std::move(commit_lag_ms)},
               {"receiving_streams", item.receiving_streams},
               {"total_streams", item.total_streams}}},
             {"captured_at", format_rfc3339_utc(item.task.captured_at)},
             {"freshness", serialize_freshness(item.freshness, item.task.age)}});
    }
    return nlohmann::json{
        {"items", std::move(items)},
        {"has_more", page.has_more},
        {"next_cursor", page.has_more ? page.next_cursor : std::string{}}};
}

nlohmann::json serialize_mutation_accepted(TaskId task_id, OperationId operation_id) {
    return nlohmann::json{
        {"task_id", to_string(task_id)},
        {"operation_id", to_string(operation_id)},
        {"state", "accepted"}};
}

nlohmann::json serialize_operation(TaskId task_id, const OperationSnapshot& op) {
    nlohmann::json terminal_at = op.terminal_at
                                     ? nlohmann::json(format_rfc3339_utc(*op.terminal_at))
                                     : nlohmann::json(nullptr);
    nlohmann::json message = op.diagnostic.empty()
                                 ? nlohmann::json(nullptr)
                                 : nlohmann::json(sanitize_bounded_message(op.diagnostic));
    nlohmann::json result{
        {"task_id", to_string(task_id)},
        {"operation_id", to_string(op.operation_id)},
        {"kind", to_wire_string(op.kind)},
        {"state", to_wire_string(op.state)},
        {"control_generation", std::to_string(op.control_generation)},
        {"accepted_at", format_rfc3339_utc(op.accepted_at)},
        {"terminal_at", std::move(terminal_at)},
        {"retryability", to_wire_string(op.retryability)},
        {"failure_domain", to_wire_string(op.failure_domain)},
        {"data_impact", to_wire_string(op.data_impact)},
        {"message", std::move(message)}};
    if (op.kind == OperationKind::DeleteData) {
        result["data_id"] = to_string(op.delete_target);
    }
    return result;
}

nlohmann::json serialize_operation_page(TaskId task_id, const OperationPage& page) {
    nlohmann::json items = nlohmann::json::array();
    for (const auto& op : page.items) {
        items.push_back(serialize_operation(task_id, op));
    }
    return nlohmann::json{
        {"items", std::move(items)},
        {"has_more", page.has_more},
        {"next_cursor", page.has_more ? page.next_cursor : std::string{}},
        {"history_truncated", page.history_truncated}};
}

nlohmann::json serialize_task_runtime(const TaskRuntimeSnapshot& runtime) {
    const auto window_ms =
        to_non_negative_ms(runtime.window ? *runtime.window : std::chrono::seconds{1});
    const auto captured_str = format_rfc3339_utc(runtime.captured_at);
    const auto freshness_json = serialize_freshness(runtime.freshness, runtime.age);

    nlohmann::json pipelines = nlohmann::json::array();
    for (const auto& pipe : runtime.pipelines) {
        std::uint64_t total_received_records = 0;
        std::uint64_t total_received_bytes = 0;
        double total_rec_rate = 0.0;
        double total_byte_rate = 0.0;
        bool rates_observed = !pipe.streams.empty();
        bool counters_observed = !pipe.streams.empty();
        std::uint64_t total_rejected = 0;

        nlohmann::json streams = nlohmann::json::array();
        for (const auto& s : pipe.streams) {
            nlohmann::json reject_reasons = nlohmann::json::array();
            std::uint64_t stream_rejected = 0;
            counters_observed = counters_observed && s.facts.has_value();
            if (s.facts) {
                rates_observed = rates_observed &&
                                 s.facts->receive_window.state() != ReceivingState::NotObserved;
                total_received_records += s.facts->received_records;
                total_received_bytes += s.facts->received_logical_bytes;
                if (s.facts->receive_window.state() != ReceivingState::NotObserved) {
                    total_rec_rate += s.facts->receive_window.records_per_second();
                    total_byte_rate += s.facts->receive_window.logical_bytes_per_second();
                }
                for (const auto& r : s.facts->rejections) {
                    stream_rejected += r.records;
                    reject_reasons.push_back(
                        {{"reason", to_wire_string(r.reason)}, {"records", r.records}});
                }
                total_rejected += stream_rejected;
            } else {
                rates_observed = false;
            }
            nlohmann::json name_val =
                s.name.empty() ? nlohmann::json(nullptr) : nlohmann::json(s.name);
            nlohmann::json last_recv =
                (s.facts && s.facts->last_receive_at)
                    ? nlohmann::json(format_rfc3339_utc(*s.facts->last_receive_at))
                    : nlohmann::json(nullptr);
            streams.push_back(
                {{"stream_id", std::to_string(s.stream_id)},
                 {"stream_key", s.stream_key},
                 {"name", std::move(name_val)},
                 {"entry_ready", s.facts ? s.facts->entry_ready : false},
                 {"source_ready", s.facts ? s.facts->source_ready : false},
                 {"receiving",
                  s.facts ? s.facts->receive_window.state() == ReceivingState::Active : false},
                 {"last_receive_at", std::move(last_recv)},
                 {"window_ms", window_ms},
                 {"received",
                  {{"records",
                    observed_count(s.facts.has_value(), s.facts ? s.facts->received_records : 0u)},
                   {"logical_bytes",
                    observed_count(
                        s.facts.has_value(), s.facts ? s.facts->received_logical_bytes : 0u)},
                   {"records_per_second",
                    (s.facts && s.facts->receive_window.state() != ReceivingState::NotObserved
                         ? nlohmann::json(s.facts->receive_window.records_per_second())
                         : nlohmann::json(nullptr))},
                   {"logical_bytes_per_second",
                    (s.facts && s.facts->receive_window.state() != ReceivingState::NotObserved
                         ? nlohmann::json(s.facts->receive_window.logical_bytes_per_second())
                         : nlohmann::json(nullptr))}}},
                 {"admission",
                  {{"accepted_records",
                    observed_count(s.facts.has_value(), s.facts ? s.facts->accepted_records : 0u)},
                   {"rejected_records", observed_count(s.facts.has_value(), stream_rejected)},
                   {"reject_reasons", std::move(reject_reasons)}}},
                 {"captured_at", captured_str},
                 {"freshness", freshness_json}});
        }

        const auto accepted = pipe.facts ? pipe.facts->accepted_records : 0u;
        const auto queued_rec = pipe.facts ? pipe.facts->queued_records : 0u;
        const auto queued_bytes = pipe.facts ? pipe.facts->queued_logical_bytes : 0u;
        const auto pending = pipe.facts ? pipe.facts->pending_records : 0u;
        const auto consumed = pipe.facts ? pipe.facts->consumed_records : 0u;
        const auto known_unconsumed = pipe.facts ? pipe.facts->known_unconsumed_records : 0u;
        const auto unknown = pipe.facts ? pipe.facts->unknown_records : 0u;
        const auto committed_data_count = pipe.facts ? pipe.facts->committed_data_count : 0u;
        const auto commit_items = pipe.facts ? pipe.facts->commit_items : 0u;
        nlohmann::json instance_id = (pipe.facts && !pipe.facts->instance_id.empty())
                                         ? nlohmann::json(pipe.facts->instance_id)
                                         : nlohmann::json(nullptr);
        pipelines.push_back(
            {{"pipeline_id", std::to_string(pipe.pipeline_id)},
             {"required", pipe.required},
             {"instance_id", std::move(instance_id)},
             {"condition", pipeline_condition_wire(pipe)},
             {"gate_state", (pipe.facts && pipe.facts->admission_open) ? "open" : "closed"},
             {"received",
              {{"records", observed_count(counters_observed, total_received_records)},
               {"logical_bytes", observed_count(counters_observed, total_received_bytes)},
               {"records_per_second",
                rates_observed ? nlohmann::json(total_rec_rate) : nlohmann::json(nullptr)},
               {"logical_bytes_per_second",
                rates_observed ? nlohmann::json(total_byte_rate) : nlohmann::json(nullptr)}}},
             {"admission",
              {{"accepted_records", observed_count(pipe.facts.has_value(), accepted)},
               {"rejected_records", observed_count(counters_observed, total_rejected)},
               {"reject_reasons", nlohmann::json::array()}}},
             {"queue",
              {{"records", observed_count(pipe.facts.has_value(), queued_rec)},
               {"bytes", observed_count(pipe.facts.has_value(), queued_bytes)},
               {"high_watermark_records", pipe.facts
                                              ? nlohmann::json(pipe.facts->queue_high_water_records)
                                              : nlohmann::json(nullptr)},
               {"high_watermark_bytes", pipe.facts
                                            ? nlohmann::json(pipe.facts->queue_high_water_bytes)
                                            : nlohmann::json(nullptr)},
               {"oldest_age_ms",
                pipe.facts && pipe.facts->queue_oldest_age
                    ? nlohmann::json(to_non_negative_ms(*pipe.facts->queue_oldest_age))
                    : nlohmann::json(nullptr)}}},
             {"settlement",
              {{"consumed_records", observed_count(pipe.facts.has_value(), consumed)},
               {"known_unconsumed_records",
                observed_count(pipe.facts.has_value(), known_unconsumed)},
               {"unknown_records", observed_count(pipe.facts.has_value(), unknown)},
               {"pending_records", observed_count(pipe.facts.has_value(), pending)},
               {"committed_data_count",
                observed_count(pipe.facts.has_value(), committed_data_count)}}},
             {"output",
              {{"current", current_output_json(
                               pipe.facts ? pipe.facts->current_output.known_snapshot() : nullptr)},
               {"ended", output_summary_json(
                             pipe.facts ? pipe.facts->ended_output.known_summary() : nullptr)}}},
             {"writer",
              {{"logical_bytes_per_second",
                observed_rate(
                    pipe.facts ? pipe.facts->consumed_logical_bytes_per_second : RateFacts{})},
               {"pending_records", observed_count(pipe.facts.has_value(), pending)},
               {"last_progress_at",
                progress_time(pipe.facts ? pipe.facts->writer_last_progress_at : std::nullopt)}}},
             {"storage",
              {{"physical_bytes_per_second",
                observed_rate(
                    pipe.facts ? pipe.facts->storage_physical_bytes_per_second : RateFacts{})},
               {"pending_bytes", nullptr},
               {"last_progress_at",
                progress_time(pipe.facts ? pipe.facts->storage_last_progress_at : std::nullopt)}}},
             {"commit",
              {{"lag_ms", pipe.facts && pipe.facts->commit_lag
                              ? nlohmann::json(to_non_negative_ms(*pipe.facts->commit_lag))
                              : nlohmann::json(nullptr)},
               {"durable_bytes_per_second",
                observed_rate(pipe.facts ? pipe.facts->durable_bytes_per_second : RateFacts{})},
               {"pending_segments", observed_count(pipe.facts.has_value(), commit_items)},
               {"pending_bytes", pipe.facts && pipe.facts->pending_commit_bytes
                                     ? nlohmann::json(*pipe.facts->pending_commit_bytes)
                                     : nlohmann::json(nullptr)},
               {"last_committed_data_id",
                pipe.facts && pipe.facts->last_committed_data_id
                    ? nlohmann::json(rodaq::to_string(*pipe.facts->last_committed_data_id))
                    : nlohmann::json(nullptr)},
               {"last_progress_at",
                progress_time(pipe.facts ? pipe.facts->commit_last_progress_at : std::nullopt)}}},
             {"streams", std::move(streams)}});
    }
    return nlohmann::json{
        {"task_id", to_string(runtime.task_id)},
        {"captured_at", captured_str},
        {"snapshot_sequence", std::to_string(runtime.snapshot_sequence)},
        {"freshness", freshness_json},
        {"pipelines", std::move(pipelines)}};
}

nlohmann::json serialize_data_summary(const DataSummary& summary) {
    return nlohmann::json{
        {"data_id", to_string(summary.data_id)},
        {"task_id", to_string(summary.task_id)},
        {"pipeline_id", std::to_string(summary.pipeline_id)},
        {"segment_id", std::to_string(summary.segment_id)},
        {"committed_at", format_rfc3339_utc(summary.committed_at)},
        {"recording_range",
         {{"begin_ms", ns_to_ms_u64(summary.recording_range.begin_ns)},
          {"end_ms", ns_to_ms_u64(summary.recording_range.end_ns)}}},
        {"format", summary.format},
        {"logical_bytes", summary.logical_bytes},
        {"physical_bytes", summary.physical_bytes},
        {"data_impact", to_wire_string(summary.data_impact)}};
}

nlohmann::json serialize_data_detail(const DataInfo& info) {
    auto doc = serialize_data_summary(info.summary);
    const std::string data_id = to_string(info.summary.data_id);
    nlohmann::json files = nlohmann::json::array();
    for (const auto& f : info.files) {
        const std::string fid = to_string(f.file_id);
        files.push_back(
            {{"file_id", fid},
             {"display_name", f.display_name},
             {"size", f.size},
             {"media_type", f.media_type},
             {"etag", f.etag},
             {"download_url", "/api/data/" + data_id + "/files/" + fid}});
    }
    std::uint64_t gap_count = 0;
    nlohmann::json gaps = nlohmann::json::array();
    for (const auto& cov : info.coverage) {
        if (cov.known_unconsumed > 0) {
            ++gap_count;
            if (gaps.size() < 32) {
                gaps.push_back(
                    {{"kind", "storage_failure"},
                     {"recording_begin_ms", nullptr},
                     {"recording_end_ms", nullptr},
                     {"message", "accepted records were not consumed by storage"}});
            }
        }
        if (cov.unknown > 0) {
            ++gap_count;
            if (gaps.size() < 32) {
                gaps.push_back(
                    {{"kind", "persistence_unknown"},
                     {"recording_begin_ms", nullptr},
                     {"recording_end_ms", nullptr},
                     {"message", "accepted records ended with unknown persistence"}});
            }
        }
    }
    doc["coverage"] = {
        {"complete", gap_count == 0 && info.summary.data_impact == DataImpact::None},
        {"gap_count", gap_count},
        {"gaps", std::move(gaps)}};
    doc["files"] = std::move(files);
    return doc;
}

nlohmann::json serialize_data_page(const DataPage& page) {
    nlohmann::json items = nlohmann::json::array();
    for (const auto& item : page.items) {
        items.push_back(serialize_data_summary(item));
    }
    return nlohmann::json{
        {"items", std::move(items)},
        {"has_more", page.has_more},
        {"next_cursor", page.has_more ? page.next_cursor : std::string{}}};
}

Result<OperationRequestDto> parse_operation_request(
    std::string_view body, const JsonParseLimits& limits, ApiError& error_out) {
    const auto parsed = parse_bounded_json(body, limits);
    if (!parsed.ok) {
        error_out = make_request_error(
            400, "invalid_json", parsed.error.message,
            {{parsed.error.code, parsed.error.path, parsed.error.message}});
        return Status(StatusCode::InvalidArgument, parsed.error.message);
    }
    const auto& obj = parsed.value;
    if (!obj.is_object()) {
        error_out = make_request_error(
            400, "invalid_request", "operation body must be a JSON object",
            {{"invalid_type", "", "expected JSON object"}});
        return Status(StatusCode::InvalidArgument, "expected JSON object");
    }
    std::vector<ErrorDetail> details;
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        if (it.key() != "kind" && it.key() != "parameters") {
            details.push_back(
                {"unknown_field", "/" + escape_json_pointer(it.key()), "unknown field"});
        }
    }
    if (!obj.contains("kind")) {
        details.push_back({"required", "/kind", "kind is required"});
    } else if (!obj["kind"].is_string()) {
        details.push_back({"invalid_type", "/kind", "kind must be a string"});
    }
    if (!obj.contains("parameters")) {
        details.push_back({"required", "/parameters", "parameters is required"});
    } else if (!obj["parameters"].is_object()) {
        details.push_back({"invalid_type", "/parameters", "parameters must be an empty object"});
    } else if (!obj["parameters"].empty()) {
        for (auto it = obj["parameters"].begin(); it != obj["parameters"].end(); ++it) {
            details.push_back(
                {"unknown_field", "/parameters/" + escape_json_pointer(it.key()),
                 "V1 lifecycle parameters must be empty"});
        }
    }
    OperationRequestDto dto;
    if (obj.contains("kind") && obj["kind"].is_string()) {
        const auto& kind = obj["kind"].get_ref<const std::string&>();
        if (kind == "start") {
            dto.kind = OperationKind::Start;
        } else if (kind == "pause") {
            dto.kind = OperationKind::Pause;
        } else if (kind == "resume") {
            dto.kind = OperationKind::Resume;
        } else if (kind == "stop") {
            dto.kind = OperationKind::Stop;
        } else if (kind == "reset") {
            dto.kind = OperationKind::Reset;
        } else if (kind == "retire") {
            dto.kind = OperationKind::Retire;
        } else {
            details.push_back(
                {"invalid_enum", "/kind",
                 "kind must be one of start, pause, resume, stop, reset, retire"});
        }
    }
    if (!details.empty()) {
        error_out = make_request_error(
            400, "invalid_request", "invalid lifecycle operation request", std::move(details));
        return Status(StatusCode::InvalidArgument, "invalid lifecycle operation request");
    }
    return dto;
}

}  // namespace rodaq::server
