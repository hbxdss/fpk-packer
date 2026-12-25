#pragma once

#include <QDateTime>
#include <QElapsedTimer>
#include <QHash>
#include <QMainWindow>
#include <QString>

#include "Validation.h"

class QLineEdit;
class QLabel;
class QPushButton;
class QRadioButton;
class QCheckBox;
class QComboBox;
class QProgressBar;
class QPlainTextEdit;
class QTextBrowser;
class QTabWidget;
class QGroupBox;
class QDragEnterEvent;
class QDropEvent;
class QCloseEvent;
class QLockFile;

class FnpackManager;
class ManifestEditor;
class IconProcessor;

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(const QString& initialProject = QString(), QWidget* parent = nullptr);
    ~MainWindow() override;

    // 打开项目目录（按钮、拖拽与命令行参数共用）
    void openProject(const QString& dir);

protected:
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dropEvent(QDropEvent* event) override;
    void closeEvent(QCloseEvent* event) override;

private:
    void buildUi();
    void loadSettings();
    void saveSettings();

    void loadProject(const QString& dir);
    void runPrecheck();
    CheckList checkStructure() const;
    CheckList checkConfigJson() const;
    CheckList checkFnpackState() const;
    void renderReport(const CheckList& list);
    void updateUiState();
    void setBusy(bool busy);
    void appendLog(const QString& text);
    void refreshCertStatus();

    // 打开项目时扫描已有产物，校验旁路标记；坏包在产物行与预检里提示
    void refreshExistingProduct();

    // 同一项目目录同时只允许一个窗口打包，避免两个进程写同一个 .fpk
    bool tryLockProject(QString* holder);
    void releaseProjectLock();
    void updateCollapsedLogText();

    FnpackManager* m_manager = nullptr;
    ManifestEditor* m_manifest = nullptr;
    IconProcessor* m_icons = nullptr;

    // fnpack 探测与下载
    QLineEdit* m_fnpackPath = nullptr;
    QLabel* m_versionLabel = nullptr;
    QComboBox* m_downloadVersion = nullptr;
    QLineEdit* m_downloadDir = nullptr;
    QPushButton* m_downloadBtn = nullptr;
    QProgressBar* m_downloadProgress = nullptr;
    QLabel* m_docLink = nullptr;

    // 签名模式
    QRadioButton* m_debugMode = nullptr;
    QRadioButton* m_signMode = nullptr;
    QLabel* m_debugBanner = nullptr;
    QCheckBox* m_legacyFallback = nullptr;
    QWidget* m_signPanel = nullptr;
    QRadioButton* m_useImportedCert = nullptr;
    QRadioButton* m_useCertFiles = nullptr;
    QPushButton* m_importCertBtn = nullptr;
    QLabel* m_certStatus = nullptr;
    QWidget* m_filesPanel = nullptr; // 显式 --key/--cert 输入区，与“使用已导入证书”互斥高亮
    QLineEdit* m_keyFile = nullptr;
    QLineEdit* m_certFile = nullptr;

    // 项目
    QLabel* m_projectLabel = nullptr;

    // 预检与执行
    QTabWidget* m_tabs = nullptr;
    QTextBrowser* m_report = nullptr;
    QLabel* m_summary = nullptr;
    QPushButton* m_precheckBtn = nullptr;
    QPushButton* m_buildBtn = nullptr;
    QPushButton* m_cancelBtn = nullptr;
    QPushButton* m_openDirBtn = nullptr;
    QLabel* m_statusLabel = nullptr;
    QLabel* m_productLabel = nullptr;
    QPlainTextEdit* m_log = nullptr;
    QPushButton* m_logToggle = nullptr;

    QString m_projectDir;
    QString m_productPath;
    QString m_blockReason;
    QString m_initialProject;

    // 最近一次打包的结论，用于结束后刷新底部状态
    enum class LastBuildState { None, Success, Failure, Cancelled };
    LastBuildState m_lastBuild = LastBuildState::None;
    bool m_lastUnsignedFallback = false; // 上次打包是无签名的兼容旧版产物（不可上架）
    QElapsedTimer m_buildTimer;          // 本次打包计时，用于取消/成功耗时
    QHash<QString, qint64> m_existingProductSizes; // 打包前项目内已有的 .fpk（文件名→大小），用于提示覆盖
    QString m_failureReason; // 上次打包的失败原因（含 fnpack 的 Error: 行），用于状态栏回显
    QString m_productIntegrityWarning; // 已有产物校验失败时的提示（空=无问题）
    QDateTime m_integrityBaseline; // 首次记录的安装时间：早于它的产物视为旧版本产物
    QLockFile* m_projectLock = nullptr; // 打包期间持有的项目锁（放在临时目录，不污染工程）
    bool m_loadingSettings = false; // 正在恢复设置：期间 saveSettings() 直接返回，防止默认值覆盖已存配置
    bool m_busy = false;
    bool m_importingCert = false;
    bool m_hasImportedCert = false;
    int m_errorCount = 0;
    int m_warningCount = 0;
};