#include <QFileInfo>
#include <QIcon>
#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include "backend.h"

int main(int argc, char **argv) {
    QGuiApplication app(argc, argv);
    app.setApplicationName("nekont");
    app.setDesktopFileName("nekont");
    app.setWindowIcon(QIcon(":/nekont.svg"));
    app.setOrganizationName("nekoNT");
    app.setApplicationVersion(NEKONT_VERSION);
    QQuickStyle::setStyle("Basic");
    Backend backend;
    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty("systemPackage", QFileInfo::exists(app.applicationDirPath() + "/../debian-package"));
    engine.rootContext()->setContextProperty("backend", &backend);
    QObject::connect(&engine, &QQmlApplicationEngine::objectCreationFailed, &app, [] { QCoreApplication::exit(1); }, Qt::QueuedConnection);
    engine.loadFromModule("NekoNT", "Main");
    return app.exec();
}
