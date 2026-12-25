#pragma once

// 图标处理面板：只做 QImage 缩放与 PNG 落盘，不涉及 FPK 打包逻辑。

#include <QString>
#include <QStringList>
#include <QWidget>

#include "Validation.h"

class QLineEdit;
class QLabel;
class QPushButton;
class QTextBrowser;
class QImage;

class IconProcessor : public QWidget {
    Q_OBJECT

public:
    explicit IconProcessor(QWidget* parent = nullptr);

    void setProjectDir(const QString& dir);

    // manifest 声明 desktop_uidir 时，检查 app/{uidir}/images/ 下的入口图标
    static CheckList checkEntryIcons(const QString& projectDir, const QString& uiDir);

    // 保留最近 keep 个 .bak 备份；旧式无时间戳 .bak 一并纳入清理，
    // 返回被清理的旧式文件名，便于调用方写日志
    static QStringList pruneBackups(const QString& dir, const QString& name, int keep);

signals:
    void logMessage(const QString& text);
    void iconsChanged();

private:
    void buildUi();
    void chooseSource();
    void chooseOutputDir();
    void generate();
    void copyToProject();
    void showResult(const CheckList& list);
    void updatePreview(const QImage& image);

    QString m_projectDir;
    QString m_generatedDir;
    bool m_hasGenerated = false;

    QLineEdit* m_srcEdit = nullptr;
    QLineEdit* m_outEdit = nullptr;
    QLabel* m_preview = nullptr;
    QPushButton* m_generateBtn = nullptr;
    QPushButton* m_copyBtn = nullptr;
    QTextBrowser* m_result = nullptr;
};