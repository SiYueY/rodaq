#ifndef RODAQ_C_STORAGE_H
#define RODAQ_C_STORAGE_H

#include <rodaq/c/canonical.h>
#include <rodaq/c/plugin.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RODAQ_STORAGE_INTERFACE_ID "com.rodaq.storage"
#define RODAQ_STORAGE_BOUNDARY_INTERFACE_ID "com.rodaq.storage.boundary"
#define RODAQ_STORAGE_INTERFACE_MAJOR 1u
#define RODAQ_STORAGE_INTERFACE_MINOR 0u
#define RODAQ_STORAGE_BOUNDARY_INTERFACE_MAJOR 1u
#define RODAQ_STORAGE_BOUNDARY_INTERFACE_MINOR 0u

typedef uint64_t rodaq_segment_id_t;

typedef uint32_t rodaq_storage_tail_state_t;

enum {
    RODAQ_STORAGE_TAIL_NONE = 0u,
    RODAQ_STORAGE_TAIL_DEFINITELY_UNCONSUMED = 1u,
    RODAQ_STORAGE_TAIL_UNKNOWN = 2u
};

typedef uint32_t rodaq_storage_progress_t;

enum { RODAQ_STORAGE_PROGRESS_COMPLETE = 0u, RODAQ_STORAGE_PROGRESS_LEGAL_BOUNDARY = 1u };

typedef uint32_t rodaq_seal_reason_t;

enum {
    RODAQ_SEAL_REASON_ROTATION = 1u,
    RODAQ_SEAL_REASON_USER_BOUNDARY = 2u,
    RODAQ_SEAL_REASON_PAUSE = 3u,
    RODAQ_SEAL_REASON_STOP = 4u,
    RODAQ_SEAL_REASON_SHUTDOWN = 5u
};

/**
 * EXTENSIBLE_STRUCT. Core-owned workload and file-tree hard envelope, not plugin JSON.
 * max_segment_file_bytes bounds all regular staging files including temporary and seal peak;
 * max_segment_input_bytes is cumulative raw input and is independent of max_segment_file_bytes.
 * reserved0 must be zero.
 */
typedef struct rodaq_storage_prepare_config {
    rodaq_struct_header_t header;
    uint64_t max_record_bytes;
    uint64_t max_batch_bytes;
    uint64_t max_segment_file_bytes;
    uint64_t max_segment_input_bytes;
    uint64_t max_segment_records;
    uint32_t max_schema_bytes;
    uint32_t max_descriptor_metadata_bytes;
    uint32_t max_batch_records;
    uint32_t max_descriptors_per_segment;
    uint32_t max_prepared_descriptors;
    uint32_t max_files;
    uint32_t max_dirs;
    uint32_t max_tree_depth;
    uint32_t max_relative_path_bytes;
    uint32_t max_total_path_bytes;
    uint32_t reserved0;
} rodaq_storage_prepare_config_t;

/**
 * FROZEN_VALUE batch element. Header is sanity only, no tail extension. Payload views live until
 * synchronous consume_batch actually returns. recording_time is nanoseconds since Unix epoch
 * computed from the Recording Instance playback anchor. publish_time is optional source
 * publication time in nanoseconds (0 when !has_publish_time). reserved bytes are zero.
 */
typedef struct rodaq_storage_record {
    rodaq_struct_header_t header;

    rodaq_stream_id_t stream_id;
    rodaq_descriptor_id_t descriptor_id;

    uint64_t recording_time; /* Unit: nanoseconds since Unix epoch. */
    uint64_t publish_time;   /* Unit: nanoseconds; 0 when !has_publish_time. */

    rodaq_bytes_t payload;

    uint8_t has_publish_time;
    uint8_t reserved[7];
} rodaq_storage_record_t;

/**
 * EXTENSIBLE_STRUCT caller output, ValidOutcome after initial ABI validation. consumed_prefix <=
 * record_count. OK + COMPLETE requires full prefix and TAIL_NONE. OK + LEGAL_BOUNDARY allows
 * 0 <= K <= N (TAIL_NONE iff K == N, else TAIL_DEFINITELY_UNCONSUMED). Non-OK requires
 * PROGRESS_COMPLETE; TAIL_NONE iff K == N, else DEFINITELY_UNCONSUMED or UNKNOWN. reserved0 == 0.
 */
typedef struct rodaq_storage_batch_result {
    rodaq_struct_header_t header;
    uint32_t consumed_prefix;
    rodaq_storage_tail_state_t tail_state;
    rodaq_storage_progress_t progress;
    uint32_t reserved0;
} rodaq_storage_batch_result_t;

/**
 * EXTENSIBLE_STRUCT; required prefix ends at metadata. Core-canonical immutable bind-once
 * descriptor with nonzero IDs. All schema/string/metadata views are borrowed until
 * prepare_descriptor returns; metadata JSON has been structure-validated and compact-normalized by
 * Core. No Acquisition config or caller-supplied digest.
 */
typedef struct rodaq_storage_descriptor {
    rodaq_struct_header_t header;
    rodaq_descriptor_id_t descriptor_id;
    rodaq_stream_id_t stream_id;
    rodaq_string_t channel_name;
    rodaq_string_t message_encoding;
    rodaq_string_t schema_name;
    rodaq_string_t schema_encoding;
    rodaq_bytes_t schema;
    rodaq_descriptor_metadata_t metadata;
} rodaq_storage_descriptor_t;

/**
 * EXTENSIBLE_STRUCT. segment_id is nonzero. Borrowed managed staging directory valid until
 * open_segment returns; copy/retain directory handle if needed. Plugin never chooses final path.
 */
typedef struct rodaq_storage_segment_spec {
    rodaq_struct_header_t header;
    rodaq_segment_id_t segment_id;
    rodaq_string_t staging_directory;
} rodaq_storage_segment_spec_t;

/**
 * EXTENSIBLE_STRUCT caller output, SuccessOnly. Reports current observed regular file bytes
 * (including temporary files), worst-case seal reserve, file/dir counts, and seal/output flags
 * for the active Segment. Bounded in-memory read on Writer lane, no durable I/O.
 */
typedef struct rodaq_storage_segment_usage {
    rodaq_struct_header_t header;
    uint64_t file_bytes;
    uint64_t seal_reserve_bytes;
    uint32_t file_count;
    uint32_t dir_count;
    uint8_t seal_ready;
    uint8_t has_output_data;
    uint8_t reserved[6];
} rodaq_storage_segment_usage_t;

/**
 * FROZEN_VALUE embedded by value in rodaq_storage_seal_result_t and returned by output_facts().
 * Major 1 forbids tail extension; header.struct_size must equal
 * sizeof(rodaq_storage_output_facts_t). Storage-owned output facts scoped to one Segment. unit_name
 * is a NUL-terminated 1..31 visible ASCII token; first_failure_status == OK iff output_failures ==
 * 0; reserved0/reserved1 == 0. LP64 layout: 80 bytes, align 8.
 */
typedef struct rodaq_storage_output_facts {
    rodaq_struct_header_t header;
    char unit_name[32];
    uint32_t reserved0;
    uint64_t output_units;
    uint64_t policy_unused;
    uint64_t output_failures;
    uint64_t buffered_bytes;
    rodaq_status_code_t first_failure_status;
    uint32_t reserved1;
} rodaq_storage_output_facts_t;

/**
 * FROZEN_VALUE. Caller owns data/capacity including NUL space. Provider writes bytes and size
 * excluding NUL; size < capacity and data[size] is NUL. UTF-8 safe POSIX relative path only:
 * no leading/trailing '/', no empty components, no '.'/'..', no '\\', no NUL/control bytes,
 * not manifest.json or under manifest.json/. Never replace data/capacity.
 */
typedef struct rodaq_path_buffer {
    char* data;
    uint32_t capacity;
    uint32_t size;
} rodaq_path_buffer_t;

/**
 * FROZEN_VALUE array element. physical_size counts regular file st_size bytes. Nested path
 * backing remains caller-owned on every status.
 */
typedef struct rodaq_sealed_file {
    rodaq_path_buffer_t relative_path;
    uint64_t physical_size;
} rodaq_sealed_file_t;

/**
 * EXTENSIBLE_STRUCT caller output, SuccessOnly. Preallocate files and each path from prepared
 * limits; header advertises actual writable capacity. Snapshot files/file_capacity and ALL nested
 * path data/capacity before native call. On return validate header and all identities before
 * following any pointer. Unused business fields/backing remain zero; input pointers/capacities
 * remain intact. total_physical_bytes is checked sum. Legal empty close uses file_count == 0,
 * total_physical_bytes == 0, output_units == 0, buffered_bytes == 0, output_failures == 0.
 * Seal is single-pass, never retry for capacity discovery. OK relinquishes all plugin file
 * mutation; Core alone owns durability/publish.
 */
typedef struct rodaq_storage_seal_result {
    rodaq_struct_header_t header;
    rodaq_sealed_file_t* files;
    uint32_t file_capacity;
    uint32_t file_count;
    uint64_t total_physical_bytes;
    rodaq_storage_output_facts_t final_output;
} rodaq_storage_seal_result_t;

/**
 * EXTENSIBLE_STRUCT; all ten slots required in major 1. Non-NULL context/inputs/outputs; error
 * optional. One serialized mutable lane per instance, including late-return calls; never start a
 * second mutation after observer timeout. All deadlines are operation deadlines; request_soft_cut,
 * segment_usage, and output_facts are bounded/no blocking I/O. consume_batch requires nonempty
 * aligned array; ValidOutcome after initial validation, other outputs SuccessOnly. quiesce is
 * idempotent and establishes no outstanding worker/writer/payload access.
 */
typedef struct rodaq_storage_interface_vtable {
    rodaq_struct_header_t header;

    rodaq_status_code_t (*prepare)(
        rodaq_interface_context_t* context, const rodaq_storage_prepare_config_t* config,
        rodaq_deadline_t deadline, rodaq_error_t* error);

    rodaq_status_code_t (*prepare_descriptor)(
        rodaq_interface_context_t* context, const rodaq_storage_descriptor_t* descriptor,
        rodaq_deadline_t deadline, rodaq_error_t* error);

    rodaq_status_code_t (*open_segment)(
        rodaq_interface_context_t* context, const rodaq_storage_segment_spec_t* segment,
        rodaq_deadline_t deadline, rodaq_error_t* error);

    rodaq_status_code_t (*consume_batch)(
        rodaq_interface_context_t* context, const rodaq_storage_record_t* records,
        uint32_t record_count, rodaq_deadline_t deadline,
        rodaq_storage_batch_result_t* batch_result, rodaq_error_t* error);

    rodaq_status_code_t (*request_soft_cut)(
        rodaq_interface_context_t* context, rodaq_error_t* error);

    rodaq_status_code_t (*segment_usage)(
        rodaq_interface_context_t* context, rodaq_storage_segment_usage_t* usage,
        rodaq_error_t* error);

    rodaq_status_code_t (*output_facts)(
        rodaq_interface_context_t* context, rodaq_storage_output_facts_t* facts,
        rodaq_error_t* error);

    rodaq_status_code_t (*seal_segment)(
        rodaq_interface_context_t* context, rodaq_seal_reason_t reason, rodaq_deadline_t deadline,
        rodaq_storage_seal_result_t* seal_result, rodaq_error_t* error);

    rodaq_status_code_t (*abort_segment)(
        rodaq_interface_context_t* context, rodaq_deadline_t deadline, rodaq_error_t* error);

    rodaq_status_code_t (*quiesce)(
        rodaq_interface_context_t* context, rodaq_deadline_t deadline, rodaq_error_t* error);
} rodaq_storage_interface_vtable_t;

typedef uint32_t rodaq_boundary_action_t;

enum {
    RODAQ_BOUNDARY_FINISH_UNIT = 1u,
    RODAQ_BOUNDARY_DISCARD_UNIT = 2u,
    RODAQ_BOUNDARY_BEGIN_UNIT = 3u
};

typedef uint32_t rodaq_boundary_effect_t;

enum {
    RODAQ_BOUNDARY_EFFECT_CONTINUED = 1u,
    RODAQ_BOUNDARY_EFFECT_SEAL_SEGMENT = 2u,
    RODAQ_BOUNDARY_EFFECT_ABORT_SEGMENT = 3u
};

/**
 * EXTENSIBLE_STRUCT. Optional ordered domain boundary command passed to apply_boundary().
 * metadata views are borrowed until apply_boundary returns. reserved0 must be zero.
 */
typedef struct rodaq_boundary_command {
    rodaq_struct_header_t header;
    rodaq_boundary_action_t action;
    uint32_t reserved0;
    rodaq_descriptor_metadata_t metadata;
} rodaq_boundary_command_t;

/**
 * EXTENSIBLE_STRUCT caller output, SuccessOnly. Reports Writer action after boundary command.
 * reserved0 must be zero.
 */
typedef struct rodaq_boundary_result {
    rodaq_struct_header_t header;
    rodaq_boundary_effect_t effect;
    uint32_t reserved0;
} rodaq_boundary_result_t;

/**
 * EXTENSIBLE_STRUCT; optional com.rodaq.storage.boundary major 1 interface queried on the same
 * PluginInstance as com.rodaq.storage. Serialized on the same Writer lane.
 */
typedef struct rodaq_storage_boundary_vtable {
    rodaq_struct_header_t header;

    rodaq_status_code_t (*apply_boundary)(
        rodaq_interface_context_t* context, const rodaq_boundary_command_t* command,
        rodaq_deadline_t deadline, rodaq_boundary_result_t* result, rodaq_error_t* error);
} rodaq_storage_boundary_vtable_t;

#ifdef __cplusplus
}
#endif

#endif
