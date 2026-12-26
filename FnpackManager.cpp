#include "FnpackManager.h"

#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>

#ifdef Q_OS_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace {
QStringList versionCandidates()
{
    const QString appDir = QCoreApplication::applicationDirPath();
    const QString home = QDir::homePath();
    QStringList candidates;
    candidates << QDir(appDir).filePath(QStringLiteral("fnpack.exe"));
    candidates << QDir(appDir).filePath(QStringLiteral("fnpack/fnpack.exe"));
    candidates << QDir(appDir).filePath(QStringLiteral("tools/fnpack.exe"));
    candidates << QDir(home).filePath(QStringLiteral("fnpack.exe"));
    candidates << QDir(home).filePath(QStringLiteral("fnpack/fnpack.exe"));
    candidates << QDir(home).filePath(QStringLiteral("Desktop/fnpack.exe"));
    candidates << QDir(home).filePath(QStringLiteral("Desktop/fpk打包/fnpack.exe"));
    candidates << QStringLiteral("C:/fnpack/fnpack.exe");
    candidates << QStringLiteral("C:/Program Files/fnpack/fnpack.exe");
    const QString localAppData =
        QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (!localAppData.isEmpty()) {
        candidates << QDir(localAppData).filePath(QStringLiteral("fnpack/fnpack.exe"));
    }
    return candidates;
}

QString displayCommand(const QString& program, const QStringList& args)
{
    QStringList quoted;
    for (const QString& arg : args) {
        quoted << (arg.contains(QLatin1Char(' ')) ? QStringLiteral("\"%1\"").arg(arg) : arg);
    }
    return QStringLiteral("> \"%1\" %2").arg(program, quoted.join(QLatin1Char(' ')));
}

QString decodeOutput(const QByteArray& bytes)
{
    // UTF-8 优先；解码出 U+FFFD 说明不是合法 UTF-8（老版本混用本地编码），回退
    QString text = QString::fromUtf8(bytes);
    if (text.contains(QChar(0xFFFD))) {
        text = QString::fromLocal8Bit(bytes);
    }
    return text;
}

// Qt 在部分 Windows 语言包下会让 QProcess::errorString() 残留 "%1" 占位符，清掉再展示
QString cleanProcessError(const QString& text)
{
    QString cleaned = text;
    cleaned.remove(QStringLiteral("%1 "));
    cleaned.remove(QStringLiteral("%1"));
    return cleaned.trimmed();
}

#ifdef Q_OS_WIN
// 把 fnpack 子进程放进 Job Object 并设置 KILL_ON_JOB_CLOSE：
// 外壳被强杀/崩溃时句柄随之关闭，内核会连带结束 fnpack，避免残留进程继续写 .fpk。
// 失败（例如进程已在别的 Job 里）时返回 nullptr，退化为原有行为。
HANDLE attachKillOnCloseJob(qint64 pid)
{
    if (pid <= 0) {
        return nullptr;
    }
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) {
        return nullptr;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info))) {
        CloseHandle(job);
        return nullptr;
    }
    HANDLE process =
        OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid));
    if (!process) {
        CloseHandle(job);
        return nullptr;
    }
    const BOOL assigned = AssignProcessToJobObject(job, process);
    CloseHandle(process);
    if (!assigned) {
        CloseHandle(job);
        return nullptr;
    }
    return job;
}
#endif
} // namespace

FnpackManager::FnpackManager(QObject* parent)
    : QObject(parent)
    , m_nam(new QNetworkAccessManager(this))
{
}

FnpackManager::~FnpackManager()
{
    releaseBuildJob();
    if (m_buildProc) {
        m_buildProc->kill();
    }
    if (m_reply) {
        m_reply->abort();
    }
}

QString FnpackManager::extractErrorLine(const QString& log)
{
    // 优先取带 "Error:" 前缀的行（1.3.4 风格）；
    // 1.2.3 不打该前缀，退而取最后一行包含 failed / invalid / error 的非空输出
    QString lastError;
    QString lastFailed;
    const QStringList lines = log.split(QLatin1Char('\n'));
    for (const QString& line : lines) {
        const QString trimmed = line.trimmed();
        if (trimmed.isEmpty()) {
            continue;
        }
        if (trimmed.startsWith(QStringLiteral("Error:"), Qt::CaseInsensitive)) {
            lastError = trimmed;
        } else if (trimmed.contains(QStringLiteral("failed"), Qt::CaseInsensitive)
                   || trimmed.contains(QStringLiteral("invalid"), Qt::CaseInsensitive)
                   || trimmed.contains(QStringLiteral("error"), Qt::CaseInsensitive)) {
            lastFailed = trimmed;
        }
    }
    return lastError.isEmpty() ? lastFailed : lastError;
}

QStringList FnpackManager::supportedDownloadVersions()
{
    // 1.3.3 在 Windows 上存在已知 Bug，不列入可下载选项
    return {QStringLiteral("1.2.3"), QStringLiteral("1.3.4")};
}

QString FnpackManager::downloadUrlFor(const QString& version)
{
    return QStringLiteral("https://static2.fnnas.com/fnpack/fnpack-%1-windows-amd64").arg(version);
}

QString FnpackManager::officialDocUrl()
{
    return QStringLiteral("https://developer.fnnas.com/docs/cli/fnpack/");
}

QString FnpackManager::blockedVersionMessage()
{
    return QStringLiteral(
        "fnpack 1.3.3 在 Windows 上存在已知 Bug：打包在压缩落盘阶段失败，但退出码为 0 且不生成 "
        ".fpk 文件。请更换为 1.2.3 或其他可用版本。");
}

void FnpackManager::setFnpackPath(const QString& path)
{
    m_path = path;
    m_version.clear();
    m_probeFailed = false;
    m_capsKnown = false;
    m_supportsNoSign = false;
    m_supportsKeyCert = false;
    m_supportsCertCommand = false;
    emit versionChanged(m_version);
    emit capabilitiesChanged();
    if (!path.isEmpty() && QFileInfo::exists(path)) {
        probeVersion();
    }
}

void FnpackManager::probeCapabilities()
{
    if (m_path.isEmpty() || !QFileInfo::exists(m_path) || m_capsActive) {
        return;
    }
    m_capsActive = true;
    m_capsLog.clear();
    m_capsProc = new QProcess(this);
    m_capsProc->setWorkingDirectory(QDir::homePath());

    connect(m_capsProc, &QProcess::readyReadStandardOutput, this,
            [this]() { drainOutput(m_capsProc, &m_capsLog); });
    connect(m_capsProc, &QProcess::readyReadStandardError, this,
            [this]() { drainOutput(m_capsProc, &m_capsLog); });
    connect(m_capsProc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (!m_capsActive || error != QProcess::FailedToStart) {
            return;
        }
        m_capsActive = false;
        m_capsProc->deleteLater();
        m_capsProc = nullptr;
    });
    connect(m_capsProc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this](int, QProcess::ExitStatus) {
                if (!m_capsActive) {
                    return;
                }
                m_capsActive = false;
                QProcess* proc = m_capsProc;
                m_capsProc = nullptr;
                drainOutput(proc, &m_capsLog);
                proc->deleteLater();

                // 超时被 kill：能力未知（m_capsKnown 保持 false），界面会按"fnpack 未就绪"阻断
                if (m_capsTimedOut) {
                    emit logLine(QStringLiteral(
                        "能力探测超时：这不是 fnpack 程序或 fnpack 无响应，打包已被禁用"));
                    return;
                }

                m_supportsNoSign = m_capsLog.contains(QStringLiteral("--nosign"));
                m_supportsKeyCert = m_capsLog.contains(QStringLiteral("--key"))
                    && m_capsLog.contains(QStringLiteral("--cert"));
                m_supportsCertCommand = m_helpLog.contains(QStringLiteral("cert"));
                m_capsKnown = true;
                emit capabilitiesChanged();
                emit logLine(QStringLiteral("命令行能力：--nosign %1，--key/--cert %2，cert 子命令 %3")
                                 .arg(m_supportsNoSign ? QStringLiteral("支持") : QStringLiteral("不支持"),
                                      m_supportsKeyCert ? QStringLiteral("支持") : QStringLiteral("不支持"),
                                      m_supportsCertCommand ? QStringLiteral("支持") : QStringLiteral("不支持")));
            });

    m_capsProc->start(m_path, {QStringLiteral("build"), QStringLiteral("--help")});
    m_capsTimedOut = false;
    QTimer* capsTimeout = new QTimer(m_capsProc);
    capsTimeout->setSingleShot(true);
    connect(capsTimeout, &QTimer::timeout, this, [this]() {
        if (!m_capsActive) {
            return;
        }
        m_capsTimedOut = true;
        m_capsProc->kill();
    });
    capsTimeout->start(3000);
}

QString FnpackManager::autoDetect()
{
    for (const QString& candidate : versionCandidates()) {
        if (QFileInfo::exists(candidate)) {
            return QDir::cleanPath(candidate);
        }
    }
    const QString fromPath = QStandardPaths::findExecutable(QStringLiteral("fnpack"));
    if (!fromPath.isEmpty()) {
        return QDir::cleanPath(fromPath);
    }
    return QString();
}

QList<int> FnpackManager::parseVersion(const QString& version)
{
    QList<int> parts;
    const QStringList pieces = version.split(QLatin1Char('.'));
    for (const QString& piece : pieces) {
        bool ok = false;
        const int value = piece.toInt(&ok);
        parts << (ok ? value : 0);
    }
    return parts;
}

bool FnpackManager::isVersionBlocked() const
{
    return m_version == QLatin1String("1.3.3");
}

bool FnpackManager::mayLackSignSupport() const
{
    if (m_version.isEmpty()) {
        return false;
    }
    const QList<int> current = parseVersion(m_version);
    const QList<int> baseline = parseVersion(QStringLiteral("1.3.3"));
    const int count = qMax(current.size(), baseline.size());
    for (int i = 0; i < count; ++i) {
        const int a = i < current.size() ? current.at(i) : 0;
        const int b = i < baseline.size() ? baseline.at(i) : 0;
        if (a != b) {
            return a < b;
        }
    }
    return false;
}

void FnpackManager::drainOutput(QProcess* process, QString* sink)
{
    if (!process) {
        return;
    }
    const bool batchForBuild = (sink == &m_buildLog);
    const auto deliver = [this, sink, batchForBuild](const QString& text) {
        if (sink) {
            sink->append(text);
            // 只保留尾部：findProduct / extractErrorLine 只关心最后几行，
            // 海量输出时避免原始日志把内存无限撑大
            constexpr int kMaxSinkChars = 256 * 1024;
            if (sink->size() > kMaxSinkChars) {
                sink->remove(0, sink->size() - kMaxSinkChars);
            }
        }
        if (batchForBuild) {
            // 构建日志按 100 ms 合并后再发给界面：海量输出时不再逐块追加、拖死界面线程
            m_pendingBuildLog.append(text);
            if (m_buildLogTimer && !m_buildLogTimer->isActive()) {
                m_buildLogTimer->start();
            }
        } else {
            emit logLine(text);
        }
    };
    // fnpack 是 Go 程序，1.2.3/1.3.4 输出均为 UTF-8；先按 UTF-8 解码，
    // 出现 U+FFFD 替换字符（说明不是合法 UTF-8）再回退系统本地编码，避免中文路径乱码
    const QByteArray out = process->readAllStandardOutput();
    if (!out.isEmpty()) {
        deliver(decodeOutput(out));
    }
    const QByteArray err = process->readAllStandardError();
    if (!err.isEmpty()) {
        deliver(decodeOutput(err));
    }
}

void FnpackManager::flushPendingBuildLog()
{
    if (m_pendingBuildLog.isEmpty()) {
        return;
    }
    const QString text = m_pendingBuildLog;
    m_pendingBuildLog.clear();
    emit logLine(text);
}

void FnpackManager::probeVersion()
{
    if (m_path.isEmpty() || !QFileInfo::exists(m_path) || m_helpActive) {
        return;
    }
    // 重新探测版本会推翻上一轮能力结论：中止仍在进行的旧能力探测，
    // 否则它的 m_capsActive 会把这一轮的能力探测直接挡掉，导致能力永远用旧版本的值
    if (m_capsActive) {
        m_capsActive = false;
        m_capsTimedOut = false;
        if (m_capsProc) {
            QProcess* stale = m_capsProc;
            m_capsProc = nullptr;
            stale->blockSignals(true);
            stale->kill();
            stale->deleteLater();
        }
    }
    m_helpActive = true;
    m_helpTimedOut = false;
    m_probeFailed = false;
    m_helpLog.clear();
    m_helpProc = new QProcess(this);
    m_helpProc->setWorkingDirectory(QDir::homePath());

    connect(m_helpProc, &QProcess::readyReadStandardOutput, this,
            [this]() { drainOutput(m_helpProc, &m_helpLog); });
    connect(m_helpProc, &QProcess::readyReadStandardError, this,
            [this]() { drainOutput(m_helpProc, &m_helpLog); });
    connect(m_helpProc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (!m_helpActive) {
            return;
        }
        if (error == QProcess::FailedToStart) {
            m_helpActive = false;
            m_probeFailed = true;
            emit probeFinished(false, QStringLiteral("无法启动 fnpack：%1").arg(cleanProcessError(m_helpProc->errorString())));
            m_helpProc->deleteLater();
            m_helpProc = nullptr;
        }
    });
    connect(m_helpProc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this](int code, QProcess::ExitStatus status) {
                if (!m_helpActive) {
                    return;
                }
                m_helpActive = false;
                QProcess* proc = m_helpProc;
                m_helpProc = nullptr;
                drainOutput(proc, &m_helpLog);
                const QString output = m_helpLog;
                proc->deleteLater();

                // --help 输出中解析版本号（退出码可能非 0，不作为失败依据）
                static const QRegularExpression re(QStringLiteral("(\\d+\\.\\d+\\.\\d+)"));
                const QRegularExpressionMatch match = re.match(output);
                if (m_helpTimedOut) {
                    m_version.clear();
                    m_probeFailed = true;
                    emit versionChanged(m_version);
                    emit probeFinished(false,
                                       QStringLiteral(
                                           "探测超时：3 秒内无 --help 输出，这不是 fnpack 程序（进程已终止）"));
                    return;
                }
                if (match.hasMatch()) {
                    m_version = match.captured(1);
                    m_probeFailed = false;
                    emit versionChanged(m_version);
                    emit probeFinished(true, QStringLiteral("fnpack 版本：%1").arg(m_version));
                    probeCapabilities();
                } else {
                    m_version.clear();
                    m_probeFailed = true;
                    emit versionChanged(m_version);
                    emit probeFinished(false,
                                       QStringLiteral("未能从 fnpack --help 输出解析版本号（退出码 %1，状态 %2）")
                                           .arg(code)
                                           .arg(status == QProcess::NormalExit ? QStringLiteral("正常")
                                                                              : QStringLiteral("崩溃")));
                }
            });

    emit logLine(displayCommand(m_path, {QStringLiteral("--help")}));
    // 非 fnpack 程序（如记事本）对 --help 无响应会一直挂着：3 秒超时 kill，避免探测进程残留
    m_helpTimedOut = false;
    QTimer* helpTimeout = new QTimer(m_helpProc);
    helpTimeout->setSingleShot(true);
    connect(helpTimeout, &QTimer::timeout, this, [this]() {
        if (!m_helpActive) {
            return;
        }
        m_helpTimedOut = true;
        emit logLine(QStringLiteral("探测超时：正在终止探测进程（疑似不是 fnpack 程序）"));
        m_helpProc->kill();
    });
    helpTimeout->start(3000);
    m_helpProc->start(m_path, {QStringLiteral("--help")});
}

QHash<QString, FpkFileInfo> FnpackManager::scanFpkFiles(const QString& root)
{
    QHash<QString, FpkFileInfo> result;
    if (root.isEmpty() || !QFileInfo(root).isDir()) {
        return result;
    }
    QDirIterator it(root, {QStringLiteral("*.fpk")}, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        const QFileInfo info = it.fileInfo();
        result.insert(info.absoluteFilePath(), FpkFileInfo{info.lastModified(), info.size()});
    }
    return result;
}

QString FnpackManager::findProduct(const QString& projectDir, const QString& output) const
{
    // 1) 优先采信 fnpack 自己输出的 .fpk 路径
    static const QRegularExpression re(QStringLiteral("([^\\s\"'<>|]+\\.fpk)"));
    QRegularExpressionMatchIterator it = re.globalMatch(output);
    QString best;
    qint64 bestSize = 0;
    while (it.hasNext()) {
        const QRegularExpressionMatch match = it.next();
        QString candidate = match.captured(1);
        if (QFileInfo(candidate).isRelative()) {
            candidate = QDir(projectDir).filePath(candidate);
        }
        const QFileInfo info(candidate);
        if (info.exists() && info.isFile() && info.size() > 0) {
            if (info.size() >= bestSize) {
                bestSize = info.size();
                best = info.absoluteFilePath();
            }
        }
    }
    if (!best.isEmpty()) {
        return best;
    }

    // 2) 对比打包前快照，找出新增或被改写的 .fpk
    const QHash<QString, FpkFileInfo> current = scanFpkFiles(projectDir);
    QString newest;
    QDateTime newestTime;
    for (auto i = current.constBegin(); i != current.constEnd(); ++i) {
        if (i.value().size <= 0) {
            continue;
        }
        const bool isNew = !m_snapshot.contains(i.key());
        const bool changed = m_snapshot.contains(i.key())
            && (m_snapshot.value(i.key()).size != i.value().size
                || m_snapshot.value(i.key()).modified != i.value().modified);
        if (isNew || changed) {
            if (newest.isNull() || i.value().modified > newestTime) {
                newestTime = i.value().modified;
                newest = i.key();
            }
        }
    }
    return newest;
}

void FnpackManager::startBuild(const BuildOptions& options)
{
    if (m_buildBusy || m_path.isEmpty()) {
        return;
    }
    // 能力兜底：预检已红色阻断旧版内核的签名组合，这里再挡一次，避免绕过预检直接发起必败的命令
    if (!options.noSign && m_capsKnown && !m_supportsKeyCert) {
        const QString message = QStringLiteral(
            "打包失败：当前 fnpack 不支持 --key / --cert（签名打包必失败），请改用 1.3.4。");
        emit logLine(message);
        emit buildFinished(false, QString(), message);
        return;
    }

    QStringList args;
    args << QStringLiteral("build");
    if (options.noSign) {
        if (m_capsKnown && !m_supportsNoSign && options.allowPlainBuildFallback) {
            emit logLine(QStringLiteral(
                "当前 fnpack 不支持 --nosign，已按用户勾选的兼容选项改用不带参数的 build（该版本不进行签名）。"));
        } else {
            args << QStringLiteral("--nosign");
        }
    } else if (!options.keyFile.isEmpty() && !options.certFile.isEmpty()) {
        args << QStringLiteral("--key") << options.keyFile << QStringLiteral("--cert") << options.certFile;
    }

    m_buildProjectDir = options.projectDir;
    m_buildLog.clear();
    m_pendingBuildLog.clear();
    if (!m_buildLogTimer) {
        m_buildLogTimer = new QTimer(this);
        m_buildLogTimer->setSingleShot(true);
        m_buildLogTimer->setInterval(100);
        connect(m_buildLogTimer, &QTimer::timeout, this, [this]() { flushPendingBuildLog(); });
    }
    m_cancelled = false;
    m_snapshot = scanFpkFiles(options.projectDir);

    m_buildProc = new QProcess(this);
    m_buildProc->setWorkingDirectory(options.projectDir);
    m_buildProc->setProcessChannelMode(QProcess::SeparateChannels);

    connect(m_buildProc, &QProcess::readyReadStandardOutput, this,
            [this]() { drainOutput(m_buildProc, &m_buildLog); });
    connect(m_buildProc, &QProcess::readyReadStandardError, this,
            [this]() { drainOutput(m_buildProc, &m_buildLog); });
    connect(m_buildProc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (!m_buildActive || error != QProcess::FailedToStart) {
            return;
        }
        m_buildActive = false;
        m_buildBusy = false;
        releaseBuildJob();
        const QString message = QStringLiteral("无法启动 fnpack：%1").arg(cleanProcessError(m_buildProc->errorString()));
        emit logLine(message);
        emit busyChanged(false);
        emit buildFinished(false, QString(), message);
        m_buildProc->deleteLater();
        m_buildProc = nullptr;
    });
    connect(m_buildProc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this](int code, QProcess::ExitStatus status) {
                if (!m_buildActive) {
                    return;
                }
                m_buildActive = false;
                m_buildBusy = false;
                releaseBuildJob();
                QProcess* proc = m_buildProc;
                m_buildProc = nullptr;
                drainOutput(proc, &m_buildLog);
                proc->deleteLater();
                // 先冲掉合并缓冲，保证结果消息之前日志已完整送达界面
                flushPendingBuildLog();

                emit busyChanged(false);

                if (m_cancelled) {
                    const QString message = QStringLiteral("用户已取消");
                    emit logLine(message);
                    emit buildFinished(false, QString(), message);
                    return;
                }

                // 不信任退出码：主动校验产物是否真实存在且非空
                const QString product = findProduct(m_buildProjectDir, m_buildLog);
                if (product.isEmpty()) {
                    QString message =
                        code == 0
                        ? QStringLiteral("打包失败：未生成有效的 .fpk 文件。fnpack 退出码为 0，但产物缺失。")
                        : QStringLiteral("打包失败：未生成有效的 .fpk 文件。fnpack 退出码为 %1，产物缺失。")
                              .arg(code);
                    // 把 fnpack 自己报出的错误原因带上，用户不必翻日志
                    const QString errorLine = extractErrorLine(m_buildLog);
                    if (!errorLine.isEmpty()) {
                        message += QStringLiteral("\nfnpack 原因：%1").arg(errorLine);
                    }
                    emit logLine(message);
                    emit buildFinished(false, QString(), message);
                    return;
                }

                const QFileInfo info(product);
                const QString message = QStringLiteral("打包成功：%1（%2 KB，退出码 %3，状态 %4）")
                                            .arg(product)
                                            .arg(info.size() / 1024.0, 0, 'f', 1)
                                            .arg(code)
                                            .arg(status == QProcess::NormalExit
                                                     ? QStringLiteral("正常")
                                                     : QStringLiteral("崩溃"));
                emit logLine(message);
                emit buildFinished(true, product, message);
            });

    m_lastCommandLine = displayCommand(m_path, args);
    m_buildBusy = true;
    m_buildActive = true;
    emit busyChanged(true);
    emit logLine(m_lastCommandLine);
    // 兜底超时：子进程不退出（如误选了非 fnpack 程序）时界面不能永久卡在"正在打包"
    QTimer* buildTimeout = new QTimer(m_buildProc);
    buildTimeout->setSingleShot(true);
    connect(buildTimeout, &QTimer::timeout, this, [this]() {
        if (!m_buildActive) {
            return;
        }
        m_cancelled = true;
        emit logLine(QStringLiteral("打包超过 30 分钟仍未结束，已强制终止 fnpack 进程"));
        m_buildProc->kill();
        releaseBuildJob();
    });
    buildTimeout->start(30 * 60 * 1000);
    // 进程起来后再入 Job：QProcess::start 是异步的，started 时 pid 才有效
    connect(m_buildProc, &QProcess::started, this, [this]() {
#ifdef Q_OS_WIN
        if (m_buildProc) {
            m_buildJob = attachKillOnCloseJob(m_buildProc->processId());
        }
#endif
    });
    m_buildProc->start(m_path, args);
}

void FnpackManager::releaseBuildJob()
{
#ifdef Q_OS_WIN
    if (m_buildJob) {
        // Job 设置的是 KILL_ON_JOB_CLOSE：关闭句柄会连带结束仍在 Job 内的 fnpack
        CloseHandle(static_cast<HANDLE>(m_buildJob));
        m_buildJob = nullptr;
    }
#endif
}

void FnpackManager::cancelBuild()
{
    if (m_buildProc && m_buildBusy) {
        m_cancelled = true;
        emit logLine(QStringLiteral("正在终止打包进程…"));
        m_buildProc->kill();
        releaseBuildJob();
    }
}

void FnpackManager::importCertificate(const QString& keyFile, const QString& certFile)
{
    if (m_certActive || m_path.isEmpty()) {
        return;
    }
    m_certActive = true;
    m_certLog.clear();
    m_certProc = new QProcess(this);
    m_certProc->setWorkingDirectory(QDir::homePath());

    connect(m_certProc, &QProcess::readyReadStandardOutput, this,
            [this]() { drainOutput(m_certProc, &m_certLog); });
    connect(m_certProc, &QProcess::readyReadStandardError, this,
            [this]() { drainOutput(m_certProc, &m_certLog); });
    connect(m_certProc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (!m_certActive || error != QProcess::FailedToStart) {
            return;
        }
        m_certActive = false;
        const QString message = QStringLiteral("无法启动 fnpack：%1").arg(cleanProcessError(m_certProc->errorString()));
        emit logLine(message);
        emit certImportFinished(false, message);
        m_certProc->deleteLater();
        m_certProc = nullptr;
    });
    connect(m_certProc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this](int code, QProcess::ExitStatus status) {
                if (!m_certActive) {
                    return;
                }
                m_certActive = false;
                QProcess* proc = m_certProc;
                m_certProc = nullptr;
                drainOutput(proc, &m_certLog);
                const QString tail = m_certLog;
                proc->deleteLater();

                const bool ok = code == 0 && status == QProcess::NormalExit;
                const QString message = ok
                    ? QStringLiteral("证书导入成功，打包将自动使用本地已导入证书。")
                    : QStringLiteral("证书导入失败（退出码 %1）。%2").arg(code).arg(tail.trimmed());
                emit logLine(message);
                emit certImportFinished(ok, message);
            });

    const QStringList args = {QStringLiteral("cert"), QStringLiteral("import"),
                              QStringLiteral("-key"), keyFile,
                              QStringLiteral("-crt"), certFile};
    emit logLine(displayCommand(m_path, args));
    m_certProc->start(m_path, args);
}

void FnpackManager::downloadVersion(const QString& version, const QString& targetDir)
{
    if (m_reply) {
        return;
    }
    if (!QDir().mkpath(targetDir)) {
        emit downloadFinished(false, QString(), QStringLiteral("无法创建目录：%1").arg(targetDir));
        return;
    }

    m_downloadDir = targetDir;
    m_downloadVersion = version;

    QNetworkRequest request{QUrl(downloadUrlFor(version))};
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("FpkPacker/1.0"));

    emit logLine(QStringLiteral("开始下载：%1").arg(downloadUrlFor(version)));
    m_reply = m_nam->get(request);

    connect(m_reply, &QNetworkReply::downloadProgress, this,
            [this](qint64 received, qint64 total) { emit downloadProgress(received, total); });
    connect(m_reply, &QNetworkReply::finished, this, [this]() {
        QNetworkReply* reply = m_reply;
        m_reply = nullptr;
        reply->deleteLater();
        emit downloadProgress(0, 0);

        if (reply->error() != QNetworkReply::NoError) {
            const QString message = QStringLiteral("下载失败：%1").arg(reply->errorString());
            emit logLine(message);
            emit downloadFinished(false, QString(), message);
            return;
        }

        const QByteArray data = reply->readAll();
        // 官方 Windows 产物为 PE 可执行文件，先做最基本的落盘前检查
        if (data.size() < 1024 || !data.startsWith("MZ")) {
            const QString message =
                QStringLiteral("下载内容不是有效的 Windows 可执行文件（缺少 MZ 头，大小 %1 字节），已中止保存。")
                    .arg(data.size());
            emit logLine(message);
            emit downloadFinished(false, QString(), message);
            return;
        }

        // 官方文件名无 .exe 后缀：先按原名落盘，再重命名为 fnpack.exe
        const QString rawPath =
            QDir(m_downloadDir).filePath(QStringLiteral("fnpack-%1-windows-amd64").arg(m_downloadVersion));
        QFile raw(rawPath);
        if (!raw.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            const QString message = QStringLiteral("写入失败：%1").arg(raw.errorString());
            emit logLine(message);
            emit downloadFinished(false, QString(), message);
            return;
        }
        raw.write(data);
        raw.close();

        const QString finalPath = QDir(m_downloadDir).filePath(QStringLiteral("fnpack.exe"));
        if (QFileInfo::exists(finalPath) && !QFile::remove(finalPath)) {
            const QString message = QStringLiteral("无法覆盖已存在的 %1").arg(finalPath);
            emit logLine(message);
            emit downloadFinished(false, QString(), message);
            return;
        }
        if (!QFile::rename(rawPath, finalPath)) {
            const QString message = QStringLiteral("重命名为 fnpack.exe 失败：%1").arg(rawPath);
            emit logLine(message);
            emit downloadFinished(false, QString(), message);
            return;
        }

        const QString message =
            QStringLiteral("下载完成：%1（%2 KB）").arg(finalPath).arg(data.size() / 1024.0, 0, 'f', 1);
        emit logLine(message);
        emit downloadFinished(true, finalPath, message);
        setFnpackPath(finalPath); // 自动填入路径并探测版本
    });
}

void FnpackManager::cancelDownload()
{
    if (m_reply) {
        m_reply->abort();
    }
}