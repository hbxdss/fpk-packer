#pragma once

// manifest 是 key=value 纯文本，不是 JSON。
// 本类只做纯文本读写与字段校验，未知字段与注释原样保留。

#include <QDateTime>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QWidget>

#include "Validation.h"

class QLineEdit;
class QComboBox;
class QPlainTextEdit;
class QLabel;

class ManifestEditor : public QWidget {
    Q_OBJECT

public:
    explicit ManifestEditor(QWidget* parent = nullptr);

    bool load(const QString& filePath, QString* error);
    bool save(QString* error);
    bool reload(QString* error);
    void clear();

    bool isLoaded() const { return m_loaded; }
    bool isDirty() const { return m_dirty; }              // 用户在界面上改过、尚未保存
    bool externalModified() const;                        // 磁盘文件在加载后被外部改动
    bool sourceWasLegacy() const { return m_loaded && !m_sourceWasUtf8; } // 源文件非 UTF-8
    QString filePath() const { return m_path; }

    // 读取当前界面值（未知字段读取文件原值）
    QString value(const QString& key) const;
    CheckList validate() const;
    QStringList unknownKeys() const;

    static QStringList knownKeys();

signals:
    void edited();
    void saved(const QString& path);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void buildUi();
    void parseLines(const QStringList& lines);
    void fillWidgets();
    QString widgetValue(const QString& key) const;

    QString m_path;
    bool m_loaded = false;
    bool m_filling = false;
    bool m_hasBom = false; // 原文带 UTF-8 BOM：保存时原样写回
    bool m_sourceWasUtf8 = true; // 源文件是否为合法 UTF-8；否则按 GB18030 解码
    bool m_dirty = false;  // 界面已改动、尚未保存
    QDateTime m_loadedMtime; // 加载时的文件时间，用于检测外部修改
    qint64 m_loadedSize = 0; // 加载时的文件大小

    QStringList m_lines;             // 原始行，保存时按行回写
    QMap<QString, int> m_lineIndex;  // key -> 行号（首次出现）
    QMap<QString, QString> m_values; // 文件中的原值
    QString m_originalPlatform;      // platform 非法时保留原值

    QLabel* m_fileLabel = nullptr;
    QLineEdit* m_appname = nullptr;
    QLineEdit* m_version = nullptr;
    QLineEdit* m_displayName = nullptr;
    QLineEdit* m_desc = nullptr;
    QLineEdit* m_source = nullptr;
    QComboBox* m_platform = nullptr;
    QLineEdit* m_desktopUiDir = nullptr;
    QLineEdit* m_desktopAppLaunchName = nullptr;
    QLineEdit* m_servicePort = nullptr;
    QComboBox* m_checkPort = nullptr;
    QPlainTextEdit* m_unknownView = nullptr;
};