#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LOTUS_CORE_ABI_VERSION 0x00010000

typedef enum LotusCoreErrorCode {
    LOTUS_CORE_OK = 0,
    LOTUS_CORE_ERR_NULL_POINTER = 1,
    LOTUS_CORE_ERR_INVALID_HANDLE = 2,
    LOTUS_CORE_ERR_INVALID_UTF8 = 3,
    LOTUS_CORE_ERR_DECODE_FAILED = 4,
    LOTUS_CORE_ERR_APPLY_FAILED = 5,
    LOTUS_CORE_ERR_PANIC = 6,
    LOTUS_CORE_ERR_BUFFER_TOO_SMALL = 7,
    LOTUS_CORE_ERR_INVALID_ARGUMENT = 8,
    LOTUS_CORE_ERR_UNKNOWN = 99
} LotusCoreErrorCode;

typedef struct LotusCoreByteBuffer {
    uint8_t* data;
    size_t length;
    size_t capacity;
} LotusCoreByteBuffer;

typedef struct LotusCoreStringBuffer {
    char* data;
    size_t length;
    size_t capacity;
} LotusCoreStringBuffer;

typedef struct LotusCoreDocumentHandle LotusCoreDocumentHandle;
typedef struct LotusCoreAwarenessHandle LotusCoreAwarenessHandle;

uint32_t lotus_core_abi_version(void);
const char* lotus_core_error_string(LotusCoreErrorCode code);
size_t lotus_core_last_error_message(char* out_buf, size_t buf_len);

void lotus_core_byte_buffer_free(LotusCoreByteBuffer* buf);
void lotus_core_string_buffer_free(LotusCoreStringBuffer* buf);

LotusCoreErrorCode lotus_core_document_create(
    uint64_t client_id,
    LotusCoreDocumentHandle** out_handle
);

LotusCoreErrorCode lotus_core_document_destroy(
    LotusCoreDocumentHandle* handle
);

LotusCoreErrorCode lotus_core_document_client_id(
    const LotusCoreDocumentHandle* handle,
    uint64_t* out_id
);

/* Text positions and lengths use UTF-16 code units, matching Qt. Ranges must
 * start and end at Unicode scalar boundaries; invalid ranges leave text intact. */
LotusCoreErrorCode lotus_core_document_insert_text(
    LotusCoreDocumentHandle* handle,
    const char* branch,
    uint32_t index,
    const char* chunk,
    size_t chunk_len
);

LotusCoreErrorCode lotus_core_document_delete_text(
    LotusCoreDocumentHandle* handle,
    const char* branch,
    uint32_t index,
    uint32_t len
);

/* Track a single local operation for undo/redo on this document handle. */
LotusCoreErrorCode lotus_core_document_apply_local_edit(
    LotusCoreDocumentHandle* handle,
    const char* branch,
    uint32_t index,
    uint32_t removed,
    const char* inserted,
    size_t inserted_len
);

typedef struct LotusCoreTextEdit {
    uint32_t index;
    uint32_t removed;
    const char* inserted;
    size_t inserted_len;
} LotusCoreTextEdit;

/* Ranges address the original text, sorted and non-overlapping. One undo item. */
LotusCoreErrorCode lotus_core_document_apply_local_edits(
    LotusCoreDocumentHandle* handle,
    const char* branch,
    const LotusCoreTextEdit* edits,
    size_t count
);

/* redo = 0 for undo, 1 for redo. out_changed is 0 for an empty history step. */
LotusCoreErrorCode lotus_core_document_local_history_step(
    LotusCoreDocumentHandle* handle,
    const char* branch,
    uint8_t redo,
    uint8_t* out_changed
);

/* Opaque presence anchor in the given text branch. associate_before = 1 sticks left,
 * 0 sticks right. Free out_anchor with lotus_core_byte_buffer_free. */
LotusCoreErrorCode lotus_core_document_create_text_anchor(
    const LotusCoreDocumentHandle* handle,
    const char* branch,
    uint32_t index,
    uint8_t associate_before,
    LotusCoreByteBuffer* out_anchor
);

/* out_resolved is 0 if the referenced CRDT item or expected branch is absent. */
LotusCoreErrorCode lotus_core_document_resolve_text_anchor(
    const LotusCoreDocumentHandle* handle,
    const char* branch,
    const uint8_t* anchor,
    size_t anchor_len,
    uint32_t* out_index,
    uint8_t* out_resolved
);

LotusCoreErrorCode lotus_core_document_get_text(
    const LotusCoreDocumentHandle* handle,
    const char* branch,
    LotusCoreStringBuffer* out_str
);

/* Returns UTF-16 code units, not UTF-8 bytes. */
LotusCoreErrorCode lotus_core_document_get_text_length(
    const LotusCoreDocumentHandle* handle,
    const char* branch,
    uint32_t* out_len
);

LotusCoreErrorCode lotus_core_document_state_vector(
    const LotusCoreDocumentHandle* handle,
    LotusCoreByteBuffer* out_buf
);

LotusCoreErrorCode lotus_core_document_encode_update(
    const LotusCoreDocumentHandle* handle,
    const uint8_t* state_vector_data,
    size_t state_vector_len,
    LotusCoreByteBuffer* out_buf
);

LotusCoreErrorCode lotus_core_document_apply_update(
    LotusCoreDocumentHandle* handle,
    const uint8_t* update_data,
    size_t update_len
);

/* Validate that a V1 update is a self-contained document snapshot. */
LotusCoreErrorCode lotus_core_validate_snapshot(const uint8_t* data, size_t length);

LotusCoreErrorCode lotus_core_awareness_create(
    const LotusCoreDocumentHandle* doc_handle,
    LotusCoreAwarenessHandle** out_handle
);

LotusCoreErrorCode lotus_core_awareness_destroy(
    LotusCoreAwarenessHandle* handle
);

LotusCoreErrorCode lotus_core_awareness_client_id(
    const LotusCoreAwarenessHandle* handle,
    uint64_t* out_id
);

LotusCoreErrorCode lotus_core_awareness_set_local_state(
    LotusCoreAwarenessHandle* handle,
    const char* json_str,
    size_t json_len
);

LotusCoreErrorCode lotus_core_awareness_get_local_state(
    const LotusCoreAwarenessHandle* handle,
    LotusCoreStringBuffer* out_str
);

LotusCoreErrorCode lotus_core_awareness_get_state_for_client(
    const LotusCoreAwarenessHandle* handle,
    uint64_t client_id,
    LotusCoreStringBuffer* out_str
);

LotusCoreErrorCode lotus_core_awareness_encode_update(
    const LotusCoreAwarenessHandle* handle,
    LotusCoreByteBuffer* out_buf
);

LotusCoreErrorCode lotus_core_awareness_apply_update(
    LotusCoreAwarenessHandle* handle,
    const uint8_t* update_data,
    size_t update_len
);

#ifdef __cplusplus
}
#endif
