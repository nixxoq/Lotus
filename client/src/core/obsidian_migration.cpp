#include "core/obsidian_migration.hpp"
#include "core/atomic_file.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QJsonParseError>

namespace core {

bool ObsidianMigration::canMigrate(const QString &vault_root) {
    if (vault_root.isEmpty()) return false;
    QDir obs_dir(vault_root + QStringLiteral("/.obsidian"));
    return obs_dir.exists();
}

static QString parseObsidianHotkey(const QJsonArray &bindings) {
    if (bindings.isEmpty() || !bindings[0].isObject()) {
        return QString();
    }
    QJsonObject obj = bindings[0].toObject();
    QJsonArray modifiers = obj[QStringLiteral("modifiers")].toArray();
    QString key = obj[QStringLiteral("key")].toString();

    QStringList parts;
    for (const auto &m : modifiers) {
        QString mod_str = m.toString();
        if (mod_str == QStringLiteral("Mod") || mod_str == QStringLiteral("Ctrl")) {
            parts.append(QStringLiteral("Ctrl"));
        } else if (mod_str == QStringLiteral("Shift")) {
            parts.append(QStringLiteral("Shift"));
        } else if (mod_str == QStringLiteral("Alt")) {
            parts.append(QStringLiteral("Alt"));
        } else if (mod_str == QStringLiteral("Meta")) {
            parts.append(QStringLiteral("Meta"));
        }
    }
    if (!key.isEmpty()) {
        parts.append(key);
    }
    return parts.join(QLatin1Char('+'));
}

MigrationReport ObsidianMigration::migrate(const QString &vault_root, bool overwrite_existing) {
    MigrationReport report;
    report.source_path = vault_root + QStringLiteral("/.obsidian");
    report.target_path = vault_root + QStringLiteral("/.lotus/settings.json");

    QDir obs_dir(report.source_path);
    if (!obs_dir.exists()) {
        report.success = false;
        report.warnings.append(QStringLiteral("Source .obsidian directory does not exist."));
        return report;
    }

    // Check if target settings already exists
    if (QFile::exists(report.target_path) && !overwrite_existing) {
        report.success = false;
        report.warnings.append(QStringLiteral("Target .lotus/settings.json already exists and overwrite is disabled."));
        return report;
    }

    QJsonObject root_obj;
    root_obj[QStringLiteral("schema_version")] = 1;
    root_obj[QStringLiteral("migrated_from")] = QStringLiteral("obsidian");

    // 1. Process app.json (preferences)
    QJsonObject prefs_obj;
    QString app_json_path = report.source_path + QStringLiteral("/app.json");
    if (QFile::exists(app_json_path)) {
        QFile file(app_json_path);
        if (file.open(QIODevice::ReadOnly)) {
            QJsonParseError err;
            QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &err);
            file.close();

            if (err.error == QJsonParseError::NoError && doc.isObject()) {
                QJsonObject app_obj = doc.object();
                if (app_obj.contains(QStringLiteral("attachmentFolderPath"))) {
                    prefs_obj[QStringLiteral("attachment_folder")] = app_obj[QStringLiteral("attachmentFolderPath")].toString();
                    ++report.preferences_imported;
                }
                if (app_obj.contains(QStringLiteral("newFileFolderPath"))) {
                    prefs_obj[QStringLiteral("new_file_folder")] = app_obj[QStringLiteral("newFileFolderPath")].toString();
                    ++report.preferences_imported;
                }
                if (app_obj.contains(QStringLiteral("livePreview"))) {
                    prefs_obj[QStringLiteral("live_preview")] = app_obj[QStringLiteral("livePreview")].toBool();
                    ++report.preferences_imported;
                }
                if (app_obj.contains(QStringLiteral("showLineNumber"))) {
                    prefs_obj[QStringLiteral("show_line_numbers")] = app_obj[QStringLiteral("showLineNumber")].toBool();
                    ++report.preferences_imported;
                }
                if (app_obj.contains(QStringLiteral("spellcheck"))) {
                    prefs_obj[QStringLiteral("spellcheck")] = app_obj[QStringLiteral("spellcheck")].toBool();
                    ++report.preferences_imported;
                }
                if (app_obj.contains(QStringLiteral("userIgnoreFilters"))) {
                    prefs_obj[QStringLiteral("ignore_filters")] = app_obj[QStringLiteral("userIgnoreFilters")].toArray();
                    ++report.preferences_imported;
                }
            } else {
                report.warnings.append(QStringLiteral("Failed to parse app.json: ") + err.errorString());
            }
        }
    }
    root_obj[QStringLiteral("vault_preferences")] = prefs_obj;

    // 2. Process hotkeys.json
    QJsonObject hotkeys_obj;
    QString hotkeys_json_path = report.source_path + QStringLiteral("/hotkeys.json");
    if (QFile::exists(hotkeys_json_path)) {
        QFile file(hotkeys_json_path);
        if (file.open(QIODevice::ReadOnly)) {
            QJsonParseError err;
            QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &err);
            file.close();

            if (err.error == QJsonParseError::NoError && doc.isObject()) {
                QJsonObject hk = doc.object();
                // Map common Obsidian commands to native actions
                static const QList<QPair<QString, QString>> mapping = {
                    {QStringLiteral("editor:save-file"), QStringLiteral("save")},
                    {QStringLiteral("editor:toggle-source"), QStringLiteral("toggle_preview")},
                    {QStringLiteral("graph:open"), QStringLiteral("toggle_graph")},
                    {QStringLiteral("switcher:open"), QStringLiteral("command_palette")},
                    {QStringLiteral("global-search:open"), QStringLiteral("search_notes")}
                };

                for (const auto &pair : mapping) {
                    if (hk.contains(pair.first)) {
                        QString shortcut = parseObsidianHotkey(hk[pair.first].toArray());
                        if (!shortcut.isEmpty()) {
                            hotkeys_obj[pair.second] = shortcut;
                            ++report.hotkeys_imported;
                        }
                    }
                }
            } else {
                report.warnings.append(QStringLiteral("Failed to parse hotkeys.json: ") + err.errorString());
            }
        }
    }
    root_obj[QStringLiteral("hotkeys")] = hotkeys_obj;

    // 3. Process core-plugins.json (feature toggles)
    QJsonObject features_obj;
    QString core_plugins_path = report.source_path + QStringLiteral("/core-plugins.json");
    if (QFile::exists(core_plugins_path)) {
        QFile file(core_plugins_path);
        if (file.open(QIODevice::ReadOnly)) {
            QJsonParseError err;
            QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &err);
            file.close();

            if (err.error == QJsonParseError::NoError) {
                if (doc.isArray()) {
                    for (const auto &val : doc.array()) {
                        features_obj[val.toString()] = true;
                    }
                } else if (doc.isObject()) {
                    features_obj = doc.object();
                }
            }
        }
    }
    root_obj[QStringLiteral("active_features")] = features_obj;

    // Write output to .lotus/settings.json atomically
    QDir lotus_dir(vault_root + QStringLiteral("/.lotus"));
    if (!lotus_dir.exists()) {
        lotus_dir.mkpath(QStringLiteral("."));
    }

    QJsonDocument out_doc(root_obj);
    QByteArray out_bytes = out_doc.toJson(QJsonDocument::Indented);

    SaveResult save_res = AtomicFile::writeAtomic(report.target_path, out_bytes);
    if (!save_res.success) {
        report.success = false;
        report.warnings.append(QStringLiteral("Failed to write .lotus/settings.json: ") + save_res.error_message);
        return report;
    }

    report.success = true;
    report.migrated_settings = root_obj;
    return report;
}

} // namespace core
