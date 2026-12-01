#include "plugin/lotus_plugin_api.h"
#include <string.h>

static const lotus_host_api_t *g_host = NULL;
static void *g_host_ctx = NULL;
static int g_command_executed = 0;
static int g_shutdown_called = 0;

static void on_count_words(void *user_data) {
    (void)user_data;
    g_command_executed = 1;
    if (g_host && g_host->log_message) {
        g_host->log_message(g_host_ctx, LOTUS_LOG_INFO, "Word count command invoked");
    }
}

LOTUS_PLUGIN_EXPORT int lotus_plugin_init(const lotus_host_api_t *host, void *host_ctx, lotus_plugin_info_t *out_info) {
    if (!host || !out_info) return LOTUS_ERR_INVALID_ARGUMENT;

    g_host = host;
    g_host_ctx = host_ctx;
    g_command_executed = 0;
    g_shutdown_called = 0;

    out_info->api_version_major = LOTUS_PLUGIN_API_VERSION_MAJOR;
    out_info->api_version_minor = LOTUS_PLUGIN_API_VERSION_MINOR;
    out_info->id = "sample.wordcounter";
    out_info->name = "Sample Word Counter";
    out_info->version = "1.0.0";
    out_info->author = "Knowledge Base Team";
    out_info->description = "Demonstration plugin verifying C-ABI boundary stability.";

    if (host->register_command) {
        host->register_command(host_ctx, "sample.count_words", "Count Words in Active Note", on_count_words, NULL);
    }

    if (host->log_message) {
        host->log_message(host_ctx, LOTUS_LOG_INFO, "Sample plugin registered command successfully");
    }

    return LOTUS_OK;
}

LOTUS_PLUGIN_EXPORT void lotus_plugin_shutdown(void) {
    g_shutdown_called = 1;
    if (g_host && g_host->log_message) {
        g_host->log_message(g_host_ctx, LOTUS_LOG_INFO, "Sample plugin shutting down");
    }
    g_host = NULL;
    g_host_ctx = NULL;
}

LOTUS_PLUGIN_EXPORT int get_test_command_executed(void) {
    return g_command_executed;
}

LOTUS_PLUGIN_EXPORT int get_test_shutdown_called(void) {
    return g_shutdown_called;
}
