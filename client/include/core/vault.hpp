#pragma once

#include <QString>
#include <QStringList>
#include <QFileInfo>
#include <QByteArray>

namespace core {

class Vault {
public:
    Vault() = default;
    explicit Vault(const QString &root_path);

    bool open(const QString &root_path);
    bool checkLegacyMetadata(QString *error_message) const;
    void close();

    bool isOpen() const { return !m_root_path.isEmpty(); }
    QString rootPath() const { return m_root_path; }
    QString name() const;

    QString relativePath(const QString &absolute_path) const;
    QString absolutePath(const QString &relative_path) const;
    bool resolvePath(const QString &relative_path, QString *absolute_path,
                     QString *error_message = nullptr) const;
    bool readFile(const QString &relative_path, QByteArray *bytes, QString *error_message = nullptr,
                  qint64 maximum_bytes = -1) const;
    // False existence is returned only for ENOENT beneath an accessible, pinned vault root.
    bool fileExists(const QString &relative_path, bool *exists, QString *error_message = nullptr) const;
    QStringList scanMarkdownFiles() const;
    QStringList scanAttachmentFiles() const;

    static QString normalizePath(const QString &path);

private:
    QString m_root_path{};
};

} // namespace core
