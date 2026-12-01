#include "plugin/plugin_manager.hpp"

#include <QFileInfo>
#include <QDebug>

namespace plugin {

PluginManager::PluginManager(QObject *parent)
    : QObject(parent)
{
    m_host_api.api_version_major = LOTUS_PLUGIN_API_VERSION_MAJOR;
    m_host_api.api_version_minor = LOTUS_PLUGIN_API_VERSION_MINOR;
    m_host_api.get_vault_root = hostGetVaultRoot;
    m_host_api.get_active_note_path = hostGetActiveNotePath;
    m_host_api.get_active_note_content = hostGetActiveNoteContent;
    m_host_api.register_command = hostRegisterCommand;
    m_host_api.log_message = hostLogMessage;
}

PluginManager::~PluginManager() {
    unloadAll();
}

void PluginManager::setVaultRoot(const QString &root) {
    m_vault_root = root;
    m_vault_root_utf8 = m_vault_root.toUtf8();
}

void PluginManager::setActiveNote(const QString &rel_path, const QString &content) {
    m_active_note_path = rel_path;
    m_active_note_content = content;
    m_active_note_path_utf8 = m_active_note_path.toUtf8();
    m_active_note_content_utf8 = m_active_note_content.toUtf8();
}

bool PluginManager::loadPlugin(const QString &library_path, QString *out_error) {
    QFileInfo fi(library_path);
    if (!fi.exists()) {
        if (out_error) *out_error = QStringLiteral("Plugin library does not exist: ") + library_path;
        return false;
    }

    auto lib = std::make_shared<QLibrary>(library_path);
    if (!lib->load()) {
        if (out_error) *out_error = QStringLiteral("Failed to load library: ") + lib->errorString();
        return false;
    }

    typedef int (*InitFunc)(const lotus_host_api_t *, void *, lotus_plugin_info_t *);
    typedef void (*ShutdownFunc)(void);

    auto init_fn = reinterpret_cast<InitFunc>(lib->resolve("lotus_plugin_init"));
    if (!init_fn) {
        if (out_error) *out_error = QStringLiteral("Missing required symbol 'lotus_plugin_init'");
        lib->unload();
        return false;
    }

    auto shutdown_fn = reinterpret_cast<ShutdownFunc>(lib->resolve("lotus_plugin_shutdown"));

    int initial_cmd_count = m_commands.size();
    lotus_plugin_info_t info = {};
    int res = init_fn(&m_host_api, this, &info);
    if (res != LOTUS_OK) {
        if (out_error) *out_error = QStringLiteral("Plugin initialization returned error code: %1").arg(res);
        lib->unload();
        return false;
    }

    if (info.api_version_major != LOTUS_PLUGIN_API_VERSION_MAJOR) {
        if (out_error) {
            *out_error = QStringLiteral("Plugin API version mismatch: expected major %1, got %2")
                .arg(LOTUS_PLUGIN_API_VERSION_MAJOR)
                .arg(info.api_version_major);
        }
        if (shutdown_fn) shutdown_fn();
        lib->unload();
        return false;
    }

    QString plugin_id = QString::fromUtf8(info.id ? info.id : "");
    if (plugin_id.isEmpty()) {
        plugin_id = fi.baseName();
    }

    // Associate commands registered during init with this plugin_id
    for (int i = initial_cmd_count; i < m_commands.size(); ++i) {
        m_commands[i].plugin_id = plugin_id;
    }

    if (isPluginLoaded(plugin_id)) {
        if (out_error) *out_error = QStringLiteral("Plugin with ID '%1' is already loaded").arg(plugin_id);
        if (shutdown_fn) shutdown_fn();
        lib->unload();
        return false;
    }

    PluginMetadata meta;
    meta.id = plugin_id;
    meta.name = QString::fromUtf8(info.name ? info.name : info.id);
    meta.version = QString::fromUtf8(info.version ? info.version : "0.0.1");
    meta.author = QString::fromUtf8(info.author ? info.author : "Unknown");
    meta.description = QString::fromUtf8(info.description ? info.description : "");
    meta.library_path = library_path;

    LoadedPlugin loaded;
    loaded.metadata = meta;
    loaded.library = std::move(lib);
    loaded.shutdown_fn = shutdown_fn;

    m_plugins.append(std::move(loaded));
    emit pluginLoaded(meta);
    return true;
}

bool PluginManager::unloadPlugin(const QString &plugin_id) {
    for (int i = 0; i < m_plugins.size(); ++i) {
        if (m_plugins[i].metadata.id == plugin_id) {
            if (m_plugins[i].shutdown_fn) {
                m_plugins[i].shutdown_fn();
            }

            // Remove commands registered by this plugin
            for (int c = m_commands.size() - 1; c >= 0; --c) {
                if (m_commands[c].plugin_id == plugin_id) {
                    m_commands.removeAt(c);
                }
            }

            if (m_plugins[i].library) {
                m_plugins[i].library->unload();
            }

            m_plugins.removeAt(i);
            emit pluginUnloaded(plugin_id);
            return true;
        }
    }
    return false;
}

void PluginManager::unloadAll() {
    for (int i = m_plugins.size() - 1; i >= 0; --i) {
        if (m_plugins[i].shutdown_fn) {
            m_plugins[i].shutdown_fn();
        }
        if (m_plugins[i].library) {
            m_plugins[i].library->unload();
        }
    }
    m_plugins.clear();
    m_commands.clear();
}

QList<PluginMetadata> PluginManager::loadedPlugins() const {
    QList<PluginMetadata> list;
    list.reserve(m_plugins.size());
    for (const auto &p : m_plugins) {
        list.append(p.metadata);
    }
    return list;
}

QList<PluginCommand> PluginManager::registeredCommands() const {
    return m_commands;
}

bool PluginManager::isPluginLoaded(const QString &plugin_id) const {
    for (const auto &p : m_plugins) {
        if (p.metadata.id == plugin_id) return true;
    }
    return false;
}

const char *PluginManager::hostGetVaultRoot(void *host_ctx) {
    auto *self = static_cast<PluginManager *>(host_ctx);
    return self ? self->m_vault_root_utf8.constData() : "";
}

const char *PluginManager::hostGetActiveNotePath(void *host_ctx) {
    auto *self = static_cast<PluginManager *>(host_ctx);
    return self ? self->m_active_note_path_utf8.constData() : "";
}

const char *PluginManager::hostGetActiveNoteContent(void *host_ctx) {
    auto *self = static_cast<PluginManager *>(host_ctx);
    return self ? self->m_active_note_content_utf8.constData() : "";
}

int PluginManager::hostRegisterCommand(void *host_ctx,
                                       const char *command_id,
                                       const char *title,
                                       lotus_command_callback_t callback,
                                       void *user_data)
{
    auto *self = static_cast<PluginManager *>(host_ctx);
    if (!self || !command_id || !callback) return LOTUS_ERR_INVALID_ARGUMENT;

    QString p_id = self->m_plugins.isEmpty() ? QStringLiteral("anonymous") : self->m_plugins.last().metadata.id;

    PluginCommand cmd;
    cmd.plugin_id = p_id;
    cmd.command_id = QString::fromUtf8(command_id);
    cmd.title = QString::fromUtf8(title ? title : command_id);
    cmd.callback = [callback, user_data]() {
        callback(user_data);
    };

    self->m_commands.append(cmd);
    emit self->commandRegistered(cmd);
    return LOTUS_OK;
}

void PluginManager::hostLogMessage(void *host_ctx, int level, const char *message) {
    auto *self = static_cast<PluginManager *>(host_ctx);
    if (self && message) {
        emit self->logMessage(level, QString::fromUtf8(message));
    }
}

} // namespace plugin
