#include <QApplication>
#include <QFile>
#include <QFileInfo>
#include <QIcon>
#include <QTextStream>

#include "MainWindow.h"

int main(int argc, char* argv[])
{
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("FpkPacker"));
    QApplication::setOrganizationName(QStringLiteral("hbxdss"));
    QApplication::setApplicationVersion(QStringLiteral("1.0.0"));
    app.setWindowIcon(QIcon(QStringLiteral(":/icons/package.svg")));

    // 统一视觉主题
    QFile qss(QStringLiteral(":/style/style.qss"));
    if (qss.open(QIODevice::ReadOnly | QIODevice::Text)) {
        QTextStream stream(&qss);
        app.setStyleSheet(stream.readAll());
        qss.close();
    }

    // 可选：命令行直接传入项目目录（优先于"恢复上次项目"，避免启动时多跑一遍预检）
    QString argProject;
    if (argc > 1) {
        const QString dir = QString::fromLocal8Bit(argv[1]);
        if (QFileInfo(dir).isDir()) {
            argProject = dir;
        }
    }
    MainWindow window(argProject);
    window.show();
    if (!argProject.isEmpty()) {
        window.openProject(argProject);
    }
    return app.exec();
}