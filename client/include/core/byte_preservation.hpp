#pragma once

#include <QString>
#include <QByteArray>
#include <cstddef>

namespace core {

enum class LineEnding {
    LF,
    CRLF,
    CR,
    Mixed
};

struct FileEncodingInfo {
    bool is_valid_utf8{true};
    bool has_utf8_bom{false};
    LineEnding line_ending{LineEnding::LF};
    LineEnding predominant_line_ending{LineEnding::LF};
    size_t lf_count{0};
    size_t crlf_count{0};
    size_t cr_count{0};
    bool has_trailing_newline{false};
    QString status_description{};
    QString error_message{};
};

class BytePreservation {
public:
    static bool isValidUtf8(const QByteArray &data);
    static FileEncodingInfo analyze(const QByteArray &data);
    static QString decode(const QByteArray &data, const FileEncodingInfo &info);
    static QByteArray serializeEdited(const QString &text, const FileEncodingInfo &info);
};

} // namespace core
