#include "core/byte_preservation.hpp"

namespace core {

bool BytePreservation::isValidUtf8(const QByteArray &data) {
    const unsigned char *bytes = reinterpret_cast<const unsigned char*>(data.constData());
    qsizetype len = data.size();
    qsizetype i = 0;

    while (i < len) {
        unsigned char b0 = bytes[i];
        if (b0 <= 0x7F) {
            i += 1;
        } else if (b0 >= 0xC2 && b0 <= 0xDF) {
            if (i + 1 >= len) return false;
            unsigned char b1 = bytes[i + 1];
            if (b1 < 0x80 || b1 > 0xBF) return false;
            i += 2;
        } else if (b0 >= 0xE0 && b0 <= 0xEF) {
            if (i + 2 >= len) return false;
            unsigned char b1 = bytes[i + 1];
            unsigned char b2 = bytes[i + 2];
            if (b0 == 0xE0) {
                if (b1 < 0xA0 || b1 > 0xBF) return false;
            } else if (b0 == 0xED) {
                if (b1 < 0x80 || b1 > 0x9F) return false; // Exclude surrogates
            } else {
                if (b1 < 0x80 || b1 > 0xBF) return false;
            }
            if (b2 < 0x80 || b2 > 0xBF) return false;
            i += 3;
        } else if (b0 >= 0xF0 && b0 <= 0xF4) {
            if (i + 3 >= len) return false;
            unsigned char b1 = bytes[i + 1];
            unsigned char b2 = bytes[i + 2];
            unsigned char b3 = bytes[i + 3];
            if (b0 == 0xF0) {
                if (b1 < 0x90 || b1 > 0xBF) return false;
            } else if (b0 == 0xF4) {
                if (b1 < 0x80 || b1 > 0x8F) return false;
            } else {
                if (b1 < 0x80 || b1 > 0xBF) return false;
            }
            if (b2 < 0x80 || b2 > 0xBF) return false;
            if (b3 < 0x80 || b3 > 0xBF) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

FileEncodingInfo BytePreservation::analyze(const QByteArray &data) {
    FileEncodingInfo info;
    info.is_valid_utf8 = isValidUtf8(data);
    if (!info.is_valid_utf8) {
        info.error_message = QStringLiteral("File contains invalid or non-UTF-8 byte sequences. Opened in read-only mode.");
        return info;
    }

    qsizetype start = 0;
    if (data.size() >= 3 &&
        static_cast<unsigned char>(data[0]) == 0xEF &&
        static_cast<unsigned char>(data[1]) == 0xBB &&
        static_cast<unsigned char>(data[2]) == 0xBF) {
        info.has_utf8_bom = true;
        start = 3;
    }

    if (data.size() > start) {
        char last_char = data[data.size() - 1];
        if (last_char == '\n' || last_char == '\r') {
            info.has_trailing_newline = true;
        }
    }

    for (qsizetype i = start; i < data.size(); ++i) {
        char c = data[i];
        if (c == '\r') {
            if (i + 1 < data.size() && data[i + 1] == '\n') {
                info.crlf_count++;
                i++; // Skip the '\n'
            } else {
                info.cr_count++;
            }
        } else if (c == '\n') {
            info.lf_count++;
        }
    }

    int types_present = (info.crlf_count > 0 ? 1 : 0) +
                        (info.lf_count > 0 ? 1 : 0) +
                        (info.cr_count > 0 ? 1 : 0);

    if (types_present > 1) {
        info.line_ending = LineEnding::Mixed;
        if (info.crlf_count > info.lf_count && info.crlf_count > info.cr_count) {
            info.predominant_line_ending = LineEnding::CRLF;
        } else if (info.lf_count >= info.crlf_count && info.lf_count >= info.cr_count) {
            info.predominant_line_ending = LineEnding::LF;
        } else {
            info.predominant_line_ending = LineEnding::CR;
        }

        QString pred_name = (info.predominant_line_ending == LineEnding::CRLF) ? QStringLiteral("CRLF") :
                            (info.predominant_line_ending == LineEnding::LF) ? QStringLiteral("LF") : QStringLiteral("CR");

        info.status_description = QStringLiteral("Mixed line endings detected (%1 CRLF, %2 LF, %3 CR) -> will normalize to %4 on edit")
                                  .arg(info.crlf_count)
                                  .arg(info.lf_count)
                                  .arg(info.cr_count)
                                  .arg(pred_name);
    } else if (info.crlf_count > 0) {
        info.line_ending = LineEnding::CRLF;
        info.predominant_line_ending = LineEnding::CRLF;
        info.status_description = QStringLiteral("Line endings: CRLF");
    } else if (info.cr_count > 0) {
        info.line_ending = LineEnding::CR;
        info.predominant_line_ending = LineEnding::CR;
        info.status_description = QStringLiteral("Line endings: CR");
    } else {
        info.line_ending = LineEnding::LF;
        info.predominant_line_ending = LineEnding::LF;
        info.status_description = QStringLiteral("Line endings: LF");
    }

    if (info.has_utf8_bom) {
        info.status_description += QStringLiteral(" | UTF-8 BOM");
    }

    return info;
}

QString BytePreservation::decode(const QByteArray &data, const FileEncodingInfo &info) {
    if (!info.is_valid_utf8) {
        return QString::fromUtf8(data);
    }

    qsizetype start = info.has_utf8_bom ? 3 : 0;
    QByteArray content = data.mid(start);

    // QPlainTextEdit works best with normalized '\n' internally
    QString text = QString::fromUtf8(content);
    text.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    text.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    // Match QTextDocument::toPlainText so sync does not rewrite unedited bytes.
    text.replace(QChar(QChar::Nbsp), QLatin1Char(' '));
    text.replace(QChar(QChar::LineSeparator), QLatin1Char('\n'));
    text.replace(QChar(QChar::ParagraphSeparator), QLatin1Char('\n'));
    return text;
}

QByteArray BytePreservation::serializeEdited(const QString &text, const FileEncodingInfo &info) {
    QString out = text;

    // The editor text owns the newline count, including deliberate trailing blank lines.

    // Convert line endings to predominant convention
    if (info.predominant_line_ending == LineEnding::CRLF) {
        out.replace(QLatin1String("\n"), QLatin1String("\r\n"));
    } else if (info.predominant_line_ending == LineEnding::CR) {
        out.replace(QLatin1String("\n"), QLatin1String("\r"));
    }

    QByteArray bytes = out.toUtf8();
    if (info.has_utf8_bom) {
        QByteArray with_bom;
        with_bom.append('\xEF');
        with_bom.append('\xBB');
        with_bom.append('\xBF');
        with_bom.append(bytes);
        return with_bom;
    }

    return bytes;
}

} // namespace core
