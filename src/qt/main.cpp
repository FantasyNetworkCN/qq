#include "client.h"
#include <QApplication>
#include <QDir>
#include <QImageReader>
#include <QPixmapCache>

int main(int argc, char **argv)
{
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication app(argc, argv);
    app.setApplicationName("QQ");
    app.setStyle("Fusion");
    QImageReader::setAllocationLimit(32);
    QPixmapCache::setCacheLimit(8192);
    const auto dir = QDir::homePath() + "/.cache/qq-login-api";
    if (!QDir().mkpath(dir) || !QDir::setCurrent(dir)) return 1;
    bool resume = true;
    for (;;) {
        Client window;
        window.show();
        window.start(resume);
        const auto result = app.exec();
        if (result != Client::Relogin) return result;
        resume = false;
    }
}
