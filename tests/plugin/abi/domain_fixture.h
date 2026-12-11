#ifndef RODAQ_TEST_DOMAIN_FIXTURE_H
#define RODAQ_TEST_DOMAIN_FIXTURE_H

#include <rodaq/c/acquisition.h>
#include <rodaq/c/storage.h>

#include <stddef.h>

/* Synthetic 1.1 types belong only to compatibility fixtures, never production. */
#if DOMAIN_STORAGE
#define DOMAIN_INTERFACE_ID RODAQ_STORAGE_INTERFACE_ID
#define DOMAIN_REQUIRED_PREFIX                             \
    (offsetof(rodaq_storage_interface_vtable_t, quiesce) + \
     sizeof(((rodaq_storage_interface_vtable_t*)0)->quiesce))
#if FIXTURE_MINOR > 0
typedef struct domain_operations {
    rodaq_struct_header_t header;
    rodaq_status_code_t (*prepare)(
        rodaq_interface_context_t*, const rodaq_storage_prepare_config_t*, rodaq_deadline_t,
        rodaq_error_t*);
    rodaq_status_code_t (*prepare_descriptor)(
        rodaq_interface_context_t*, const rodaq_storage_descriptor_t*, rodaq_deadline_t,
        rodaq_error_t*);
    rodaq_status_code_t (*open_segment)(
        rodaq_interface_context_t*, const rodaq_storage_segment_spec_t*, rodaq_deadline_t,
        rodaq_error_t*);
    rodaq_status_code_t (*consume_batch)(
        rodaq_interface_context_t*, const rodaq_storage_record_t*, uint32_t, rodaq_deadline_t,
        rodaq_storage_batch_result_t*, rodaq_error_t*);
    rodaq_status_code_t (*request_soft_cut)(rodaq_interface_context_t*, rodaq_error_t*);
    rodaq_status_code_t (*segment_usage)(
        rodaq_interface_context_t*, rodaq_storage_segment_usage_t*, rodaq_error_t*);
    rodaq_status_code_t (*output_facts)(
        rodaq_interface_context_t*, rodaq_storage_output_facts_t*, rodaq_error_t*);
    rodaq_status_code_t (*seal_segment)(
        rodaq_interface_context_t*, rodaq_seal_reason_t, rodaq_deadline_t,
        rodaq_storage_seal_result_t*, rodaq_error_t*);
    rodaq_status_code_t (*abort_segment)(
        rodaq_interface_context_t*, rodaq_deadline_t, rodaq_error_t*);
    rodaq_status_code_t (*quiesce)(rodaq_interface_context_t*, rodaq_deadline_t, rodaq_error_t*);
    rodaq_status_code_t (*optional_fact)(rodaq_interface_context_t*, uint64_t*, rodaq_error_t*);
} domain_operations_t;

typedef struct domain_batch_result {
    rodaq_struct_header_t header;
    uint32_t consumed_prefix;
    rodaq_storage_tail_state_t tail_state;
    rodaq_storage_progress_t progress;
    uint32_t reserved0;
    uint32_t optional_fact;
} domain_batch_result_t;

_Static_assert(
    offsetof(domain_batch_result_t, optional_fact) >= sizeof(rodaq_storage_batch_result_t),
    "BatchResult tail only");
#else
typedef rodaq_storage_interface_vtable_t domain_operations_t;
typedef rodaq_storage_batch_result_t domain_batch_result_t;
#endif
#else
#define DOMAIN_INTERFACE_ID RODAQ_ACQUISITION_INTERFACE_ID
#define DOMAIN_REQUIRED_PREFIX                                 \
    (offsetof(rodaq_acquisition_interface_vtable_t, quiesce) + \
     sizeof(((rodaq_acquisition_interface_vtable_t*)0)->quiesce))
#if FIXTURE_MINOR > 0
typedef struct domain_operations {
    rodaq_struct_header_t header;
    rodaq_status_code_t (*prepare)(
        rodaq_interface_context_t*, const rodaq_acquisition_prepare_config_t*,
        const rodaq_acquisition_callbacks_t*, rodaq_deadline_t, rodaq_error_t*);
    rodaq_status_code_t (*start)(rodaq_interface_context_t*, rodaq_deadline_t, rodaq_error_t*);
    rodaq_status_code_t (*quiesce)(rodaq_interface_context_t*, rodaq_deadline_t, rodaq_error_t*);
    rodaq_status_code_t (*optional_fact)(rodaq_interface_context_t*, uint64_t*, rodaq_error_t*);
} domain_operations_t;
#else
typedef rodaq_acquisition_interface_vtable_t domain_operations_t;
#endif
#endif

#if FIXTURE_MINOR > 0
_Static_assert(
    offsetof(domain_operations_t, optional_fact) >= DOMAIN_REQUIRED_PREFIX, "Operation tail only");
#endif
#endif
