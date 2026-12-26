#pragma once

// 负责 fnpack.exe 的探测、版本解析、自动下载、证书导入与 build 调用。
// 所有外部命令均通过 QProcess 异步执行；本类不实现任何 FPK 打包/压缩/签名逻辑。

#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QString>
#include <QStringList>

class QProcess;
class QNetworkAccessManager;
class QNetworkReply;
class QTimer;

struct BuildOptions {
    QString projectDir;
    bool noSign = true;
    QString keyFile;
    QString certFile;
    // 用户显式勾选后才允许：旧版 fnpack 不支持 --nosign 时改用不带参数的 build
    bool allowPlainBuildFallback = false;
};

struct FpkFileInfo {
    QDateTime modified;
    qint64 size = 0;
};

class FnpackManager : public QObject {
    Q_OBJECT

public:
    explicit FnpackManager(QObject* parent = nullptr);
    ~FnpackManager() override;

    QString fnpackPath() const { return m_path; }
    void setFnpackPath(const QString& path);
    QString autoDetect();
    void probeVersion();

    QString version() const { return m_version; }
    bool isVersionBlocked() const;      // 1.3.3：Windows 已知 Bug
    bool mayLackSignSupport() const;    // < 1.3.3：可能不支持签名
    // 版本探测已明确失败（超时/无法解析）：此时版本为空，界面应阻断打包；
    // 与"首次探测尚未完成"区分，后者只是不确定而非失败
    bool probeFailed() const { return m_probeFailed; }
    bool isBusy() const { return m_buildBusy; }
    bool isProbing() const { return m_helpActive || m_capsActive; }
    bool isDownloading() const { return m_reply != nullptr; }

    // 实测得到的命令行能力（不同版本差异很大：1.2.3 无 --nosign / --key / --cert / cert）
    bool capabilitiesKnown() const { return m_capsKnown; }
    bool supportsNoSign() const { return m_supportsNoSign; }
    bool supportsKeyCert() const { return m_supportsKeyCert; }
    bool supportsCertCommand() const { return m_supportsCertCommand; }
    void probeCapabilities();

    // 最近一次打包的实际命令行（含兼容回退后的真实参数），供界面回显
    QString lastCommandLine() const { return m_lastCommandLine; }

    // 从 fnpack 输出中提取最后一行 Error:，失败原因直接进界面而不是只在日志里
    static QString extractErrorLine(const QString& log);

    void startBuild(const BuildOptions& options);
    void cancelBuild();
    void importCertificate(const QString& keyFile, const QString& certFile);
    void downloadVersion(const QString& version, const QString& targetDir);
    void cancelDownload();

    static QStringList supportedDownloadVersions();
    static QString downloadUrlFor(const QString& version);
    static QString officialDocUrl();
    static QString blockedVersionMessage();

signals:
    void logLine(const QString& text);
    void versionChanged(const QString& version);
    void probeFinished(bool ok, const QString& message);
    void busyChanged(bool busy);
    void buildFinished(bool success, const QString& productPath, const QString& message);
    void downloadProgress(qint64 received, qint64 total);
    void downloadFinished(bool ok, const QString& savedPath, const QString& message);
    void certImportFinished(bool ok, const QString& message);
    void capabilitiesChanged();

private:
    void drainOutput(QProcess* process, QString* sink);
    void flushPendingBuildLog();
    void releaseBuildJob();
    QString findProduct(const QString& projectDir, const QString& output) const;
    static QHash<QString, FpkFileInfo> scanFpkFiles(const QString& root);
    static QList<int> parseVersion(const QString& version);

    QString m_path;
    QString m_version;

    QProcess* m_helpProc = nullptr;
    bool m_helpActive = false;
    bool m_helpTimedOut = false; // --help 3 秒无输出：不是 fnpack 程序，已 kill
    bool m_probeFailed = false;  // 版本探测已明确失败（超时或无法解析）
    QString m_helpLog;

    QProcess* m_capsProc = nullptr;
    bool m_capsActive = false;
    bool m_capsTimedOut = false; // build --help 3 秒无输出：能力未知，保持阻断
    QString m_capsLog;
    bool m_capsKnown = false;
    bool m_supportsNoSign = false;
    bool m_supportsKeyCert = false;
    bool m_supportsCertCommand = false;

    QProcess* m_buildProc = nullptr;
    void* m_buildJob = nullptr; // Windows Job Object：父进程被强杀时连带结束 fnpack
    bool m_buildBusy = false;
    bool m_buildActive = false;
    bool m_cancelled = false;
    QString m_lastCommandLine;
    QString m_buildProjectDir;
    QString m_buildLog;
    QString m_pendingBuildLog;   // 待合并刷新的构建日志（每 100 ms 批量发给界面）
    QTimer* m_buildLogTimer = nullptr;
    QHash<QString, FpkFileInfo> m_snapshot;

    QProcess* m_certProc = nullptr;
    bool m_certActive = false;
    QString m_certLog;

    QNetworkAccessManager* m_nam = nullptr;
    QNetworkReply* m_reply = nullptr;
    QString m_downloadDir;
    QString m_downloadVersion;
};