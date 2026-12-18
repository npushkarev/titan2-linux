#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QScopedPointer>
#include <QUrl>
#include <QVariant>
#include <cstdio>

int main(int argc, char **argv)
{
    QGuiApplication application(argc, argv);
    const QByteArray qml = "import QtQml 2.0\n"
                           "import QMLTermWidget 1.0\n"
                           "QtObject { property var scheme: ColorSchemeManager.findColorScheme('Linux') }\n";
    for (int generation = 0; generation < 3; ++generation) {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(qml, QUrl());
        QScopedPointer<QObject> object(component.create());
        if (!object) {
            std::fprintf(stderr, "%s\n", qPrintable(component.errorString()));
            return 1;
        }
        if (!object->property("scheme").isValid() || object->property("scheme").isNull()) {
            std::fprintf(stderr, "Linux color scheme was not loaded\n");
            return 1;
        }
    }
    return 0;
}
