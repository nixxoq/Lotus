#include "core/vault.hpp"
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace core {

Vault::Vault(const QString &root_path) {
    open(root_path);
}

bool Vault::open(const QString &root_path) {
    QDir dir(root_path);
    if (!dir.exists()) {
        return false;
    }
    m_root_path = dir.canonicalPath();
    return true;
}

void Vault::close() {
    m_root_path.clear();
}

bool Vault::checkLegacyMetadata(QString *error_message) const {
    error_message->clear();
    if (m_root_path.isEmpty()) {
        *error_message = QStringLiteral("Cannot inspect a closed vault");
        return false;
    }
    for (const auto &part : m_root_path.split('/', Qt::SkipEmptyParts)) {
        const auto folded = part.toCaseFolded();
        if (folded == u".kb" || folded == u".lotus" || folded == u".obsidian") {
            *error_message = QStringLiteral("A metadata directory cannot be opened as a Lotus vault");
            return false;
        }
    }
    struct Descriptor {
        int fd;
        ~Descriptor() { if (fd >= 0) ::close(fd); }
    } directory{::open("/", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
    const auto fail = [&] {
        *error_message = QStringLiteral("Cannot safely inspect legacy vault metadata: ")
            + QString::fromLocal8Bit(std::strerror(errno));
        return false;
    };
    if (m_root_path.isEmpty()) { *error_message = QStringLiteral("The vault is closed."); return false; }
    if (directory.fd < 0) return fail();
    for (const auto &part : m_root_path.split(u'/', Qt::SkipEmptyParts)) {
        const auto name = QFile::encodeName(part);
        const int next = ::openat(directory.fd, name.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0) return fail();
        const int old = directory.fd;
        directory.fd = next;
        if (::close(old) != 0) return fail();
    }
    struct stat status{};
    if (::fstatat(directory.fd, ".kb", &status, AT_SYMLINK_NOFOLLOW) == 0) {
        *error_message = QStringLiteral("This folder contains legacy .kb data. Save or export pending edits "
            "with the previous application and prepare a clean folder for Lotus. Legacy data was left unchanged.");
        return false;
    }
    if (errno != ENOENT) return fail();
    const int fd = directory.fd;
    directory.fd = -1;
    return ::close(fd) == 0 || fail();
}

QString Vault::name() const {
    if (m_root_path.isEmpty()) return QString();
    return QFileInfo(m_root_path).fileName();
}

QString Vault::relativePath(const QString &absolute_path) const {
    if (m_root_path.isEmpty() || !QDir::isAbsolutePath(absolute_path)) return {};
    const QString relative = QDir(m_root_path).relativeFilePath(absolute_path);
    QString resolved;
    if (!resolvePath(relative, &resolved)) return {};
    if (QDir::cleanPath(absolute_path) != resolved) return {};
    return normalizePath(relative);
}

QString Vault::absolutePath(const QString &relative_path) const {
    QString resolved;
    resolvePath(relative_path, &resolved);
    return resolved;
}

bool Vault::resolvePath(const QString &relative_path, QString *absolute_path,
                        QString *error_message) const {
    if (absolute_path) absolute_path->clear();
    if (error_message) error_message->clear();
    const auto reject = [&](const QString &message) {
        if (error_message) *error_message = message;
        return false;
    };
    if (m_root_path.isEmpty()) return reject(QStringLiteral("Vault is not open"));
    QString path = relative_path;
    path.replace(QLatin1Char('\\'), QLatin1Char('/'));
    if (path.isEmpty() || QDir::isAbsolutePath(path) || path.contains(QChar::Null)
        || (path.size() >= 2 && path.at(1) == QLatin1Char(':'))
        || QString::fromUtf8(path.toUtf8()) != path) {
        return reject(QStringLiteral("Invalid relative vault path"));
    }
    const QStringList parts = path.split(QLatin1Char('/'));
    QString current = m_root_path;
    for (qsizetype index = 0; index < parts.size(); ++index) {
        const QString part = parts.at(index).normalized(QString::NormalizationForm_C);
        if (part.isEmpty() || part == QLatin1String(".") || part == QLatin1String("..")) {
            return reject(QStringLiteral("Path traversal is not allowed"));
        }
        const auto folded = part.toCaseFolded();
        if (folded == QLatin1String(".lotus") || folded == QLatin1String(".kb") || folded == QLatin1String(".obsidian")) {
            return reject(QStringLiteral("Vault metadata is not a document path"));
        }
        QString actual = part;
        int matches = 0;
        const QDir directory(current);
        const auto entries = directory.entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
        for (const QString &entry : entries) {
            if (entry.normalized(QString::NormalizationForm_C) == part) {
                actual = entry;
                ++matches;
            }
        }
        if (matches > 1) return reject(QStringLiteral("Unicode-normalized path collision: %1").arg(part));
        current = directory.filePath(actual);
        const QFileInfo info(current);
        if (info.isSymLink()) return reject(QStringLiteral("Symlink paths are not allowed: %1").arg(part));
        if (info.exists() && index + 1 < parts.size() && !info.isDir()) {
            return reject(QStringLiteral("Path component is not a directory: %1").arg(part));
        }
    }
    if (absolute_path) *absolute_path = current;
    return true;
}

bool Vault::readFile(const QString &relative_path, QByteArray *bytes, QString *error_message, qint64 maximum_bytes) const {
    bytes->clear();
    if (error_message) error_message->clear();
    QString path;
    if (!resolvePath(relative_path, &path, error_message)) return false;
    const auto fail = [&](const QString &operation) {
        if (error_message) *error_message = operation + QStringLiteral(": ") + QString::fromLocal8Bit(std::strerror(errno));
        bytes->clear();
        return false;
    };
    struct Descriptor {
        int value;
        ~Descriptor() { if (value >= 0) ::close(value); }
    };
    Descriptor directory{::open("/", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
    if (directory.value < 0) return fail(QStringLiteral("Cannot open the filesystem root"));
    const auto parts = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (qsizetype index = 0; index + 1 < parts.size(); ++index) {
        const auto name = QFile::encodeName(parts[index]);
        Descriptor next{::openat(directory.value, name.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
        if (next.value < 0) return fail(QStringLiteral("Cannot safely open %1").arg(relative_path));
        const int old = directory.value;
        directory.value = next.value;
        next.value = -1;
        if (::close(old) != 0) return fail(QStringLiteral("Cannot close directory"));
    }
    const auto name = QFile::encodeName(parts.last());
    Descriptor file{::openat(directory.value, name.constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
    if (file.value < 0) return fail(QStringLiteral("Cannot safely read %1").arg(relative_path));
    struct stat status{};
    if (::fstat(file.value, &status) != 0) return fail(QStringLiteral("Cannot inspect the note"));
    if (!S_ISREG(status.st_mode)) {
        if (error_message) *error_message = QStringLiteral("The note is not a regular file");
        return false;
    }
    if (maximum_bytes >= 0 && status.st_size > maximum_bytes) {
        if (error_message) *error_message = QStringLiteral("File exceeds the read limit");
        return false;
    }
    char buffer[65536];
    for (;;) {
        const auto count = ::read(file.value, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return fail(QStringLiteral("Cannot read %1").arg(relative_path));
        if (count == 0) break;
        if (maximum_bytes >= 0 && bytes->size() + count > maximum_bytes) {
            bytes->clear();
            if (error_message) *error_message = QStringLiteral("File grew past the read limit");
            return false;
        }
        bytes->append(buffer, count);
    }
    const int fd = file.value;
    file.value = -1;
    if (::close(fd) != 0) return fail(QStringLiteral("Cannot close the note"));
    const int parent = directory.value;
    directory.value = -1;
    if (::close(parent) != 0) return fail(QStringLiteral("Cannot close directory"));
    return true;
}

bool Vault::fileExists(const QString &relative_path, bool *exists, QString *error_message) const {
    *exists = false;
    if (error_message) error_message->clear();
    QString path;
    if (!resolvePath(relative_path, &path, error_message)) return false;
    const auto fail = [&](const QString &operation) {
        if (error_message) *error_message = operation + QStringLiteral(": ") + QString::fromLocal8Bit(std::strerror(errno));
        return false;
    };
    struct Descriptor {
        int value;
        ~Descriptor() { if (value >= 0) ::close(value); }
    };
    Descriptor directory{::open("/", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
    if (directory.value < 0) return fail(QStringLiteral("Cannot open the filesystem root"));
    const auto parts = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    const auto root_parts = m_root_path.split(QLatin1Char('/'), Qt::SkipEmptyParts).size();
    const auto finish = [&] {
        const int fd = directory.value;
        directory.value = -1;
        return ::close(fd) == 0 || fail(QStringLiteral("Cannot close directory"));
    };
    for (qsizetype index = 0; index + 1 < parts.size(); ++index) {
        const auto name = QFile::encodeName(parts[index]);
        Descriptor next{::openat(directory.value, name.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
        if (next.value < 0) {
            if (errno == ENOENT && index >= root_parts) return finish();
            return fail(QStringLiteral("Cannot safely inspect %1").arg(relative_path));
        }
        const int old = directory.value;
        directory.value = next.value;
        next.value = -1;
        if (::close(old) != 0) return fail(QStringLiteral("Cannot close directory"));
    }
    struct stat status{};
    const auto name = QFile::encodeName(parts.last());
    if (::fstatat(directory.value, name.constData(), &status, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) return finish();
        return fail(QStringLiteral("Cannot inspect %1").arg(relative_path));
    }
    if (!S_ISREG(status.st_mode)) {
        if (error_message) *error_message = QStringLiteral("The note is not a regular file (symlinks are refused)");
        return false;
    }
    if (!finish()) return false;
    *exists = true;
    return true;
}

QString Vault::normalizePath(const QString &path) {
    // Unicode Normalization Form C
    QString nfc = path.normalized(QString::NormalizationForm_C);
    // Replace backslashes with forward slashes
    nfc.replace(QLatin1Char('\\'), QLatin1Char('/'));
    // Collapse duplicate slashes
    while (nfc.contains(QLatin1String("//"))) {
        nfc.replace(QLatin1String("//"), QLatin1String("/"));
    }
    if (nfc.endsWith(QLatin1Char('/')) && nfc.length() > 1) {
        nfc.chop(1);
    }
    return nfc;
}

QStringList Vault::scanMarkdownFiles() const {
    QStringList files;
    if (m_root_path.isEmpty()) return files;

    QDirIterator it(m_root_path,
                    QStringList{QStringLiteral("*.md"), QStringLiteral("*.markdown")},
                    QDir::Files,
                    QDirIterator::Subdirectories);

    while (it.hasNext()) {
        QString abs_path = it.next();
        if (abs_path.contains(QStringLiteral("/.lotus/")) || abs_path.contains(QStringLiteral("/.kb/")) || abs_path.contains(QStringLiteral("/.obsidian/"))) {
            continue;
        }
        const QString relative = relativePath(abs_path);
        if (!relative.isEmpty()) files.append(relative);
    }
    return files;
}

QStringList Vault::scanAttachmentFiles() const {
    QStringList files;
    if (m_root_path.isEmpty()) return files;
    QDirIterator it(m_root_path, QDir::Files | QDir::Hidden | QDir::NoSymLinks,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const auto path = relativePath(it.next());
        if (path.isEmpty() || path.endsWith(QStringLiteral(".md"), Qt::CaseInsensitive)
            || path.endsWith(QStringLiteral(".markdown"), Qt::CaseInsensitive)) continue;
        bool exists = false;
        if (fileExists(path, &exists) && exists) files.append(path);
    }
    files.sort();
    return files;
}

} // namespace core
