#include "core/vault.hpp"
#include "core/windows_file.hpp"

#include <QFileInfo>
#include <QHash>

namespace core {
namespace {
using namespace winfile;
constexpr auto readerSharing = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
constexpr auto directorySharing = FILE_SHARE_READ | FILE_SHARE_WRITE;
constexpr char16_t kMarkdownExtension[] = u".md";
constexpr char16_t kMarkdownLongExtension[] = u".markdown";
constexpr char16_t kLegacyKbDir[] = u".kb";
constexpr qsizetype kDrivePrefixLength = 3;

QString pathKey(const QString &name) {
    return name.normalized(QString::NormalizationForm_C).toCaseFolded();
}

bool markdown(const QString &name) {
    return name.endsWith(QStringView(kMarkdownExtension), Qt::CaseInsensitive)
        || name.endsWith(QStringView(kMarkdownLongExtension), Qt::CaseInsensitive);
}

void scan(HANDLE parent, const QString &prefix, bool notes, QStringList *files) {
    QStringList names;
    if (!entries(parent, &names, nullptr)) return;
    QHash<QString, int> counts;
    for (const auto &name : names) ++counts[pathKey(name)];
    for (const auto &name : names) {
        if (!validName(name) || metadataName(name) || counts.value(pathKey(name)) != 1 ||
            (notes && name.startsWith(u'.'))) continue;
        const auto relative = prefix + name;
        auto child = openAt(parent, name, FILE_LIST_DIRECTORY | FILE_TRAVERSE, OpenMode::openExisting,
            directorySharing, true, nullptr);
        if (child) scan(child.get(), relative + u'/', notes, files);
        else if (markdown(name) == notes && openAt(parent, name, FILE_READ_ATTRIBUTES, OpenMode::openExisting,
                 readerSharing, false, nullptr)) files->append(Vault::normalizePath(relative));
    }
}
} // namespace

Vault::Vault(const QString &root_path) { open(root_path); }

bool Vault::open(const QString &root_path) {
    const auto directory = winfile::openDirectory(root_path, false, nullptr);
    if (!directory) return false;
    m_root_path = directory.path;
    return true;
}

void Vault::close() { m_root_path.clear(); }

QString Vault::name() const { return m_root_path.isEmpty() ? QString{} : QFileInfo(m_root_path).fileName(); }

bool Vault::checkLegacyMetadata(QString *error_message) const {
    if (error_message) error_message->clear();
    if (!isOpen()) return winfile::fail(error_message, QStringLiteral("Cannot inspect a closed vault"));
    for (const auto &part : m_root_path.mid(kDrivePrefixLength).split(u'/', Qt::SkipEmptyParts))
        if (winfile::metadataName(part)) return winfile::fail(error_message, QStringLiteral("A metadata directory cannot be opened as a Lotus vault"));
    const auto directory = winfile::openDirectory(m_root_path, false, error_message);
    QStringList names;
    if (!directory || !winfile::entries(directory.get(), &names, error_message)) return false;
    for (const auto &name : names) {
        if (name.compare(kLegacyKbDir, Qt::CaseInsensitive) == 0)
            return winfile::fail(error_message, QStringLiteral("This folder contains legacy .kb data. Save or export pending edits with the previous application and prepare a clean folder for Lotus. Legacy data was left unchanged."));
    }
    return true;
}

QString Vault::relativePath(const QString &absolute_path) const {
    const auto full = winfile::absolutePath(absolute_path);
    if (!winfile::within(m_root_path, full)) return {};
    const auto relative = full.mid(m_root_path.size() + (m_root_path.endsWith(u'/') ? 0 : 1));
    QString checked;
    if (!resolvePath(relative, &checked) || checked.compare(full, Qt::CaseInsensitive) != 0) return {};
    return normalizePath(relative);
}

QString Vault::absolutePath(const QString &relative_path) const {
    QString resolved;
    resolvePath(relative_path, &resolved);
    return resolved;
}

bool Vault::resolvePath(const QString &relative_path, QString *absolute_path, QString *error_message) const {
    if (absolute_path) absolute_path->clear();
    if (error_message) error_message->clear();
    if (!isOpen()) return winfile::fail(error_message, QStringLiteral("Vault is not open"));
    const auto parts = QDir::fromNativeSeparators(relative_path).split(u'/');
    for (const auto &part : parts)
        if (!winfile::validName(part) || winfile::metadataName(part))
            return winfile::fail(error_message, QStringLiteral("Invalid or private vault path: %1").arg(relative_path));
    auto directory = winfile::openDirectory(m_root_path, false, error_message);
    if (!directory) return false;
    auto resolved = m_root_path;
    bool missingAncestor = false;
    for (qsizetype index = 0; index < parts.size(); ++index) {
        const auto &part = parts.at(index);
        const auto key = pathKey(part);
        auto spelling = part.normalized(QString::NormalizationForm_C);
        if (!missingAncestor) {
            QStringList names;
            if (!winfile::entries(directory.get(), &names, error_message)) return false;
            QString actual;
            for (const auto &name : names) {
                if (pathKey(name) != key) continue;
                if (!actual.isEmpty()) return winfile::fail(error_message,
                    QStringLiteral("Case or Unicode path collision in the vault: %1").arg(part));
                actual = name;
            }
            const bool final = index + 1 == parts.size();
            if (!actual.isEmpty() && (!final || actual.compare(part, Qt::CaseInsensitive) != 0 || actual == part))
                spelling = actual;
            bool missing = false;
            QString directoryError;
            auto child = winfile::openAt(directory.get(), spelling, FILE_LIST_DIRECTORY | FILE_TRAVERSE,
                OpenMode::openExisting, directorySharing, true, &directoryError, &missing);
            if (child) directory.ancestors.push_back(std::move(child));
            else if (final) {
                bool missingFile = false;
                auto file = winfile::openAt(directory.get(), spelling, FILE_READ_ATTRIBUTES,
                    OpenMode::openExisting, readerSharing, false, error_message, &missingFile);
                if (!file && !missingFile) return false;
            } else if (missing) missingAncestor = true;
            else return winfile::fail(error_message, directoryError);
        }
        resolved = QDir(resolved).filePath(spelling);
    }
    if (absolute_path) *absolute_path = resolved;
    return true;
}

bool Vault::fileExists(const QString &relative_path, bool *exists, QString *error_message) const {
    *exists = false;
    QString path;
    if (!resolvePath(relative_path, &path, error_message)) return false;
    bool missing = false;
    const auto file = winfile::openRegular(path, FILE_READ_ATTRIBUTES, OPEN_EXISTING, readerSharing,
        false, error_message, &missing);
    *exists = bool(file);
    return *exists || missing;
}

bool Vault::readFile(const QString &relative_path, QByteArray *bytes, QString *error_message, qint64 maximum_bytes) const {
    bytes->clear();
    QString path;
    if (!resolvePath(relative_path, &path, error_message)) return false;
    const auto file = winfile::openRegular(path, GENERIC_READ, OPEN_EXISTING, readerSharing, false, error_message);
    if (!file) return false;
    winfile::Info info;
    if (!winfile::inspect(file.get(), &info, error_message)) return false;
    if (maximum_bytes >= 0 && info.size > quint64(maximum_bytes))
        return winfile::fail(error_message, QStringLiteral("File exceeds the read limit"));
    char buffer[65536];
    for (quint64 offset = 0; ; ) {
        DWORD count{};
        if (!winfile::readAt(file.get(), offset, buffer, sizeof(buffer), &count, error_message)) {
            bytes->clear();
            return false;
        }
        if (!count) return true;
        if (maximum_bytes >= 0 && offset + count > quint64(maximum_bytes)) {
            bytes->clear();
            return winfile::fail(error_message, QStringLiteral("File grew past the read limit"));
        }
        bytes->append(buffer, count);
        offset += count;
    }
}

QString Vault::normalizePath(const QString &path) {
    auto normalized = path.normalized(QString::NormalizationForm_C);
    normalized.replace(u'\\', u'/');
    while (normalized.contains(u"//")) normalized.replace(QLatin1String("//"), QLatin1String("/"));
    if (normalized.endsWith(u'/') && normalized.size() > 1) normalized.chop(1);
    return normalized;
}

QStringList Vault::scanMarkdownFiles() const {
    QStringList files;
    const auto root = winfile::openDirectory(m_root_path, false, nullptr);
    if (root) scan(root.get(), {}, true, &files);
    files.sort();
    return files;
}

QStringList Vault::scanAttachmentFiles() const {
    QStringList files;
    const auto root = winfile::openDirectory(m_root_path, false, nullptr);
    if (root) scan(root.get(), {}, false, &files);
    files.sort();
    return files;
}

} // namespace core
