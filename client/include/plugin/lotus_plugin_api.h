#ifndef LOTUS_PLUGIN_API_H
#define LOTUS_PLUGIN_API_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LOTUS_PLUGIN_API_VERSION_MAJOR 1
#define LOTUS_PLUGIN_API_VERSION_MINOR 0

/* Status Return Codes */
#define LOTUS_OK 0
#define LOTUS_ERR_GENERIC 1
#define LOTUS_ERR_VERSION_MISMATCH 2
#define LOTUS_ERR_INVALID_ARGUMENT 3
#define LOTUS_ERR_ALREADY_INITIALIZED 4

/* Log Levels */
#define LOTUS_LOG_DEBUG 0
#define LOTUS_LOG_INFO 1
#define LOTUS_LOG_WARN 2
#define LOTUS_LOG_ERROR 3

/* Plugin Metadata Structure */
typedef struct {
    uint32_t api_version_major;
    uint32_t api_version_minor;
    const char *id;          /* Unique plugin ID (e.g. "com.example.wordcount") */
    const char *name;        /* Human-readable name (e.g. "Word Count") */
    const char *version;     /* Semantic version (e.g. "1.0.0") */
    const char *author;      /* Author name/handle */
    const char *description; /* Short summary of functionality */
} lotus_plugin_info_t;

/* Command Callback Prototype */
typedef void (*lotus_command_callback_t)(void *user_data);

/* Host Context and Function Pointers Table */
typedef struct {
    uint32_t api_version_major;
    uint32_t api_version_minor;

    /* Query vault and editor state */
    const char *(*get_vault_root)(void *host_ctx);
    const char *(*get_active_note_path)(void *host_ctx);
    const char *(*get_active_note_content)(void *host_ctx);

    /* Command registration */
    int (*register_command)(void *host_ctx,
                            const char *command_id,
                            const char *title,
                            lotus_command_callback_t callback,
                            void *user_data);

    /* Logging */
    void (*log_message)(void *host_ctx, int level, const char *message);

} lotus_host_api_t;

/*
 * Required Entry Points:
 * Every dynamic plugin library (.so, .dylib, .dll) must export these symbols.
 */
#if defined(_WIN32) || defined(__CYGWIN__)
  #define LOTUS_PLUGIN_EXPORT __declspec(dllexport)
#else
  #define LOTUS_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif

LOTUS_PLUGIN_EXPORT int lotus_plugin_init(const lotus_host_api_t *host, void *host_ctx, lotus_plugin_info_t *out_info);
LOTUS_PLUGIN_EXPORT void lotus_plugin_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* LOTUS_PLUGIN_API_H */
