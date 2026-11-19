#pragma once

#include <QString>
#include <QStringList>
#include <array>
#include <optional>

namespace core {

enum class Property { Title, Aliases, Tags };

struct PropertyValue {
    QStringList values;
    qsizetype begin{-1};
    qsizetype end{-1};
    qsizetype keyEnd{-1};
    bool editable{true};
    bool blockList{};
};

struct Frontmatter {
    qsizetype bodyStart{};
    qsizetype yamlBegin{};
    qsizetype yamlEnd{};
    qsizetype errorOffset{};
    QString error;
    std::array<PropertyValue, 3> values;

    const PropertyValue &value(Property property) const { return values[size_t(property)]; }
};

struct PropertyEdit {
    qsizetype begin;
    qsizetype end;
    QString text;
};

Frontmatter parseFrontmatter(const QString &text);
QString propertyName(Property property);
std::optional<PropertyEdit> editProperty(const QString &text, const Frontmatter &frontmatter,
                                         Property property, const QStringList &values);

} // namespace core
