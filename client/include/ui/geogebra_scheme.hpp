#pragma once

#include <QString>
#include <QWebEngineUrlSchemeHandler>

class QWebEngineProfile;
class QWebEngineUrlRequestJob;

namespace ui {

void registerGeoGebraUrlScheme();
QString findGeoGebraBundleRoot();
bool isGeoGebraBundleAvailable();
QString geoGebraBundleInstallPath();
QWebEngineProfile *sharedGeoGebraProfile();

class GeoGebraUrlSchemeHandler final : public QWebEngineUrlSchemeHandler {
    Q_OBJECT

public:
    explicit GeoGebraUrlSchemeHandler(QObject *parent = nullptr);
    void requestStarted(QWebEngineUrlRequestJob *job) override;
};

} // namespace ui
