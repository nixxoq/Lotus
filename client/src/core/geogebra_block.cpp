#include "core/geogebra_block.hpp"
#include "core/math_render.hpp"

#include <QColor>
#include <QHash>
#include <QRegularExpression>
#include <QSet>
#include <QUrl>
#include <algorithm>
#include <cctype>

namespace core {

QString geoGebraAppName(GeoGebraApp app) {
    switch (app) {
    case GeoGebraApp::Graphing: return QStringLiteral("graphing");
    case GeoGebraApp::Geometry: return QStringLiteral("geometry");
    case GeoGebraApp::ThreeD: return QStringLiteral("3d");
    case GeoGebraApp::Classic: return QStringLiteral("classic");
    case GeoGebraApp::Cas: return QStringLiteral("cas");
    }
    return QStringLiteral("graphing");
}

QString geoGebraAppDisplayName(GeoGebraApp app) {
    switch (app) {
    case GeoGebraApp::Graphing: return QStringLiteral("Graphing");
    case GeoGebraApp::Geometry: return QStringLiteral("Geometry");
    case GeoGebraApp::ThreeD: return QStringLiteral("3D");
    case GeoGebraApp::Classic: return QStringLiteral("Classic");
    case GeoGebraApp::Cas: return QStringLiteral("CAS");
    }
    return QStringLiteral("Graphing");
}

GeoGebraApp parseGeoGebraAppName(QStringView name) {
    const auto lower = name.trimmed().toString().toLower();
    if (lower == u"geometry") return GeoGebraApp::Geometry;
    if (lower == u"3d" || lower == u"threed") return GeoGebraApp::ThreeD;
    if (lower == u"classic") return GeoGebraApp::Classic;
    if (lower == u"cas") return GeoGebraApp::Cas;
    return GeoGebraApp::Graphing;
}

bool isGeoGebraExtension(QStringView target) {
    const auto clean = target.trimmed().toString();
    const int query = clean.indexOf(u'?');
    const int hash = clean.indexOf(u'#');
    int end = clean.size();
    if (query >= 0) end = std::min(end, query);
    if (hash >= 0) end = std::min(end, hash);
    return QStringView(clean).left(end).endsWith(QStringLiteral(".ggb"), Qt::CaseInsensitive);
}

QString extractGeoGebraMaterialId(QStringView input) {
    const auto trimmed = input.trimmed().toString();
    if (trimmed.isEmpty()) return {};
    const QUrl url(trimmed);
    if (url.isValid() && !url.scheme().isEmpty() && url.host().contains(QStringLiteral("geogebra.org"), Qt::CaseInsensitive)) {
        const auto parts = url.path().split(u'/', Qt::SkipEmptyParts);
        if (!parts.isEmpty()) {
            const auto last = parts.last();
            if (last != u"m" && last != u"classic" && last != u"graphing" && last != u"geometry" && last != u"3d" && last != u"cas") {
                return last;
            }
        }
    }
    static const QRegularExpression idPattern(QStringLiteral("^[A-Za-z0-9_-]{4,32}$"));
    if (idPattern.match(trimmed).hasMatch()) return trimmed;
    return {};
}

namespace {

int clampHeight(int value) {
    return std::clamp(value, GeoGebraSpec::minHeight, GeoGebraSpec::maxHeight);
}

bool parseBoolFlag(QStringView value, bool fallback) {
    const auto lower = value.trimmed().toString().toLower();
    if (lower == u"false" || lower == u"off" || lower == u"0" || lower == u"no") return false;
    if (lower == u"true" || lower == u"on" || lower == u"1" || lower == u"yes") return true;
    return fallback;
}

void parseOptionToken(QStringView token, GeoGebraSpec &spec) {
    const int eq = token.indexOf(u'=');
    if (eq > 0) {
        const auto key = token.left(eq).trimmed().toString().toLower();
        const auto val = token.mid(eq + 1).trimmed();
        if (key == u"app" || key == u"mode") {
            spec.app = parseGeoGebraAppName(val);
        } else if (key == u"height" || key == u"h") {
            bool ok = false;
            const int parsed = val.toInt(&ok);
            if (ok) spec.height = clampHeight(parsed);
        } else if (key == u"panel" || key == u"sidebar") {
            spec.showPanel = parseBoolFlag(val, spec.showPanel);
        } else if (key == u"material" || key == u"id") {
            spec.materialId = extractGeoGebraMaterialId(val);
        }
        return;
    }
    const auto lower = token.trimmed().toString().toLower();
    if (lower == u"graphing" || lower == u"geometry" || lower == u"3d" || lower == u"classic" || lower == u"cas") {
        spec.app = parseGeoGebraAppName(lower);
    } else if (lower == u"compact" || lower == u"nopanel") {
        spec.showPanel = false;
    }
}

} // namespace

GeoGebraSpec parseGeoGebraFence(QStringView infoString, QStringView body,
                                qsizetype sourceBegin, qsizetype sourceEnd,
                                QChar fenceChar, qsizetype fenceLength) {
    GeoGebraSpec spec;
    spec.kind = GeoGebraSpec::Kind::FencedBlock;
    spec.fenceChar = fenceChar;
    spec.fenceLength = std::max<qsizetype>(3, fenceLength);
    spec.sourceBegin = sourceBegin;
    spec.sourceEnd = sourceEnd;

    const auto tokens = infoString.toString().split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    for (qsizetype i = 1; i < tokens.size(); ++i) {
        parseOptionToken(tokens[i], spec);
    }

    const auto lines = body.toString().split(u'\n');
    for (const auto &rawLine : lines) {
        const auto line = rawLine.trimmed();
        if (line.isEmpty()) continue;

        static const QRegularExpression directivePattern(
            QStringLiteral(R"(^(?:#\s*)?(state|material|app|height|panel|latex|latex-inline)\s*:\s*(.+)$)"),
            QRegularExpression::CaseInsensitiveOption);
        const auto match = directivePattern.match(line);
        if (match.hasMatch()) {
            const auto key = match.captured(1).toLower();
            const auto val = match.captured(2).trimmed();
            if (key == u"state") {
                spec.stateBase64 = val;
            } else if (key == u"material") {
                const auto id = extractGeoGebraMaterialId(val);
                if (!id.isEmpty()) spec.materialId = id;
            } else if (key == u"app") {
                spec.app = parseGeoGebraAppName(val);
            } else if (key == u"height") {
                bool ok = false;
                const int parsed = val.toInt(&ok);
                if (ok) spec.height = clampHeight(parsed);
            } else if (key == u"panel") {
                spec.showPanel = parseBoolFlag(val, spec.showPanel);
            } else if (key == u"latex") {
                if (!spec.sourceLatex.isEmpty()) spec.sourceLatex += u'\n';
                spec.sourceLatex += val;
            } else if (key == u"latex-inline") {
                spec.latexInline = parseBoolFlag(val, spec.latexInline);
            }
            continue;
        }

        if (line.startsWith(QStringLiteral("https://"), Qt::CaseInsensitive) ||
            line.startsWith(QStringLiteral("http://"), Qt::CaseInsensitive)) {
            const auto id = extractGeoGebraMaterialId(line);
            if (!id.isEmpty()) {
                spec.materialId = id;
                continue;
            }
        }

        spec.commands.append(line);
    }

    return spec;
}

QString serializeGeoGebraFence(const GeoGebraSpec &spec) {
    const QString fence(std::max<qsizetype>(3, spec.fenceLength), spec.fenceChar);
    QString out = fence + QStringLiteral("geogebra app=%1 height=%2")
                              .arg(geoGebraAppName(spec.app))
                              .arg(clampHeight(spec.height));
    if (!spec.showPanel) out += QStringLiteral(" panel=false");
    out += u'\n';
    if (!spec.materialId.isEmpty()) {
        out += QStringLiteral("# material: %1\n").arg(spec.materialId);
    }
    if (!spec.sourceLatex.trimmed().isEmpty()) {
        const auto latexLines = spec.sourceLatex.trimmed().split(u'\n');
        for (const auto &l : latexLines) {
            out += QStringLiteral("# latex: %1\n").arg(l.trimmed());
        }
        if (spec.latexInline) {
            out += QStringLiteral("# latex-inline: true\n");
        }
    }
    for (const auto &cmd : spec.commands) {
        const auto trimmed = cmd.trimmed();
        if (!trimmed.isEmpty()) out += trimmed + u'\n';
    }
    if (!spec.stateBase64.isEmpty()) {
        out += QStringLiteral("# state: %1\n").arg(spec.stateBase64.trimmed());
    }
    out += fence;
    return out;
}

namespace {

bool isEscaped(const QString &source, qsizetype pos) {
    qsizetype backslashes = 0;
    while (pos > 0 && source[--pos] == u'\\') ++backslashes;
    return (backslashes % 2) != 0;
}

QString unicodeSupDigit(QChar ch) {
    switch (ch.unicode()) {
    case 0x2070: return QStringLiteral("0");
    case 0x00B9: return QStringLiteral("1");
    case 0x00B2: return QStringLiteral("2");
    case 0x00B3: return QStringLiteral("3");
    case 0x2074: return QStringLiteral("4");
    case 0x2075: return QStringLiteral("5");
    case 0x2076: return QStringLiteral("6");
    case 0x2077: return QStringLiteral("7");
    case 0x2078: return QStringLiteral("8");
    case 0x2079: return QStringLiteral("9");
    case 0x207A: return QStringLiteral("+");
    case 0x207B: return QStringLiteral("-");
    case 0x207F: return QStringLiteral("n");
    case 0x2071: return QStringLiteral("i");
    default: return {};
    }
}

QString unicodeSubDigit(QChar ch) {
    const ushort code = ch.unicode();
    if (code >= 0x2080 && code <= 0x2089) return QString(QChar(u'0' + (code - 0x2080)));
    if (code == 0x208A) return QStringLiteral("+");
    if (code == 0x208B) return QStringLiteral("-");
    return {};
}

QString replaceUnicodeScripts(const QString &input) {
    QString out;
    out.reserve(input.size() + 16);
    for (qsizetype i = 0; i < input.size();) {
        if (const auto first = unicodeSupDigit(input[i]); !first.isEmpty()) {
            QString run = first;
            qsizetype j = i + 1;
            while (j < input.size()) {
                const auto next = unicodeSupDigit(input[j]);
                if (next.isEmpty()) break;
                run += next;
                ++j;
            }
            if (run.size() == 1 && run != u"+" && run != u"-") out += u'^' + run;
            else out += QStringLiteral("^{") + run + u'}';
            i = j;
            continue;
        }
        if (const auto first = unicodeSubDigit(input[i]); !first.isEmpty()) {
            QString run = first;
            qsizetype j = i + 1;
            while (j < input.size()) {
                const auto next = unicodeSubDigit(input[j]);
                if (next.isEmpty()) break;
                run += next;
                ++j;
            }
            if (run.size() == 1 && run != u"+" && run != u"-") out += u'_' + run;
            else out += QStringLiteral("_{") + run + u'}';
            i = j;
            continue;
        }
        out += input[i++];
    }
    return out;
}

qsizetype findMatchingDelimiter(QStringView text, qsizetype openIdx, QChar openChar, QChar closeChar) {
    int depth = 0;
    for (qsizetype i = openIdx; i < text.size(); ++i) {
        if (text[i] == u'\\') {
            ++i;
            continue;
        }
        if (text[i] == openChar) ++depth;
        else if (text[i] == closeChar && --depth == 0) return i;
    }
    return -1;
}

void skipWs(QStringView text, qsizetype &idx) {
    while (idx < text.size() && text[idx].isSpace()) ++idx;
}

QString readLatexArg(QStringView text, qsizetype &idx) {
    skipWs(text, idx);
    if (idx >= text.size()) return {};
    if (text[idx] == u'{') {
        const qsizetype close = findMatchingDelimiter(text, idx, u'{', u'}');
        if (close > idx) {
            const auto inner = text.mid(idx + 1, close - idx - 1).toString();
            idx = close + 1;
            return inner;
        }
    }
    if (text[idx] == u'(') {
        const qsizetype close = findMatchingDelimiter(text, idx, u'(', u')');
        if (close > idx) {
            const auto inner = text.mid(idx + 1, close - idx - 1).toString();
            idx = close + 1;
            return inner;
        }
    }
    if (text[idx] == u'\\') {
        qsizetype end = idx + 1;
        while (end < text.size() && text[end].isLetter()) ++end;
        const auto token = text.mid(idx, end - idx).toString();
        idx = end;
        return token;
    }
    if (text[idx].isDigit()) {
        qsizetype end = idx;
        while (end < text.size() && (text[end].isDigit() || text[end] == u'.')) ++end;
        const auto token = text.mid(idx, end - idx).toString();
        idx = end;
        return token;
    }
    const auto single = text.mid(idx, 1).toString();
    ++idx;
    return single;
}

bool needsMultBeforeToken(const QString &out) {
    if (out.isEmpty()) return false;
    const QChar prev = out.back();
    return prev.isLetterOrNumber() || prev == u')' || prev == u'}';
}

QString convertLatexExprToGeoGebra(QStringView input);

QString convertLatexCommand(QStringView text, qsizetype &idx, const QString &currentOut) {
    // idx starts right at '\\'
    if (idx + 1 >= text.size()) {
        ++idx;
        return {};
    }
    if (!text[idx + 1].isLetter()) {
        const QChar escapedChar = text[idx + 1];
        idx += 2;
        if (escapedChar == u',' || escapedChar == u';' || escapedChar == u':' ||
            escapedChar == u'!' || escapedChar == u' ') {
            return QStringLiteral(" ");
        }
        if (escapedChar == u'{' || escapedChar == u'}' || escapedChar == u'|') {
            return QString(escapedChar);
        }
        return {};
    }

    qsizetype end = idx + 1;
    while (end < text.size() && text[end].isLetter()) ++end;
    const QString cmd = text.mid(idx + 1, end - idx - 1).toString();
    idx = end;

    if (cmd == u"frac" || cmd == u"dfrac" || cmd == u"tfrac") {
        const QString num = readLatexArg(text, idx);
        const QString den = readLatexArg(text, idx);
        const QString prefix = needsMultBeforeToken(currentOut) ? QStringLiteral("*") : QString();
        return prefix + QStringLiteral("((%1)/(%2))")
            .arg(convertLatexExprToGeoGebra(num), convertLatexExprToGeoGebra(den));
    }
    if (cmd == u"sqrt") {
        skipWs(text, idx);
        QString rootOrder;
        if (idx < text.size() && text[idx] == u'[') {
            const qsizetype close = findMatchingDelimiter(text, idx, u'[', u']');
            if (close > idx) {
                rootOrder = text.mid(idx + 1, close - idx - 1).toString();
                idx = close + 1;
            }
        }
        const QString inner = convertLatexExprToGeoGebra(readLatexArg(text, idx));
        const QString prefix = needsMultBeforeToken(currentOut) ? QStringLiteral("*") : QString();
        if (!rootOrder.isEmpty()) {
            return prefix + QStringLiteral("((%1)^(1/(%2)))").arg(inner, convertLatexExprToGeoGebra(rootOrder));
        }
        return prefix + QStringLiteral("sqrt(%1)").arg(inner);
    }
    if (cmd == u"text" || cmd == u"mathrm" || cmd == u"mathbf" || cmd == u"mathit" || cmd == u"operatorname") {
        return readLatexArg(text, idx);
    }
    if (cmd == u"left" || cmd == u"right" || cmd == u"displaystyle" || cmd == u"textstyle" ||
        cmd == u"scriptstyle" || cmd == u"limits" || cmd == u"big" || cmd == u"Big" ||
        cmd == u"bigg" || cmd == u"Bigg") {
        return {};
    }
    if (cmd == u"cdot" || cmd == u"times" || cmd == u"ast") return QStringLiteral(" * ");
    if (cmd == u"div") return QStringLiteral(" / ");
    if (cmd == u"le" || cmd == u"leq") return QStringLiteral(" <= ");
    if (cmd == u"ge" || cmd == u"geq") return QStringLiteral(" >= ");
    if (cmd == u"ne" || cmd == u"neq") return QStringLiteral(" != ");

    static const QHash<QString, QString> symbols{
        {QStringLiteral("pi"), QStringLiteral("pi")},
        {QStringLiteral("theta"), QStringLiteral("theta")},
        {QStringLiteral("alpha"), QStringLiteral("alpha")},
        {QStringLiteral("beta"), QStringLiteral("beta")},
        {QStringLiteral("gamma"), QStringLiteral("gamma")},
        {QStringLiteral("phi"), QStringLiteral("phi")},
        {QStringLiteral("varphi"), QStringLiteral("phi")},
        {QStringLiteral("omega"), QStringLiteral("omega")},
        {QStringLiteral("lambda"), QStringLiteral("lambda")},
        {QStringLiteral("infty"), QStringLiteral("infinity")},
    };
    if (symbols.contains(cmd)) {
        const QString sym = symbols.value(cmd);
        const QString prefix = needsMultBeforeToken(currentOut) ? QStringLiteral("*") : QStringLiteral(" ");
        return prefix + sym + QStringLiteral(" ");
    }

    static const QSet<QString> funcs{
        QStringLiteral("sin"), QStringLiteral("cos"), QStringLiteral("tan"), QStringLiteral("cot"),
        QStringLiteral("sec"), QStringLiteral("csc"), QStringLiteral("arcsin"), QStringLiteral("arccos"),
        QStringLiteral("arctan"), QStringLiteral("sinh"), QStringLiteral("cosh"), QStringLiteral("tanh"),
        QStringLiteral("ln"), QStringLiteral("log"), QStringLiteral("exp"), QStringLiteral("abs"),
        QStringLiteral("max"), QStringLiteral("min"), QStringLiteral("floor"), QStringLiteral("ceil"),
    };
    QString fname = cmd;
    if (fname == u"tg") fname = QStringLiteral("tan");
    else if (fname == u"ctg") fname = QStringLiteral("cot");
    else if (fname == u"arctg") fname = QStringLiteral("arctan");
    else if (fname == u"lg") fname = QStringLiteral("log");

    if (funcs.contains(fname)) {
        const QString prefix = needsMultBeforeToken(currentOut) ? QStringLiteral("*") : QString();
        skipWs(text, idx);
        QString power;
        if (idx < text.size() && text[idx] == u'^') {
            ++idx;
            power = convertLatexExprToGeoGebra(readLatexArg(text, idx));
            skipWs(text, idx);
        }
        QString arg;
        if (idx < text.size() && text[idx] == u'(') {
            const qsizetype close = findMatchingDelimiter(text, idx, u'(', u')');
            if (close > idx) {
                arg = convertLatexExprToGeoGebra(text.mid(idx + 1, close - idx - 1));
                idx = close + 1;
            }
        } else if (idx < text.size() && (text[idx].isLetterOrNumber() || text[idx] == u'\\')) {
            arg = convertLatexExprToGeoGebra(readLatexArg(text, idx));
        }
        const QString call = arg.isEmpty() ? fname : QStringLiteral("%1(%2)").arg(fname, arg);
        if (!power.isEmpty()) return prefix + QStringLiteral("(%1)^(%2)").arg(call, power);
        return prefix + call;
    }

    if (cmd == u"int") {
        skipWs(text, idx);
        QString lower, upper;
        if (idx < text.size() && text[idx] == u'_') {
            ++idx;
            lower = convertLatexExprToGeoGebra(readLatexArg(text, idx));
            skipWs(text, idx);
        }
        if (idx < text.size() && text[idx] == u'^') {
            ++idx;
            upper = convertLatexExprToGeoGebra(readLatexArg(text, idx));
            skipWs(text, idx);
        }
        QString rest = convertLatexExprToGeoGebra(text.mid(idx));
        idx = text.size();
        static const QRegularExpression diffPattern(
            QStringLiteral(R"(\s*(?:,\s*)?d([a-zA-Z])(?:\s*=\s*[^\\;\n]+)?\s*$)"));
        rest.remove(diffPattern);
        rest = rest.trimmed();
        if (!lower.isEmpty() && !upper.isEmpty() && !rest.isEmpty()) {
            return QStringLiteral("Integral(%1, %2, %3)").arg(rest, lower, upper);
        }
        if (!rest.isEmpty()) return QStringLiteral("Integral(%1)").arg(rest);
    }

    return cmd;
}

QString convertLatexExprToGeoGebra(QStringView input) {
    QString prep = replaceUnicodeScripts(input.toString());
    prep.replace(QChar(0x2212), u'-');
    prep.replace(QChar(0x2013), u'-');
    prep.replace(QChar(0x00D7), QStringLiteral("*"));
    prep.replace(QChar(0x00B7), QStringLiteral("*"));
    prep.replace(QChar(0x22C5), QStringLiteral("*"));
    prep.replace(QChar(0x00F7), QStringLiteral("/"));
    prep.replace(QChar(0x03C0), QStringLiteral("\\pi "));
    prep.replace(QChar(0x2264), QStringLiteral(" <= "));
    prep.replace(QChar(0x2265), QStringLiteral(" >= "));
    prep.replace(QChar(0x2260), QStringLiteral(" != "));
    prep.replace(QStringLiteral("√("), QStringLiteral("\\sqrt{")); // best-effort balanced by regex below

    static const QRegularExpression unicodeSqrtParen(QStringLiteral(R"(√\(([^()]+)\))"));
    prep.replace(unicodeSqrtParen, QStringLiteral("\\sqrt{\\1}"));
    static const QRegularExpression unicodeSqrtSimple(QStringLiteral(R"(√([A-Za-z0-9]+))"));
    prep.replace(unicodeSqrtSimple, QStringLiteral("\\sqrt{\\1}"));

    QString out;
    out.reserve(prep.size() + 16);
    for (qsizetype i = 0; i < prep.size();) {
        const QChar ch = prep[i];
        if (ch == u'\\') {
            out += convertLatexCommand(prep, i, out);
            continue;
        }
        if (ch == u'{') {
            const qsizetype close = findMatchingDelimiter(prep, i, u'{', u'}');
            if (close > i) {
                const QString inner = convertLatexExprToGeoGebra(QStringView(prep).mid(i + 1, close - i - 1));
                const bool prevPowerOrSub = !out.isEmpty() && (out.back() == u'^' || out.back() == u'_');
                out += (prevPowerOrSub && inner.size() == 1 && inner[0].isLetterOrNumber())
                    ? inner
                    : QStringLiteral("(") + inner + u')';
                i = close + 1;
                continue;
            }
        }
        if (ch == u'|') {
            const qsizetype close = prep.indexOf(u'|', i + 1);
            if (close > i + 1) {
                const QString inner = convertLatexExprToGeoGebra(QStringView(prep).mid(i + 1, close - i - 1));
                if (!inner.isEmpty() && !inner.contains(u'\n')) {
                    if (needsMultBeforeToken(out)) out += u'*';
                    out += QStringLiteral("abs(%1)").arg(inner);
                    i = close + 1;
                    continue;
                }
            }
        }
        out += ch;
        ++i;
    }

    static const QRegularExpression multiSpace(QStringLiteral(R"([ \t]{2,})"));
    out.replace(multiSpace, QStringLiteral(" "));
    return out.trimmed();
}

bool hasStandaloneVariable(QStringView text, QChar var) {
    const QString pattern = QStringLiteral(R"((?<![A-Za-z0-9_])%1(?![A-Za-z0-9_]))").arg(var);
    const QRegularExpression re(pattern);
    return re.matchView(text).hasMatch();
}

QStringList allowedMathWords() {
    return {
        QStringLiteral("sin"), QStringLiteral("cos"), QStringLiteral("tan"), QStringLiteral("cot"),
        QStringLiteral("tg"), QStringLiteral("ctg"), QStringLiteral("sec"), QStringLiteral("csc"),
        QStringLiteral("arcsin"), QStringLiteral("arccos"), QStringLiteral("arctan"), QStringLiteral("arctg"),
        QStringLiteral("sinh"), QStringLiteral("cosh"), QStringLiteral("tanh"),
        QStringLiteral("log"), QStringLiteral("ln"), QStringLiteral("lg"), QStringLiteral("exp"),
        QStringLiteral("sqrt"), QStringLiteral("abs"), QStringLiteral("min"), QStringLiteral("max"),
        QStringLiteral("mod"), QStringLiteral("lim"), QStringLiteral("floor"), QStringLiteral("ceil"),
        QStringLiteral("det"), QStringLiteral("dim"), QStringLiteral("inf"), QStringLiteral("sup"),
        QStringLiteral("arg"), QStringLiteral("sgn"),
        QStringLiteral("pi"), QStringLiteral("theta"), QStringLiteral("alpha"), QStringLiteral("beta"),
        QStringLiteral("gamma"), QStringLiteral("delta"), QStringLiteral("phi"), QStringLiteral("omega"),
        QStringLiteral("lambda"), QStringLiteral("sigma"), QStringLiteral("infty"), QStringLiteral("infinity"),
    };
}

bool looksLikeBareMath(const QString &raw) {
    const QString text = raw.trimmed();
    if (text.size() < 3 || text.size() > 240) return false;
    if (text.contains(u'\n') || text.contains(u'\r') || text.contains(u'\t')) return false;
    if (text.contains(QStringLiteral("://")) || text.contains(QStringLiteral("www.")) ||
        text.contains(QStringLiteral(":\\")) || text.contains(u'[') || text.contains(u']') ||
        text.contains(u'`') || text.contains(u'#') || text.contains(u';') ||
        text.contains(u'"') || text.contains(u'\'') || text.contains(u'$')) {
        return false;
    }
    if (text.endsWith(u'.') || text.endsWith(u'?')) return false;

    static const QRegularExpression anyWord(QStringLiteral(R"((\\?)([A-Za-zА-Яа-яЁё]{2,}))"));
    static const QStringList mathFuncs = allowedMathWords();
    auto it = anyWord.globalMatch(text);
    int nonMathWords = 0;
    while (it.hasNext()) {
        const auto m = it.next();
        if (!m.captured(1).isEmpty()) continue; // \command is LaTeX
        const QString lower = m.captured(2).toLower();
        if (mathFuncs.contains(lower)) continue;
        if (lower == u"dx" || lower == u"dy" || lower == u"dz" || lower == u"dt") continue;
        if (m.captured(2).size() >= 3) return false; // 3+ letter prose/identifier word like width/app/Hello
        ++nonMathWords;
        if (nonMathWords > 1) return false;
    }

    const bool hasBackslashCmd = text.contains(QRegularExpression(QStringLiteral(R"(\\[A-Za-z]{2,})")));
    const bool hasUnicodeMath = text.contains(QRegularExpression(
        QStringLiteral("[⁰¹²³⁴⁵⁶⁷⁸⁹⁺⁻₀₁₂₃₄₅₆₇₈₉√πθαβγφωλΔ≤≥≠≈±∞−×·⋅÷]")));
    const bool hasPower = text.contains(u'^');
    const bool hasEquals = text.contains(u'=');
    const bool hasMathOp = text.contains(u'+') || text.contains(u'-') || text.contains(u'*') || text.contains(u'/');
    const bool hasFuncCall = text.contains(QRegularExpression(
        QStringLiteral(R"(\b(?:sin|cos|tan|tg|cot|ctg|arcsin|arccos|arctan|sinh|cosh|tanh|log|ln|lg|exp|sqrt|abs)\s*\()")));
    const bool hasVarExpr = hasStandaloneVariable(text, u'x') || hasStandaloneVariable(text, u'y') || hasStandaloneVariable(text, u'z');

    if (hasBackslashCmd) return true;
    if (hasUnicodeMath && (hasEquals || hasMathOp || hasPower || hasVarExpr || hasFuncCall)) return true;
    if (hasEquals && (hasPower || hasMathOp || hasFuncCall || hasUnicodeMath)) return true;
    if (hasEquals && hasVarExpr && text.contains(QRegularExpression(QStringLiteral(R"(\d\s*[xyz]|^[xyzfgh]\s*(?:\([^)]*\))?\s*=)")))) {
        return true;
    }
    if (hasFuncCall && (hasMathOp || hasPower || hasVarExpr)) return true;
    return false;
}

bool containsUnicodeMathShortcut(QStringView text) {
    for (const QChar ch : text) {
        if (!unicodeSupDigit(ch).isEmpty() || !unicodeSubDigit(ch).isEmpty()) return true;
        switch (ch.unicode()) {
        case 0x2212: case 0x00D7: case 0x00B7: case 0x22C5: case 0x00F7:
        case 0x221A: case 0x03C0: case 0x2264: case 0x2265: case 0x2260:
        case 0x2248: case 0x00B1: case 0x221E:
            return true;
        default: break;
        }
    }
    return false;
}

bool hasBalancedInlineCodeOrMathCheck(const QString &markdown, qsizetype pos, qsizetype selEnd) {
    const auto match = findFormulaOrGeoGebraAt(markdown, pos, selEnd);
    return match.has_value() && match->kind != FormulaSpanMatch::Kind::BareFormula;
}

struct LineSlice {
    qsizetype begin{};
    qsizetype end{};
};

QList<LineSlice> splitLineSlices(const QString &text) {
    QList<LineSlice> lines;
    qsizetype begin = 0;
    for (qsizetype i = 0; i < text.size(); ++i) {
        if (text[i] == u'\n') {
            lines.append({begin, i});
            begin = i + 1;
        }
    }
    lines.append({begin, text.size()});
    return lines;
}

LineSlice trimmedSlice(const QString &source, LineSlice line) {
    while (line.begin < line.end && source[line.begin].isSpace()) ++line.begin;
    while (line.begin < line.end && source[line.end - 1].isSpace()) --line.end;
    return line;
}

bool overlapsRange(qsizetype aBegin, qsizetype aEnd, qsizetype bBegin, qsizetype bEnd) {
    return aBegin <= bEnd && bBegin <= aEnd;
}

qsizetype findClosingInlineDollar(const QString &source, qsizetype from, qsizetype limit, bool doubleDollar) {
    if (doubleDollar) {
        qsizetype close = source.indexOf(QStringLiteral("$$"), from);
        while (close >= 0 && close + 2 <= limit &&
               (isEscaped(source, close) || (close + 2 < limit && source[close + 2] == u'$'))) {
            close = source.indexOf(QStringLiteral("$$"), close + 2);
        }
        return (close > from && close + 2 <= limit) ? close : -1;
    }
    qsizetype close = source.indexOf(u'$', from);
    while (close >= 0 && close < limit && isEscaped(source, close)) {
        close = source.indexOf(u'$', close + 1);
    }
    if (close > from && close < limit && !source[close - 1].isSpace() &&
        (close + 1 == limit || (source[close + 1] != u'$' && !source[close + 1].isDigit()))) {
        return close;
    }
    return -1;
}

bool isInsideRegularCodeFence(const QString &markdown, qsizetype targetPos) {
    const auto lines = splitLineSlices(markdown);
    for (qsizetype i = 0; i < lines.size(); ++i) {
        const auto text = trimmedSlice(markdown, lines[i]);
        if (text.end - text.begin < 3) continue;
        const QChar fc = markdown[text.begin];
        if (fc != u'`' && fc != u'~') continue;
        qsizetype flen = 0;
        while (text.begin + flen < text.end && markdown[text.begin + flen] == fc) ++flen;
        if (flen < 3) continue;
        const auto info = QStringView(markdown).mid(text.begin + flen, text.end - text.begin - flen).trimmed();
        if (fc == u'`' && info.contains(u'`')) continue;

        qsizetype last = i + 1;
        while (last < lines.size()) {
            const auto close = trimmedSlice(markdown, lines[last]);
            qsizetype clen = 0;
            while (close.begin + clen < close.end && markdown[close.begin + clen] == fc) ++clen;
            if (clen >= flen && close.begin + clen == close.end) break;
            ++last;
        }
        const qsizetype fenceEnd = last < lines.size() ? lines[last].end : markdown.size();
        if (targetPos >= lines[i].begin && targetPos <= fenceEnd) return true;
        i = last;
    }
    return false;
}

bool isInsideInlineCodeSpan(const QString &markdown, qsizetype pos) {
    qsizetype lineStart = markdown.lastIndexOf(u'\n', pos > 0 ? pos - 1 : 0);
    lineStart = lineStart < 0 ? 0 : lineStart + 1;
    qsizetype lineEnd = markdown.indexOf(u'\n', pos);
    if (lineEnd < 0) lineEnd = markdown.size();

    for (qsizetype i = lineStart; i < lineEnd;) {
        if (markdown[i] == u'`' && !isEscaped(markdown, i)) {
            qsizetype len = 1;
            while (i + len < lineEnd && markdown[i + len] == u'`') ++len;
            qsizetype close = i + len;
            while (close < lineEnd) {
                if (markdown[close] == u'`' && !isEscaped(markdown, close)) {
                    qsizetype clen = 1;
                    while (close + clen < lineEnd && markdown[close + clen] == u'`') ++clen;
                    if (clen == len) break;
                    close += clen;
                    continue;
                }
                ++close;
            }
            if (close < lineEnd) {
                if (pos > i && pos < close + len) return true;
                i = close + len;
                continue;
            }
        }
        ++i;
    }
    return false;
}

FormulaEdit buildFenceInsertionFromMatch(const QString &markdown, const FormulaSpanMatch &match) {
    const QString normalizedLatex = normalizeFormulaForLatex(match.latex);
    QStringList commands = latexToGeoGebraCommands(normalizedLatex);
    if (commands.isEmpty() && !normalizedLatex.isEmpty()) commands.append(normalizedLatex);

    GeoGebraSpec spec;
    spec.kind = GeoGebraSpec::Kind::FencedBlock;
    spec.app = inferGeoGebraAppForFormula(commands.join(u'\n'));
    spec.sourceLatex = normalizedLatex;
    spec.latexInline = (match.kind == FormulaSpanMatch::Kind::InlineMath);
    spec.commands = std::move(commands);

    const QString fence = serializeGeoGebraFence(spec);
    qsizetype replaceBegin = match.begin;
    qsizetype replaceEnd = match.end;

    qsizetype lineStart = markdown.lastIndexOf(u'\n', replaceBegin > 0 ? replaceBegin - 1 : 0);
    lineStart = lineStart < 0 ? 0 : lineStart + 1;
    qsizetype lineEnd = markdown.indexOf(u'\n', replaceEnd);
    if (lineEnd < 0) lineEnd = markdown.size();

    while (replaceBegin > lineStart && (markdown[replaceBegin - 1] == u' ' || markdown[replaceBegin - 1] == u'\t')) {
        --replaceBegin;
    }
    while (replaceEnd < lineEnd && (markdown[replaceEnd] == u' ' || markdown[replaceEnd] == u'\t')) {
        ++replaceEnd;
    }

    QString left;
    if (replaceBegin > lineStart) {
        left = QStringLiteral("\n\n");
    } else if (replaceBegin == lineStart && replaceBegin >= 2 && markdown[replaceBegin - 2] != u'\n') {
        left = QStringLiteral("\n");
    }

    QString right;
    if (replaceEnd < lineEnd) {
        right = QStringLiteral("\n\n");
    } else if (replaceEnd == markdown.size()) {
        right = QStringLiteral("\n");
    } else if (replaceEnd + 1 < markdown.size() && markdown[replaceEnd + 1] != u'\n') {
        right = QStringLiteral("\n");
    }

    const QString inserted = left + fence + right;
    const qsizetype caret = std::min(replaceBegin + inserted.size(),
                                     markdown.size() - (replaceEnd - replaceBegin) + inserted.size());
    return {replaceBegin, replaceEnd - replaceBegin, inserted, caret};
}

} // namespace

GeoGebraApp inferGeoGebraAppForFormula(QStringView expression) {
    const QString expr = expression.toString();
    if (hasStandaloneVariable(expr, u'z') &&
        (hasStandaloneVariable(expr, u'x') || hasStandaloneVariable(expr, u'y'))) {
        return GeoGebraApp::ThreeD;
    }
    static const QRegularExpression twoVarFn(QStringLiteral(R"(\b[a-zA-Z]\s*\(\s*x\s*,\s*y\s*\)\s*=)"));
    if (twoVarFn.match(expr).hasMatch()) return GeoGebraApp::ThreeD;
    return GeoGebraApp::Graphing;
}

QString normalizeFormulaForLatex(QStringView input) {
    QString out = replaceUnicodeScripts(input.toString().trimmed());
    out.replace(QChar(0x2212), u'-');
    out.replace(QChar(0x2013), u'-');
    out.replace(QChar(0x00D7), QStringLiteral("\\times "));
    out.replace(QChar(0x00B7), QStringLiteral("\\cdot "));
    out.replace(QChar(0x22C5), QStringLiteral("\\cdot "));
    out.replace(QChar(0x00F7), QStringLiteral("\\div "));
    out.replace(QChar(0x2264), QStringLiteral("\\le "));
    out.replace(QChar(0x2265), QStringLiteral("\\ge "));
    out.replace(QChar(0x2260), QStringLiteral("\\ne "));
    out.replace(QChar(0x2248), QStringLiteral("\\approx "));
    out.replace(QChar(0x00B1), QStringLiteral("\\pm "));
    out.replace(QChar(0x221E), QStringLiteral("\\infty "));
    out.replace(QChar(0x03C0), QStringLiteral("\\pi "));
    out.replace(QChar(0x03B8), QStringLiteral("\\theta "));
    out.replace(QChar(0x03B1), QStringLiteral("\\alpha "));
    out.replace(QChar(0x03B2), QStringLiteral("\\beta "));
    out.replace(QChar(0x03B3), QStringLiteral("\\gamma "));
    out.replace(QChar(0x03C6), QStringLiteral("\\phi "));
    out.replace(QChar(0x03D5), QStringLiteral("\\phi "));
    out.replace(QChar(0x03C9), QStringLiteral("\\omega "));
    out.replace(QChar(0x03BB), QStringLiteral("\\lambda "));
    out.replace(QChar(0x0394), QStringLiteral("\\Delta "));

    static const QRegularExpression sqrtParen(QStringLiteral(R"(√\(([^()]+)\))"));
    out.replace(sqrtParen, QStringLiteral("\\sqrt{\\1}"));
    static const QRegularExpression sqrtSimple(QStringLiteral(R"(√([A-Za-z0-9]+))"));
    out.replace(sqrtSimple, QStringLiteral("\\sqrt{\\1}"));
    out.replace(QChar(0x221A), QStringLiteral("\\sqrt "));

    static const QRegularExpression spaces(QStringLiteral(R"([ \t]{2,})"));
    out.replace(spaces, QStringLiteral(" "));
    return out.trimmed();
}

QStringList latexToGeoGebraCommands(QStringView latex) {
    QString raw = latex.toString().trimmed();
    if (raw.isEmpty()) return {};

    static const QRegularExpression beginEnv(QStringLiteral(R"(\\begin\{[a-zA-Z*]+\})"));
    static const QRegularExpression endEnv(QStringLiteral(R"(\\end\{[a-zA-Z*]+\})"));
    raw.remove(beginEnv);
    raw.remove(endEnv);
    raw.replace(QStringLiteral("\\\\"), QStringLiteral("\n"));
    raw.replace(u'&', u' ');

    const QStringList parts = raw.split(QRegularExpression(QStringLiteral(R"([\n;])")), Qt::SkipEmptyParts);
    QStringList commands;
    for (const auto &part : parts) {
        const QString converted = convertLatexExprToGeoGebra(part.trimmed());
        if (!converted.isEmpty()) commands.append(converted);
    }
    return commands;
}

namespace {

struct GeoGebraFunctionDef {
    QString var{QStringLiteral("x")};
    QString rawBody;
};

QString stripOuterParens(QStringView s) {
    QString out = s.trimmed().toString();
    while (out.size() >= 2 && out.front() == u'(' && out.back() == u')') {
        int depth = 0;
        bool wrapsAll = true;
        for (qsizetype i = 0; i < out.size() - 1; ++i) {
            if (out[i] == u'(') ++depth;
            else if (out[i] == u')' && --depth == 0) {
                wrapsAll = false;
                break;
            }
        }
        if (!wrapsAll || depth != 1) break;
        out = out.mid(1, out.size() - 2).trimmed();
    }
    return out;
}

bool hasTopLevelAddSub(QStringView s) {
    int paren = 0;
    int brace = 0;
    for (qsizetype i = 0; i < s.size(); ++i) {
        const QChar ch = s[i];
        if (ch == u'(') ++paren;
        else if (ch == u')') --paren;
        else if (ch == u'{') ++brace;
        else if (ch == u'}') --brace;
        else if (paren == 0 && brace == 0 && (ch == u'+' || (ch == u'-' && i > 0))) {
            return true;
        }
    }
    return false;
}

QStringList splitTopLevelArgs(QStringView text) {
    QStringList args;
    int paren = 0;
    int brace = 0;
    int bracket = 0;
    qsizetype start = 0;
    for (qsizetype i = 0; i < text.size(); ++i) {
        const QChar ch = text[i];
        if (ch == u'(') ++paren;
        else if (ch == u')') --paren;
        else if (ch == u'{') ++brace;
        else if (ch == u'}') --brace;
        else if (ch == u'[') ++bracket;
        else if (ch == u']') --bracket;
        else if (ch == u',' && paren == 0 && brace == 0 && bracket == 0) {
            args.append(text.mid(start, i - start).trimmed().toString());
            start = i + 1;
        }
    }
    if (start < text.size() || !args.isEmpty()) {
        args.append(text.mid(start).trimmed().toString());
    }
    return args;
}

QString convertSlashesToFractions(const QString &input) {
    QString expr = input;
    qsizetype pos = 0;
    while (true) {
        const qsizetype slash = expr.indexOf(u'/', pos);
        if (slash < 0) break;

        // Find numerator bounds to the left of '/'
        qsizetype numEnd = slash;
        while (numEnd > 0 && expr[numEnd - 1].isSpace()) --numEnd;
        if (numEnd <= 0) {
            pos = slash + 1;
            continue;
        }
        qsizetype numStart = numEnd;
        if (expr[numEnd - 1] == u')' || expr[numEnd - 1] == u'}') {
            const QChar closeCh = expr[numEnd - 1];
            const QChar openCh = (closeCh == u')') ? u'(' : u'{';
            int depth = 0;
            while (numStart > 0) {
                --numStart;
                if (expr[numStart] == closeCh) ++depth;
                else if (expr[numStart] == openCh && --depth == 0) break;
            }
            // Include preceding function name or \command (e.g. \sin(x) / 2 or \frac{a}{b})
            while (numStart > 0 && (expr[numStart - 1].isLetterOrNumber() || expr[numStart - 1] == u'\\')) {
                --numStart;
            }
        } else {
            while (numStart > 0 && (expr[numStart - 1].isLetterOrNumber() ||
                                    expr[numStart - 1] == u'.' || expr[numStart - 1] == u'_' ||
                                    expr[numStart - 1] == u'^' || expr[numStart - 1] == u'\\')) {
                --numStart;
            }
        }

        // Find denominator bounds to the right of '/'
        qsizetype denStart = slash + 1;
        while (denStart < expr.size() && expr[denStart].isSpace()) ++denStart;
        if (denStart >= expr.size()) break;
        qsizetype denEnd = denStart;
        if (expr[denStart] == u'\\') {
            ++denEnd;
            while (denEnd < expr.size() && expr[denEnd].isLetter()) ++denEnd;
            while (denEnd < expr.size() && (expr[denEnd] == u'{' || expr[denEnd] == u'(')) {
                const QChar openCh = expr[denEnd];
                const QChar closeCh = (openCh == u'{') ? u'}' : u')';
                const qsizetype match = findMatchingDelimiter(expr, denEnd, openCh, closeCh);
                if (match > denEnd) denEnd = match + 1;
                else break;
            }
        } else if (expr[denStart] == u'(' || expr[denStart] == u'{') {
            const QChar openCh = expr[denStart];
            const QChar closeCh = (openCh == u'(') ? u')' : u'}';
            const qsizetype match = findMatchingDelimiter(expr, denStart, openCh, closeCh);
            denEnd = (match > denStart) ? match + 1 : expr.size();
        } else {
            while (denEnd < expr.size() && (expr[denEnd].isLetterOrNumber() ||
                                            expr[denEnd] == u'.' || expr[denEnd] == u'_' ||
                                            expr[denEnd] == u'^' || expr[denEnd] == u'\\')) {
                ++denEnd;
            }
            if (denEnd < expr.size() && expr[denEnd] == u'(') {
                const qsizetype match = findMatchingDelimiter(expr, denEnd, u'(', u')');
                if (match > denEnd) denEnd = match + 1;
            }
        }

        if (numStart >= numEnd || denEnd <= denStart) {
            pos = slash + 1;
            continue;
        }

        const QString num = stripOuterParens(QStringView(expr).mid(numStart, numEnd - numStart));
        const QString den = stripOuterParens(QStringView(expr).mid(denStart, denEnd - denStart));
        const QString replacement = QStringLiteral("\\frac{%1}{%2}").arg(num, den);
        expr.replace(numStart, denEnd - numStart, replacement);
        pos = numStart + replacement.size();
    }
    return expr;
}

QString geoGebraSimpleExprToLatex(QStringView input) {
    QString s = normalizeFormulaForLatex(input);
    if (s.isEmpty()) return s;

    // GeoGebra sometimes outputs unicode scripts mixed with plain names or 'pi', 'infinity', 'sqrt(...)'.
    static const QRegularExpression multPattern(QStringLiteral(R"(\s*\*\s*)"));
    s.replace(multPattern, QStringLiteral(" \\cdot "));

    static const QRegularExpression sqrtCall(QStringLiteral(R"(\bsqrt\s*\(([^()]+)\))"));
    while (s.contains(sqrtCall)) {
        s.replace(sqrtCall, QStringLiteral("\\sqrt{\\1}"));
    }

    static const QRegularExpression piWord(QStringLiteral(R"((?<!\\)\bpi\b)"));
    s.replace(piWord, QStringLiteral("\\pi "));

    static const QRegularExpression infWord(QStringLiteral(R"((?<!\\)\binfinity\b)"));
    s.replace(infWord, QStringLiteral("\\infty "));

    static const QRegularExpression mathFunc(QStringLiteral(
        R"((?<!\\)\b(arcsin|arccos|arctan|sinh|cosh|tanh|sin|cos|tan|cot|sec|csc|ln|log|exp)\b)"));
    s.replace(mathFunc, QStringLiteral(R"(\\1)"));

    s.replace(QStringLiteral("<="), QStringLiteral("\\le "));
    s.replace(QStringLiteral(">="), QStringLiteral("\\ge "));
    s.replace(QStringLiteral("!="), QStringLiteral("\\ne "));

    // Group parenthesized exponents e.g. e^(x+1) -> e^{x+1}
    qsizetype expSearch = 0;
    while (true) {
        const qsizetype caret = s.indexOf(QStringLiteral("^("), expSearch);
        if (caret < 0) break;
        const qsizetype close = findMatchingDelimiter(s, caret + 1, u'(', u')');
        if (close > caret + 1) {
            const QString inner = s.mid(caret + 2, close - caret - 2).trimmed();
            s.replace(caret + 1, close - caret, QStringLiteral("{%1}").arg(inner));
            expSearch = caret + 2;
        } else {
            expSearch = caret + 2;
        }
    }

    s = convertSlashesToFractions(s);

    // Strip redundant outer parens on single-term expressions inside braces e.g. \frac{...} already stripped
    static const QRegularExpression multiSpace(QStringLiteral(R"([ \t]{2,})"));
    s.replace(multiSpace, QStringLiteral(" "));
    return s.trimmed();
}

QString extractNumericRhs(const QString &valueText) {
    const int eq = valueText.indexOf(u'=');
    if (eq < 0) return {};
    const QString rhs = valueText.mid(eq + 1).trimmed();
    if (rhs.isEmpty() || rhs == u"?" || rhs.compare(QStringLiteral("undefined"), Qt::CaseInsensitive) == 0 ||
        rhs.contains(u"Integral", Qt::CaseInsensitive)) {
        return {};
    }
    return rhs;
}

std::optional<QString> tryFormatIntegralToLatex(const QString &lhsName, const QString &expr,
                                                const QString &numericValue,
                                                const QHash<QString, GeoGebraFunctionDef> &fnMap) {
    const QString trimmed = expr.trimmed();
    const bool isBetween = trimmed.startsWith(QStringLiteral("IntegralBetween("), Qt::CaseInsensitive);
    const bool isIntegral = trimmed.startsWith(QStringLiteral("Integral("), Qt::CaseInsensitive);
    if (!isIntegral && !isBetween) return std::nullopt;

    const qsizetype openParen = trimmed.indexOf(u'(');
    const qsizetype closeParen = findMatchingDelimiter(trimmed, openParen, u'(', u')');
    if (openParen < 0 || closeParen != trimmed.size() - 1) return std::nullopt;

    const QStringList args = splitTopLevelArgs(QStringView(trimmed).mid(openParen + 1, closeParen - openParen - 1));
    if (args.isEmpty()) return std::nullopt;

    const auto resolveIntegrand = [&](const QString &arg, QString &outVar, bool wrapSum) {
        const QString key = arg.trimmed();
        if (fnMap.contains(key)) {
            const auto &def = fnMap[key];
            if (!def.var.isEmpty()) outVar = def.var;
            QString body = geoGebraSimpleExprToLatex(def.rawBody);
            if (wrapSum && hasTopLevelAddSub(body)) body = QStringLiteral("(%1)").arg(body);
            return body;
        }
        QString body = geoGebraSimpleExprToLatex(key);
        if (wrapSum && hasTopLevelAddSub(body)) body = QStringLiteral("(%1)").arg(body);
        return body;
    };

    QString var = QStringLiteral("x");
    QString integralLatex;

    if (isBetween && args.size() >= 4) {
        const QString fBody = resolveIntegrand(args[0], var, false);
        const QString gBody = resolveIntegrand(args[1], var, true);
        const QString lower = geoGebraSimpleExprToLatex(args[2]);
        const QString upper = geoGebraSimpleExprToLatex(args[3]);
        integralLatex = QStringLiteral("\\int_{%1}^{%2} (%3 - %4)\\, d%5")
            .arg(lower, upper, fBody, gBody, var);
    } else if (!isBetween && args.size() >= 3) {
        QString lowerArg = args[1];
        QString upperArg = args[2];
        // Handle Integral(f, var, a, b) vs Integral(f, a, b, true/false)
        if (args.size() >= 4 && args[1].trimmed().size() == 1 && args[1].trimmed()[0].isLetter() &&
            args[3].trimmed().compare(QStringLiteral("true"), Qt::CaseInsensitive) != 0 &&
            args[3].trimmed().compare(QStringLiteral("false"), Qt::CaseInsensitive) != 0) {
            var = args[1].trimmed();
            lowerArg = args[2];
            upperArg = args[3];
        }
        const QString body = resolveIntegrand(args[0], var, true);
        const QString lower = geoGebraSimpleExprToLatex(lowerArg);
        const QString upper = geoGebraSimpleExprToLatex(upperArg);
        integralLatex = QStringLiteral("\\int_{%1}^{%2} %3\\, d%4").arg(lower, upper, body, var);
    } else {
        if (args.size() == 2 && args[1].trimmed().size() == 1 && args[1].trimmed()[0].isLetter()) {
            var = args[1].trimmed();
        }
        const QString body = resolveIntegrand(args[0], var, true);
        integralLatex = QStringLiteral("\\int %1\\, d%2").arg(body, var);
        const QString prefix = lhsName.isEmpty() ? QString() : QStringLiteral("%1 = ").arg(lhsName);
        return prefix + integralLatex;
    }

    QString result = lhsName.isEmpty() ? integralLatex : QStringLiteral("%1 = %2").arg(lhsName, integralLatex);
    if (!numericValue.isEmpty()) {
        result += QStringLiteral(" = %1").arg(geoGebraSimpleExprToLatex(numericValue));
    }
    return result;
}

void collectFunctionDef(const QString &line, QHash<QString, GeoGebraFunctionDef> &fnMap) {
    static const QRegularExpression fnPattern(QStringLiteral(R"(^([A-Za-z][A-Za-z0-9_]*)\s*\(\s*([A-Za-z])\s*\)\s*=\s*(.+)$)"));
    const auto m = fnPattern.match(line.trimmed());
    if (m.hasMatch()) {
        fnMap.insert(m.captured(1), {m.captured(2), m.captured(3).trimmed()});
    }
}

QString convertGeoGebraEntryToLatex(const GeoGebraObjectInfo &obj,
                                    const QHash<QString, GeoGebraFunctionDef> &fnMap) {
    const QString cmdOrDef = !obj.command.isEmpty() ? obj.command : obj.definition;
    QString lhs = obj.name.trimmed();
    QString expr = cmdOrDef.trimmed();

    if (!expr.isEmpty()) {
        const int eqPos = expr.indexOf(u'=');
        const int parenPos = expr.indexOf(u'(');
        if (eqPos > 0 && (parenPos < 0 || eqPos < parenPos)) {
            lhs = expr.left(eqPos).trimmed();
            expr = expr.mid(eqPos + 1).trimmed();
        } else if (lhs.isEmpty() && !obj.value.isEmpty()) {
            const int valEq = obj.value.indexOf(u'=');
            if (valEq > 0) lhs = obj.value.left(valEq).trimmed();
        }
    }

    const QString numeric = extractNumericRhs(obj.value);
    if (!expr.isEmpty()) {
        if (const auto integralLatex = tryFormatIntegralToLatex(lhs, expr, numeric, fnMap)) {
            return *integralLatex;
        }
    }

    // Standard object (function, conic, line, point, numeric): prefer valueString if it shows the curve/function cleanly.
    QString source = obj.value.trimmed();
    if (source.isEmpty()) {
        source = !expr.isEmpty() ? (lhs.isEmpty() ? expr : QStringLiteral("%1 = %2").arg(lhs, expr)) : lhs;
    }
    return geoGebraSimpleExprToLatex(source);
}

} // namespace

QString geoGebraObjectsToLatex(const QList<GeoGebraObjectInfo> &objects, const QStringList &fallbackCommands) {
    QList<GeoGebraObjectInfo> items = objects;
    if (items.isEmpty()) {
        for (const auto &rawCmd : fallbackCommands) {
            const QString trimmed = rawCmd.trimmed();
            if (trimmed.isEmpty()) continue;
            GeoGebraObjectInfo info;
            const int eqPos = trimmed.indexOf(u'=');
            const int colonPos = trimmed.indexOf(u':');
            if (eqPos > 0 && (colonPos < 0 || eqPos < colonPos)) {
                const QString lhs = trimmed.left(eqPos).trimmed();
                const QString rhs = trimmed.mid(eqPos + 1).trimmed();
                const int lp = lhs.indexOf(u'(');
                info.name = (lp > 0) ? lhs.left(lp).trimmed() : lhs;
                if (rhs.startsWith(QStringLiteral("Integral"), Qt::CaseInsensitive)) {
                    info.definition = rhs;
                    info.command = trimmed;
                } else {
                    info.value = trimmed;
                }
            } else if (trimmed.startsWith(QStringLiteral("Integral"), Qt::CaseInsensitive)) {
                info.definition = trimmed;
                info.command = trimmed;
            } else {
                info.value = trimmed;
            }
            items.append(std::move(info));
        }
    }

    QHash<QString, GeoGebraFunctionDef> fnMap;
    for (const auto &obj : items) {
        if (!obj.value.isEmpty()) collectFunctionDef(obj.value, fnMap);
        if (!obj.command.isEmpty()) collectFunctionDef(obj.command, fnMap);
    }

    QStringList lines;
    for (const auto &obj : items) {
        const QString latexLine = convertGeoGebraEntryToLatex(obj, fnMap).trimmed();
        if (!latexLine.isEmpty()) lines.append(latexLine);
    }

    if (lines.isEmpty()) return {};
    if (lines.size() == 1) return lines.first();
    return QStringLiteral("\\begin{aligned}\n%1\n\\end{aligned}").arg(lines.join(QStringLiteral(" \\\\\n")));
}

QString geoGebraCommandsToLatex(const GeoGebraSpec &spec) {
    if (!spec.liveObjects.isEmpty()) {
        return geoGebraObjectsToLatex(spec.liveObjects, spec.commands);
    }
    if (!spec.sourceLatex.trimmed().isEmpty()) {
        return spec.sourceLatex.trimmed();
    }
    return geoGebraObjectsToLatex({}, spec.commands);
}

std::optional<QString> tryWrapPastedFormula(const QString &pastedText, const QString &documentText,
                                            qsizetype selBegin, qsizetype selEnd) {
    const qsizetype safeBegin = std::clamp<qsizetype>(selBegin, 0, documentText.size());
    const qsizetype safeEnd = std::clamp<qsizetype>(selEnd, safeBegin, documentText.size());
    if (isInsideRegularCodeFence(documentText, safeBegin) ||
        isInsideInlineCodeSpan(documentText, safeBegin) ||
        hasBalancedInlineCodeOrMathCheck(documentText, safeBegin, safeEnd)) {
        return std::nullopt;
    }

    const QString trimmed = pastedText.trimmed();
    if (trimmed.isEmpty() || trimmed.size() > 512) return std::nullopt;

    qsizetype lineStart = documentText.lastIndexOf(u'\n', safeBegin > 0 ? safeBegin - 1 : 0);
    lineStart = lineStart < 0 ? 0 : lineStart + 1;
    qsizetype lineEnd = documentText.indexOf(u'\n', safeEnd);
    if (lineEnd < 0) lineEnd = documentText.size();
    const bool standaloneLine =
        QStringView(documentText).mid(lineStart, safeBegin - lineStart).trimmed().isEmpty() &&
        QStringView(documentText).mid(safeEnd, lineEnd - safeEnd).trimmed().isEmpty();

    if (trimmed.startsWith(QStringLiteral("\\[")) && trimmed.endsWith(QStringLiteral("\\]")) && trimmed.size() > 4) {
        const QString inner = normalizeFormulaForLatex(QStringView(trimmed).mid(2, trimmed.size() - 4));
        if (inner.isEmpty()) return std::nullopt;
        if (!standaloneLine && !inner.contains(u'\n')) return QStringLiteral("$%1$").arg(inner);
        return inner.contains(u'\n') ? QStringLiteral("$$\n%1\n$$").arg(inner)
                                     : QStringLiteral("$$%1$$").arg(inner);
    }
    if (trimmed.startsWith(QStringLiteral("\\(")) && trimmed.endsWith(QStringLiteral("\\)")) && trimmed.size() > 4) {
        const QString inner = normalizeFormulaForLatex(QStringView(trimmed).mid(2, trimmed.size() - 4));
        if (inner.isEmpty() || inner.contains(u'\n')) return std::nullopt;
        return QStringLiteral("$%1$").arg(inner);
    }

    if (trimmed.startsWith(u'$')) {
        if (trimmed.startsWith(QStringLiteral("$$")) && trimmed.endsWith(QStringLiteral("$$")) &&
            trimmed.size() > 4 && containsUnicodeMathShortcut(trimmed)) {
            const QString inner = normalizeFormulaForLatex(QStringView(trimmed).mid(2, trimmed.size() - 4));
            if (!inner.isEmpty()) return QStringLiteral("$$%1$$").arg(inner);
        } else if (!trimmed.startsWith(QStringLiteral("$$")) && trimmed.endsWith(u'$') &&
                   trimmed.size() > 2 && containsUnicodeMathShortcut(trimmed)) {
            const QString inner = normalizeFormulaForLatex(QStringView(trimmed).mid(1, trimmed.size() - 2));
            if (!inner.isEmpty()) return QStringLiteral("$%1$").arg(inner);
        }
        return std::nullopt;
    }

    if (!looksLikeBareMath(trimmed)) return std::nullopt;
    const QString normalized = normalizeFormulaForLatex(trimmed);
    if (normalized.isEmpty()) return std::nullopt;
    if (!renderMath(normalized, QColor(Qt::white), 16).has_value()) return std::nullopt;
    return standaloneLine ? QStringLiteral("$$%1$$").arg(normalized)
                          : QStringLiteral("$%1$").arg(normalized);
}

std::optional<FormulaSpanMatch> findFormulaOrGeoGebraAt(const QString &markdown, qsizetype pos, qsizetype selEnd) {
    const qsizetype safeBegin = std::clamp<qsizetype>(pos, 0, markdown.size());
    const qsizetype safeEnd = selEnd < safeBegin ? safeBegin : std::clamp<qsizetype>(selEnd, 0, markdown.size());
    const auto lines = splitLineSlices(markdown);

    for (qsizetype lineNumber = 0; lineNumber < lines.size(); ++lineNumber) {
        const auto text = trimmedSlice(markdown, lines[lineNumber]);

        // Fenced code blocks (geogebra or regular code).
        if (text.end - text.begin >= 3 && (markdown[text.begin] == u'`' || markdown[text.begin] == u'~')) {
            const QChar fenceChar = markdown[text.begin];
            qsizetype fenceLen = 0;
            while (text.begin + fenceLen < text.end && markdown[text.begin + fenceLen] == fenceChar) ++fenceLen;
            if (fenceLen >= 3) {
                const auto info = QStringView(markdown).mid(text.begin + fenceLen, text.end - text.begin - fenceLen).trimmed();
                if (fenceChar != u'`' || !info.contains(u'`')) {
                    qsizetype last = lineNumber + 1;
                    while (last < lines.size()) {
                        const auto close = trimmedSlice(markdown, lines[last]);
                        qsizetype clen = 0;
                        while (close.begin + clen < close.end && markdown[close.begin + clen] == fenceChar) ++clen;
                        if (clen >= fenceLen && close.begin + clen == close.end) break;
                        ++last;
                    }
                    const qsizetype fenceEnd = last < lines.size() ? lines[last].end : markdown.size();
                    const qsizetype fenceBegin = lines[lineNumber].begin;
                    if (overlapsRange(fenceBegin, fenceEnd, safeBegin, safeEnd)) {
                        const bool isGeoGebra =
                            info.compare(QStringLiteral("geogebra"), Qt::CaseInsensitive) == 0 ||
                            info.startsWith(QStringLiteral("geogebra "), Qt::CaseInsensitive) ||
                            info.startsWith(QStringLiteral("geogebra\t"), Qt::CaseInsensitive);
                        if (!isGeoGebra) return std::nullopt;
                        const qsizetype bodyBegin = (lineNumber + 1 < lines.size()) ? lines[lineNumber + 1].begin : fenceEnd;
                        const qsizetype bodyEnd = (last < lines.size())
                            ? std::max(bodyBegin, lines[last].begin - 1)
                            : fenceEnd;
                        const auto body = QStringView(markdown).mid(bodyBegin, std::max<qsizetype>(0, bodyEnd - bodyBegin));
                        GeoGebraSpec spec = parseGeoGebraFence(info, body, fenceBegin, fenceEnd, fenceChar, fenceLen);
                        return FormulaSpanMatch{FormulaSpanMatch::Kind::GeoGebraFence, fenceBegin, fenceEnd,
                                                geoGebraCommandsToLatex(spec), std::move(spec)};
                    }
                    lineNumber = last;
                    continue;
                }
            }
        }

        // Display math block $$ ... $$ (standalone lines or single-line $$...$$).
        const auto lineView = QStringView(markdown).mid(text.begin, text.end - text.begin);
        if (lineView.startsWith(u"$$") && !lineView.startsWith(u"$$$")) {
            qsizetype last = lineNumber;
            bool validBlock = false;
            if (lineView == u"$$") {
                for (++last; last < lines.size(); ++last) {
                    const auto closing = trimmedSlice(markdown, lines[last]);
                    if (QStringView(markdown).mid(closing.begin, closing.end - closing.begin) == u"$$") {
                        validBlock = true;
                        break;
                    }
                }
            } else if (lineView.size() >= 4 && lineView.endsWith(u"$$") && !isEscaped(markdown, text.end - 2)) {
                validBlock = true;
            }
            if (validBlock) {
                const qsizetype blockEnd = trimmedSlice(markdown, lines[last]).end;
                if (overlapsRange(text.begin, blockEnd, safeBegin, safeEnd)) {
                    QString latex;
                    if (lineNumber == last) {
                        latex = lineView.mid(2, lineView.size() - 4).toString().trimmed();
                    } else {
                        for (qsizetype j = lineNumber + 1; j < last; ++j) {
                            if (!latex.isEmpty()) latex += u'\n';
                            latex += QStringView(markdown).mid(lines[j].begin, lines[j].end - lines[j].begin);
                        }
                        latex = latex.trimmed();
                    }
                    return FormulaSpanMatch{FormulaSpanMatch::Kind::DisplayMath, text.begin, blockEnd, latex, {}};
                }
                lineNumber = last;
                continue;
            }
        }

        // Inline math on this line ($...$ or $$...$$), skipping inline code spans.
        const auto &line = lines[lineNumber];
        if (!overlapsRange(line.begin, line.end, safeBegin, safeEnd)) continue;

        for (qsizetype i = line.begin; i < line.end;) {
            const QChar ch = markdown[i];
            if (ch == u'`' && !isEscaped(markdown, i)) {
                qsizetype len = 1;
                while (i + len < line.end && markdown[i + len] == u'`') ++len;
                qsizetype close = i + len;
                while (close < line.end) {
                    if (markdown[close] == u'`' && !isEscaped(markdown, close)) {
                        qsizetype clen = 1;
                        while (close + clen < line.end && markdown[close + clen] == u'`') ++clen;
                        if (clen == len) break;
                        close += clen;
                        continue;
                    }
                    ++close;
                }
                if (close < line.end) {
                    i = close + len;
                    continue;
                }
            }

            if (ch == u'$' && !isEscaped(markdown, i)) {
                const bool isDouble = (i + 1 < line.end && markdown[i + 1] == u'$' &&
                                       (i + 2 >= line.end || markdown[i + 2] != u'$'));
                if (isDouble) {
                    const qsizetype close = findClosingInlineDollar(markdown, i + 2, line.end, true);
                    if (close > i + 2) {
                        const qsizetype mathEnd = close + 2;
                        if (overlapsRange(i, mathEnd, safeBegin, safeEnd)) {
                            const QString latex = QStringView(markdown).mid(i + 2, close - i - 2).toString().trimmed();
                            return FormulaSpanMatch{FormulaSpanMatch::Kind::DisplayMath, i, mathEnd, latex, {}};
                        }
                        i = mathEnd;
                        continue;
                    }
                } else if (i + 1 < line.end && markdown[i + 1] != u'$' && !markdown[i + 1].isSpace() &&
                           (i == line.begin || markdown[i - 1] != u'$')) {
                    const qsizetype close = findClosingInlineDollar(markdown, i + 1, line.end, false);
                    if (close > i + 1) {
                        const qsizetype mathEnd = close + 1;
                        if (overlapsRange(i, mathEnd, safeBegin, safeEnd)) {
                            const QString latex = QStringView(markdown).mid(i + 1, close - i - 1).toString().trimmed();
                            return FormulaSpanMatch{FormulaSpanMatch::Kind::InlineMath, i, mathEnd, latex, {}};
                        }
                        i = mathEnd;
                        continue;
                    }
                }
            }
            ++i;
        }
    }

    // Fallback: explicit bare math selection, or standalone bare math line.
    if (isInsideRegularCodeFence(markdown, safeBegin) || isInsideInlineCodeSpan(markdown, safeBegin)) {
        return std::nullopt;
    }
    if (safeEnd > safeBegin) {
        const QString selected = markdown.mid(safeBegin, safeEnd - safeBegin).trimmed();
        if (!selected.isEmpty() && !selected.contains(u'\n') &&
            (looksLikeBareMath(selected) ||
             (selected.contains(u'\\') && renderMath(normalizeFormulaForLatex(selected), QColor(Qt::white), 16).has_value()))) {
            return FormulaSpanMatch{FormulaSpanMatch::Kind::BareFormula, safeBegin, safeEnd, selected, {}};
        }
    } else {
        qsizetype lineStart = markdown.lastIndexOf(u'\n', safeBegin > 0 ? safeBegin - 1 : 0);
        lineStart = lineStart < 0 ? 0 : lineStart + 1;
        qsizetype lineEnd = markdown.indexOf(u'\n', safeBegin);
        if (lineEnd < 0) lineEnd = markdown.size();
        const auto trimmedLine = trimmedSlice(markdown, {lineStart, lineEnd});
        if (trimmedLine.end > trimmedLine.begin) {
            const QString candidate = markdown.mid(trimmedLine.begin, trimmedLine.end - trimmedLine.begin);
            if (looksLikeBareMath(candidate)) {
                return FormulaSpanMatch{FormulaSpanMatch::Kind::BareFormula,
                                        trimmedLine.begin, trimmedLine.end, candidate, {}};
            }
        }
    }

    return std::nullopt;
}

FormulaEdit buildGeoGebraToLatexEdit(const QString &markdown, const GeoGebraSpec &spec) {
    if (spec.kind != GeoGebraSpec::Kind::FencedBlock ||
        spec.sourceBegin < 0 || spec.sourceEnd <= spec.sourceBegin || spec.sourceEnd > markdown.size()) {
        return {};
    }
    const QString latex = geoGebraCommandsToLatex(spec).trimmed();
    if (latex.isEmpty()) return {};

    const bool inlineMode = spec.latexInline && !latex.contains(u'\n');
    const QString formula = inlineMode
        ? QStringLiteral("$%1$").arg(latex)
        : (latex.contains(u'\n') ? QStringLiteral("$$\n%1\n$$").arg(latex)
                                 : QStringLiteral("$$%1$$").arg(latex));

    qsizetype replaceBegin = spec.sourceBegin;
    qsizetype replaceEnd = spec.sourceEnd;
    QString prefix;
    QString suffix;

    if (inlineMode) {
        if (replaceBegin >= 2 && markdown[replaceBegin - 1] == u'\n' && markdown[replaceBegin - 2] == u'\n' &&
            replaceBegin >= 3 && markdown[replaceBegin - 3] != u'\n') {
            replaceBegin -= 2;
            prefix = QStringLiteral(" ");
        }
        if (replaceEnd + 2 <= markdown.size() && markdown[replaceEnd] == u'\n' && markdown[replaceEnd + 1] == u'\n' &&
            replaceEnd + 2 < markdown.size() && markdown[replaceEnd + 2] != u'\n') {
            replaceEnd += 2;
            suffix = QStringLiteral(" ");
        }
    }

    const QString inserted = prefix + formula + suffix;
    qsizetype caret = replaceBegin + inserted.size();
    if (!inlineMode) {
        // Place caret past trailing delimiter line when available so LivePreview renders the formula immediately.
        if (replaceEnd < markdown.size() && markdown[replaceEnd] == u'\n') ++caret;
        else if (replaceBegin > 0 && markdown[replaceBegin - 1] == u'\n') caret = replaceBegin - 1;
    }
    return {replaceBegin, replaceEnd - replaceBegin, inserted, caret};
}

FormulaEdit buildToggleFormulaGeoGebraEdit(const QString &markdown, qsizetype pos, qsizetype selEnd,
                                           bool *toggledToGeoGebra) {
    const auto match = findFormulaOrGeoGebraAt(markdown, pos, selEnd);
    if (!match) return {};
    if (match->kind == FormulaSpanMatch::Kind::GeoGebraFence) {
        if (toggledToGeoGebra) *toggledToGeoGebra = false;
        return buildGeoGebraToLatexEdit(markdown, match->geoGebra);
    }
    if (toggledToGeoGebra) *toggledToGeoGebra = true;
    return buildFenceInsertionFromMatch(markdown, *match);
}

} // namespace core
