#pragma once

#include <QChar>
#include <QList>
#include <QString>
#include <QStringList>
#include <QStringView>
#include <optional>

namespace core {

enum class GeoGebraApp { Graphing, Geometry, ThreeD, Classic, Cas };

struct GeoGebraObjectInfo {
    QString name;
    QString type;
    QString definition;
    QString value;
    QString command;
};

struct GeoGebraSpec {
    enum class Kind { FencedBlock, Attachment };

    static constexpr int defaultHeight = 420;
    static constexpr int minHeight = 220;
    static constexpr int maxHeight = 900;
    static constexpr int headerBarHeight = 36;

    Kind kind{Kind::FencedBlock};
    GeoGebraApp app{GeoGebraApp::Graphing};
    int height{defaultHeight};
    bool showPanel{true};
    QStringList commands;
    QList<GeoGebraObjectInfo> liveObjects;
    QString sourceLatex;
    bool latexInline{false};
    QString materialId;
    QString stateBase64;
    QString attachmentTarget;
    QString attachmentLabel;
    bool attachmentWikilink{false};
    QChar fenceChar{u'`'};
    qsizetype fenceLength{3};
    qsizetype sourceBegin{0};
    qsizetype sourceEnd{0};
    int documentBlockNumber{-1};
    int documentPosition{-1};
};

struct FormulaEdit {
    qsizetype position{0};
    qsizetype removed{0};
    QString inserted;
    qsizetype caret{-1};

    bool isValid() const { return removed > 0 || !inserted.isEmpty(); }
};

struct FormulaSpanMatch {
    enum class Kind { InlineMath, DisplayMath, GeoGebraFence, BareFormula };

    Kind kind{Kind::InlineMath};
    qsizetype begin{0};
    qsizetype end{0};
    QString latex;
    GeoGebraSpec geoGebra;
};

QString geoGebraAppName(GeoGebraApp app);
QString geoGebraAppDisplayName(GeoGebraApp app);
GeoGebraApp parseGeoGebraAppName(QStringView name);
bool isGeoGebraExtension(QStringView target);
QString extractGeoGebraMaterialId(QStringView input);
GeoGebraSpec parseGeoGebraFence(QStringView infoString, QStringView body,
                                qsizetype sourceBegin, qsizetype sourceEnd,
                                QChar fenceChar = u'`', qsizetype fenceLength = 3);
QString serializeGeoGebraFence(const GeoGebraSpec &spec);

GeoGebraApp inferGeoGebraAppForFormula(QStringView expression);
QString normalizeFormulaForLatex(QStringView input);
QStringList latexToGeoGebraCommands(QStringView latex);
QString geoGebraObjectsToLatex(const QList<GeoGebraObjectInfo> &objects, const QStringList &fallbackCommands = {});
QString geoGebraCommandsToLatex(const GeoGebraSpec &spec);
std::optional<QString> tryWrapPastedFormula(const QString &pastedText, const QString &documentText,
                                            qsizetype selBegin, qsizetype selEnd);
std::optional<FormulaSpanMatch> findFormulaOrGeoGebraAt(const QString &markdown, qsizetype pos, qsizetype selEnd = -1);
FormulaEdit buildToggleFormulaGeoGebraEdit(const QString &markdown, qsizetype pos, qsizetype selEnd,
                                           bool *toggledToGeoGebra = nullptr);
FormulaEdit buildGeoGebraToLatexEdit(const QString &markdown, const GeoGebraSpec &spec);

} // namespace core
