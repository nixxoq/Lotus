#include "core/frontmatter.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>
#include <yaml.h>

namespace core {
namespace {


qsizetype lineEnd(const QString &text, qsizetype from) {
    const auto stop = text.indexOf(u'\n', from);
    return stop < 0 ? text.size() : stop;
}

QString flowValue(const QStringList &values) {
    return QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(values)).toJson(QJsonDocument::Compact));
}

QString quoted(const QString &value) {
    const auto array = flowValue({value});
    return array.mid(1, array.size() - 2);
}

} // namespace

QString propertyName(Property property) {
    switch (property) {
    case Property::Title: return QStringLiteral("title");
    case Property::Aliases: return QStringLiteral("aliases");
    case Property::Tags: return QStringLiteral("tags");
    }
    return {};
}

Frontmatter parseFrontmatter(const QString &text) {
    Frontmatter result;
    const auto bom = text.startsWith(QChar(0xfeff)) ? 1 : 0;
    const auto firstEnd = lineEnd(text, bom);
    if (QStringView(text).mid(bom, firstEnd - bom).trimmed() != u"---") return result;
    if (firstEnd >= text.size()) return result;

    result.yamlBegin = firstEnd + 1;
    for (auto line = result.yamlBegin; line < text.size();) {
        const auto end = lineEnd(text, line);
        const auto marker = QStringView(text).mid(line, end - line);
        if (!marker.isEmpty() && !marker.front().isSpace() && marker.trimmed() == u"---") {
            result.yamlEnd = line;
            result.bodyStart = qMin(end + 1, text.size());
            break;
        }
        line = end + 1;
    }
    if (!result.bodyStart) {
        result.error = QStringLiteral("Missing closing frontmatter delimiter.");
        return result;
    }

    const auto yaml = QStringView(text).mid(result.yamlBegin, result.yamlEnd - result.yamlBegin);
    const auto bytes = yaml.toUtf8();
    yaml_parser_t parser;
    if (!yaml_parser_initialize(&parser)) {
        result.error = QStringLiteral("Could not initialize YAML parser.");
        return result;
    }
    yaml_parser_set_input_string(&parser, reinterpret_cast<const unsigned char *>(bytes.constData()), size_t(bytes.size()));
    QList<qsizetype> offsets;
    offsets.reserve(yaml.size() + 1);
    for (qsizetype i = 0; i < yaml.size(); ++i) {
        offsets.append(result.yamlBegin + i);
        if (yaml[i].isHighSurrogate() && i + 1 < yaml.size() && yaml[i + 1].isLowSurrogate()) ++i;
    }
    offsets.append(result.yamlEnd);
    const auto offset = [&](yaml_mark_t mark) {
        return mark.index < size_t(offsets.size()) ? offsets[qsizetype(mark.index)] : result.yamlEnd;
    };

    // The event stream keeps aliases at their source location instead of expanding them.
    int depth = 0;
    bool foundRoot = false;
    bool topKey = true;
    bool foundDocument = false;
    bool finished = false;
    PropertyValue *field = nullptr;
    QSet<QString> keys;
    QSet<QByteArray> anchors;
    while (!finished && result.error.isEmpty()) {
        yaml_event_t event;
        if (!yaml_parser_parse(&parser, &event)) {
            result.error = QString::fromUtf8(parser.problem ? parser.problem : "Invalid YAML");
            result.errorOffset = offset(parser.problem_mark);
            break;
        }
        const auto type = event.type;
        const auto begin = offset(event.start_mark);
        const auto end = offset(event.end_mark);
        const bool mapping = type == YAML_MAPPING_START_EVENT;
        const bool sequence = type == YAML_SEQUENCE_START_EVENT;
        const bool start = mapping || sequence;
        const bool stop = type == YAML_MAPPING_END_EVENT || type == YAML_SEQUENCE_END_EVENT;
        const bool simple = type == YAML_SCALAR_EVENT;
        const bool node = start || simple || type == YAML_ALIAS_EVENT;
        const yaml_char_t *anchor = simple ? event.data.scalar.anchor :
            mapping ? event.data.mapping_start.anchor : sequence ? event.data.sequence_start.anchor : nullptr;
        if (anchor) anchors.insert(reinterpret_cast<const char *>(anchor));
        if (type == YAML_ALIAS_EVENT &&
                !anchors.contains(reinterpret_cast<const char *>(event.data.alias.anchor)))
            result.error = QStringLiteral("Undefined YAML alias.");
        const auto eventScalar = [&] {
            return QString::fromUtf8(reinterpret_cast<const char *>(event.data.scalar.value),
                                     qsizetype(event.data.scalar.length));
        };
        if (type == YAML_DOCUMENT_START_EVENT) {
            if (foundDocument) result.error = QStringLiteral("Frontmatter must contain a single YAML document.");
            foundDocument = true;
        } else if (node && !foundRoot) {
            foundRoot = true;
            if (!mapping && !(simple && eventScalar().isEmpty()))
                result.error = QStringLiteral("Frontmatter must be a YAML mapping.");
            if (mapping && event.data.mapping_start.style == YAML_FLOW_MAPPING_STYLE)
                for (auto &value : result.values) value.editable = false;
        } else if (node && depth == 1 && topKey) {
            field = nullptr;
            if (simple) {
                const auto key = eventScalar();
                if (keys.contains(key)) result.error = QStringLiteral("Duplicate frontmatter key: %1").arg(key);
                keys.insert(key);
                for (auto property : {Property::Title, Property::Aliases, Property::Tags}) {
                    if (key != propertyName(property)) continue;
                    field = &result.values[size_t(property)];
                    field->keyEnd = end;
                    if (event.data.scalar.anchor || event.data.scalar.tag) field->editable = false;
                }
            }
            topKey = false;
        } else if (node && depth == 1) {
            if (field) {
                field->begin = begin;
                field->end = end;
                if (simple) {
                    const auto value = eventScalar();
                    if (!value.isEmpty()) field->values.append(value);
                    field->editable &= !event.data.scalar.anchor && !event.data.scalar.tag &&
                        event.data.scalar.style != YAML_LITERAL_SCALAR_STYLE &&
                        event.data.scalar.style != YAML_FOLDED_SCALAR_STYLE;
                } else if (sequence && field != &result.values[size_t(Property::Title)]) {
                    field->blockList = event.data.sequence_start.style == YAML_BLOCK_SEQUENCE_STYLE;
                    field->editable &= !event.data.sequence_start.anchor && !event.data.sequence_start.tag;
                } else {
                    field->editable = false;
                }
            }
            topKey = true;
            if (!sequence) field = nullptr;
        } else if (node && depth == 2 && field) {
            if (simple) {
                field->values.append(eventScalar());
                field->end = end;
                field->editable &= !event.data.scalar.anchor && !event.data.scalar.tag &&
                    event.data.scalar.style != YAML_LITERAL_SCALAR_STYLE &&
                    event.data.scalar.style != YAML_FOLDED_SCALAR_STYLE;
            } else {
                field->editable = false;
            }
        } else if (stop && depth == 2 && field) {
            if (!field->blockList) field->end = end;
            field = nullptr;
        }
        if (start) ++depth;
        if (stop) --depth;
        if (!result.error.isEmpty()) result.errorOffset = begin;
        finished = type == YAML_STREAM_END_EVENT;
        yaml_event_delete(&event);
    }
    yaml_parser_delete(&parser);
    return result;
}

std::optional<PropertyEdit> editProperty(const QString &text, const Frontmatter &frontmatter,
                                         Property property, const QStringList &values) {
    const auto &value = frontmatter.value(property);
    if (!value.editable || !frontmatter.error.isEmpty() || values == value.values) return std::nullopt;

    const bool isTitle = property == Property::Title;
    const auto encoded = isTitle ? quoted(values.value(0)) : flowValue(values);
    const auto record = propertyName(property) + QStringLiteral(": ") + encoded + u'\n';
    if (!frontmatter.bodyStart) {
        const auto begin = text.startsWith(QChar(0xfeff)) ? 1 : 0;
        return PropertyEdit{begin, begin, QStringLiteral("---\n") + record + QStringLiteral("---\n")};
    }
    if (value.begin < 0) return PropertyEdit{frontmatter.yamlEnd, frontmatter.yamlEnd, record};

    auto begin = value.begin;
    QString replacement = encoded;
    const auto original = QStringView(text).mid(begin, value.end - begin);
    if (original.contains(u'\n') && original.contains(u'#')) return std::nullopt;
    if (value.blockList) {
        const auto indent = begin - (text.lastIndexOf(u'\n', begin - 1) + 1);
        if (values.isEmpty()) {
            const auto colon = text.indexOf(u':', value.keyEnd);
            if (colon < 0 || colon >= begin || !QStringView(text).mid(colon + 1, begin - colon - 1).trimmed().isEmpty())
                return std::nullopt;
            begin = colon + 1;
            replacement.prepend(u' ');
        } else {
            QStringList entries;
            for (const auto &entry : values) entries.append(QStringLiteral("- ") + quoted(entry));
            replacement = entries.join(u'\n' + QString(indent, u' '));
        }
    } else if (begin == value.end && begin > 0 && !text[begin - 1].isSpace()) {
        if (text[begin - 1] != u':') return std::nullopt;
        replacement.prepend(u' ');
    }
    return PropertyEdit{begin, value.end, replacement};
}

} // namespace core
