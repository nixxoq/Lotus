#pragma once

#include <QString>
#include <QStringList>
#include <QJsonObject>

namespace core {

struct MigrationReport {
    bool success{false};
    QString source_path;
    QString target_path;
    int hotkeys_imported{0};
    int preferences_imported{0};
    QStringList warnings;
    QJsonObject migrated_settings;
};

class ObsidianMigration {
public:
    // Checks whether an Obsidian configuration (.obsidian) exists in the vault
    static bool canMigrate(const QString &vault_root);

    // Translates .obsidian configuration non-destructively to .lotus/settings.json
    static MigrationReport migrate(const QString &vault_root, bool overwrite_existing = true);
};

} // namespace core
