#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CORE_ENGINE_ABI_VERSION 0x00010000

typedef enum CoreEngineErrorCode {
    CORE_ENGINE_OK = 0,
    CORE_ENGINE_ERR_NULL_POINTER = 1,
    CORE_ENGINE_ERR_INVALID_HANDLE = 2,
    CORE_ENGINE_ERR_INVALID_UTF8 = 3,
    CORE_ENGINE_ERR_DECODE_FAILED = 4,
    CORE_ENGINE_ERR_APPLY_FAILED = 5,
    CORE_ENGINE_ERR_PANIC = 6,
    CORE_ENGINE_ERR_BUFFER_TOO_SMALL = 7,
    CORE_ENGINE_ERR_INVALID_ARGUMENT = 8,
    CORE_ENGINE_ERR_UNKNOWN = 99
} CoreEngineErrorCode;

typedef struct CoreEngineByteBuffer {
    uint8_t* data;
    size_t length;
    size_t capacity;
} CoreEngineByteBuffer;

typedef struct CoreEngineStringBuffer {
    char* data;
    size_t length;
    size_t capacity;
} CoreEngineStringBuffer;

typedef struct CoreEngineDocumentHandle CoreEngineDocumentHandle;
typedef struct CoreEngineAwarenessHandle CoreEngineAwarenessHandle;

uint32_t core_engine_abi_version(void);
const char* core_engine_error_string(CoreEngineErrorCode code);
size_t core_engine_last_error_message(char* out_buf, size_t buf_len);

void core_engine_byte_buffer_free(CoreEngineByteBuffer* buf);
void core_engine_string_buffer_free(CoreEngineStringBuffer* buf);

CoreEngineErrorCode core_engine_document_create(
    uint64_t client_id,
    CoreEngineDocumentHandle** out_handle
);

CoreEngineErrorCode core_engine_document_destroy(
    CoreEngineDocumentHandle* handle
);

CoreEngineErrorCode core_engine_document_client_id(
    const CoreEngineDocumentHandle* handle,
    uint64_t* out_id
);

/* Text positions and lengths use UTF-16 code units, matching Qt. Ranges must
 * start and end at Unicode scalar boundaries; invalid ranges leave text intact. */
CoreEngineErrorCode core_engine_document_insert_text(
    CoreEngineDocumentHandle* handle,
    const char* branch,
    uint32_t index,
    const char* chunk,
    size_t chunk_len
);

CoreEngineErrorCode core_engine_document_delete_text(
    CoreEngineDocumentHandle* handle,
    const char* branch,
    uint32_t index,
    uint32_t len
);

/* Track a single local operation for undo/redo on this document handle. */
CoreEngineErrorCode core_engine_document_apply_local_edit(
    CoreEngineDocumentHandle* handle,
    const char* branch,
    uint32_t index,
    uint32_t removed,
    const char* inserted,
    size_t inserted_len
);

typedef struct CoreEngineTextEdit {
    uint32_t index;
    uint32_t removed;
    const char* inserted;
    size_t inserted_len;
} CoreEngineTextEdit;

/* Ranges address the original text, sorted and non-overlapping. One undo item. */
CoreEngineErrorCode core_engine_document_apply_local_edits(
    CoreEngineDocumentHandle* handle,
    const char* branch,
    const CoreEngineTextEdit* edits,
    size_t count
);

/* redo = 0 for undo, 1 for redo. out_changed is 0 for an empty history step. */
CoreEngineErrorCode core_engine_document_local_history_step(
    CoreEngineDocumentHandle* handle,
    const char* branch,
    uint8_t redo,
    uint8_t* out_changed
);

/* Opaque presence anchor in the given text branch. associate_before = 1 sticks left,
 * 0 sticks right. Free out_anchor with core_engine_byte_buffer_free. */
CoreEngineErrorCode core_engine_document_create_text_anchor(
    const CoreEngineDocumentHandle* handle,
    const char* branch,
    uint32_t index,
    uint8_t associate_before,
    CoreEngineByteBuffer* out_anchor
);

/* out_resolved is 0 if the referenced CRDT item or expected branch is absent. */
CoreEngineErrorCode core_engine_document_resolve_text_anchor(
    const CoreEngineDocumentHandle* handle,
    const char* branch,
    const uint8_t* anchor,
    size_t anchor_len,
    uint32_t* out_index,
    uint8_t* out_resolved
);

CoreEngineErrorCode core_engine_document_get_text(
    const CoreEngineDocumentHandle* handle,
    const char* branch,
    CoreEngineStringBuffer* out_str
);

/* Returns UTF-16 code units, not UTF-8 bytes. */
CoreEngineErrorCode core_engine_document_get_text_length(
    const CoreEngineDocumentHandle* handle,
    const char* branch,
    uint32_t* out_len
);

CoreEngineErrorCode core_engine_document_state_vector(
    const CoreEngineDocumentHandle* handle,
    CoreEngineByteBuffer* out_buf
);

CoreEngineErrorCode core_engine_document_encode_update(
    const CoreEngineDocumentHandle* handle,
    const uint8_t* state_vector_data,
    size_t state_vector_len,
    CoreEngineByteBuffer* out_buf
);

CoreEngineErrorCode core_engine_document_apply_update(
    CoreEngineDocumentHandle* handle,
    const uint8_t* update_data,
    size_t update_len
);

/* Validate that a V1 update is a self-contained document snapshot. */
CoreEngineErrorCode core_engine_validate_snapshot(const uint8_t* data, size_t length);

CoreEngineErrorCode core_engine_awareness_create(
    const CoreEngineDocumentHandle* doc_handle,
    CoreEngineAwarenessHandle** out_handle
);

CoreEngineErrorCode core_engine_awareness_destroy(
    CoreEngineAwarenessHandle* handle
);

CoreEngineErrorCode core_engine_awareness_client_id(
    const CoreEngineAwarenessHandle* handle,
    uint64_t* out_id
);

CoreEngineErrorCode core_engine_awareness_set_local_state(
    CoreEngineAwarenessHandle* handle,
    const char* json_str,
    size_t json_len
);

CoreEngineErrorCode core_engine_awareness_get_local_state(
    const CoreEngineAwarenessHandle* handle,
    CoreEngineStringBuffer* out_str
);

CoreEngineErrorCode core_engine_awareness_get_state_for_client(
    const CoreEngineAwarenessHandle* handle,
    uint64_t client_id,
    CoreEngineStringBuffer* out_str
);

CoreEngineErrorCode core_engine_awareness_encode_update(
    const CoreEngineAwarenessHandle* handle,
    CoreEngineByteBuffer* out_buf
);

CoreEngineErrorCode core_engine_awareness_apply_update(
    CoreEngineAwarenessHandle* handle,
    const uint8_t* update_data,
    size_t update_len
);

#ifdef __cplusplus
}
#endif
