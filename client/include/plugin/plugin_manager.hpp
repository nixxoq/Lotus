#pragma once

#include <QObject>
#include <QString>
#include <QList>
#include <QLibrary>
#include <functional>
#include <memory>
#include "plugin/lotus_plugin_api.h"

namespace plugin {

struct PluginCommand {
    QString plugin_id;
    QString command_id;
    QString title;
    std::function<void()> callback;
};

struct PluginMetadata {
    QString id;
    QString name;
    QString version;
    QString author;
    QString description;
    QString library_path;
};

class PluginManager : public QObject {
    Q_OBJECT

public:
    explicit PluginManager(QObject *parent = nullptr);
    ~PluginManager() override;

    void setVaultRoot(const QString &root);
    void setActiveNote(const QString &rel_path, const QString &content);

    bool loadPlugin(const QString &library_path, QString *out_error = nullptr);
    bool unloadPlugin(const QString &plugin_id);
    void unloadAll();

    QList<PluginMetadata> loadedPlugins() const;
    QList<PluginCommand> registeredCommands() const;
    bool isPluginLoaded(const QString &plugin_id) const;

signals:
    void pluginLoaded(const PluginMetadata &metadata);
    void pluginUnloaded(const QString &plugin_id);
    void commandRegistered(const PluginCommand &command);
    void logMessage(int level, const QString &message);

private:
    struct LoadedPlugin {
        PluginMetadata metadata;
        std::shared_ptr<QLibrary> library;
        void (*shutdown_fn)(void){nullptr};
        QList<QString> registered_command_ids;
    };

    static const char *hostGetVaultRoot(void *host_ctx);
    static const char *hostGetActiveNotePath(void *host_ctx);
    static const char *hostGetActiveNoteContent(void *host_ctx);
    static int hostRegisterCommand(void *host_ctx,
                                   const char *command_id,
                                   const char *title,
                                   lotus_command_callback_t callback,
                                   void *user_data);
    static void hostLogMessage(void *host_ctx, int level, const char *message);

    lotus_host_api_t m_host_api;

    QString m_vault_root;
    QString m_active_note_path;
    QString m_active_note_content;

    mutable QByteArray m_vault_root_utf8;
    mutable QByteArray m_active_note_path_utf8;
    mutable QByteArray m_active_note_content_utf8;

    QList<LoadedPlugin> m_plugins;
    QList<PluginCommand> m_commands;
    QString m_currently_loading_id;
};

} // namespace plugin
