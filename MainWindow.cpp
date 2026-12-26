#include "MainWindow.h"

#include <algorithm>

#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDesktopServices>
#include <QElapsedTimer>
#include <QDir>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFrame>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QIcon>
#include <QImageReader>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QLabel>
#include <QLineEdit>
#include <QLockFile>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollBar>
#include <QSettings>
#include <QSplitter>
#include <QSslCertificate>
#include <QSslKey>
#include <QStandardPaths>
#include <QScrollArea>
#include <QScreen>
#include <QStyle>
#include <QTabWidget>
#include <QTextBlock>
#include <QTextBrowser>
#include <QTime>
#include <QUrl>
#include <QVBoxLayout>

// Qt 自带 zlib（符号由 Qt6Core 导出），用于流式解压 fpk 的 gzip 容器
#include <QtZlib/zlib.h>

#include "FnpackManager.h"
#include "IconProcessor.h"
#include "ManifestEditor.h"

namespace {
QString levelColor(CheckLevel level)
{
    switch (level) {
    case CheckLevel::Error:
        return QStringLiteral("#d32f2f");
    case CheckLevel::Warning:
        return QStringLiteral("#b26a00");
    default:
        return QStringLiteral("#2e7d32");
    }
}

// 中文按钮的信息弹窗（Qt 默认按钮是英文 OK）
void showInfo(QWidget* parent, const QString& title, const QString& text)
{
    QMessageBox box(QMessageBox::Information, title, text, QMessageBox::Ok, parent);
    box.button(QMessageBox::Ok)->setText(QStringLiteral("知道了"));
    box.exec();
}

// 长路径在对话框里单行顶到边缘很难读：超过阈值时保留头尾、中间省略
QString elideMiddlePath(const QString& path, int keep = 44)
{
    if (path.size() <= keep * 2 + 3) {
        return path;
    }
    return path.left(keep) + QStringLiteral(" … ") + path.right(keep);
}

// 产物旁路标记：记录大小与 SHA-256 前 16 位。fnpack 被强杀时可能留下半个包，
// 下次打开工程靠它判断产物是否完整。
// 标记存放在 %LOCALAPPDATA%/<org>/<app>/markers/<项目路径哈希>/ 下，
// 不再与 .fpk 同级，避免用户手工打包整个工程目录时把 .ok 一起带出去。
QString markerDirForProduct(const QString& product)
{
    const QString projectDir = QFileInfo(product).absolutePath();
    const QString key = QString::fromLatin1(
        QCryptographicHash::hash(projectDir.toUtf8(), QCryptographicHash::Sha1).toHex().left(16));
    return QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation))
        .filePath(QStringLiteral("markers/%1").arg(key));
}

QString productMarkerPath(const QString& product)
{
    return QDir(markerDirForProduct(product))
        .filePath(QFileInfo(product).fileName() + QStringLiteral(".ok"));
}

// 兼容第十一轮写在产物旁边的旧式 .ok：读到就继续认，写入时迁移走
QString legacyMarkerPath(const QString& product)
{
    return product + QStringLiteral(".ok");
}

QString locateMarker(const QString& product)
{
    const QString current = productMarkerPath(product);
    if (QFileInfo::exists(current)) {
        return current;
    }
    const QString legacy = legacyMarkerPath(product);
    if (QFileInfo::exists(legacy)) {
        return legacy;
    }
    return QString();
}

bool writeProductMarker(const QString& product, QString* error)
{
    QFile file(product);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error) {
            *error = QStringLiteral("无法读取产物：%1").arg(file.errorString());
        }
        return false;
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&file)) {
        if (error) {
            *error = QStringLiteral("计算 SHA-256 失败：%1").arg(file.errorString());
        }
        return false;
    }
    file.close();
    const QFileInfo info(product);
    QDir().mkpath(markerDirForProduct(product));
    QFile marker(productMarkerPath(product));
    if (!marker.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (error) {
            *error = marker.errorString();
        }
        return false;
    }
    marker.write(QStringLiteral("size=%1\nsha256=%2\nbuilt=%3\n")
                     .arg(info.size())
                     .arg(QString::fromLatin1(hash.result().toHex().left(16)))
                     .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")))
                     .toUtf8());
    marker.close();
    QFile::remove(legacyMarkerPath(product)); // 旧位置的旁路文件清理掉
    return true;
}

enum class ProductMarkerState { Valid, Missing, Mismatch };

enum class FpkContainerState { Broken, Complete, Unknown };

// 探测上限可用环境变量覆盖，仅供自检把"超限"路径压到小样本上验证
qint64 probeLimitFromEnv(const char* name, qint64 fallback)
{
    bool ok = false;
    const qint64 value = qEnvironmentVariable(name).toLongLong(&ok);
    return ok && value > 0 ? value : fallback;
}

qint64 probeMaxFileSize()
{
    return probeLimitFromEnv("FPK_PROBE_MAX_FILE", qint64(2) * 1024 * 1024 * 1024);
}

// fpk 是 gzip 压缩的 tar（首字节 1F 8B），完整包里一定有 manifest 条目。
// 流式解压并解析 tar 头块；命中 manifest 后继续消耗压缩流到 Z_STREAM_END，
// 由 zlib 校验流尾 CRC32 / ISIZE，manifest 之后被截断或写坏也能发现。
//
// 三态返回：
//   Broken   —— 确认坏包（非 gzip / 解压硬错误 / 流被截断 / 没有 manifest）
//   Complete —— 流完整走到 Z_STREAM_END 且 CRC、ISIZE 校验通过，含 manifest
//   Unknown  —— 超出探测上限（文件过大 / 解压量过大 / 耗时过长），此时立即
//               停止解压返回，不再继续读大包；界面按"未完成完整性校验"提示，
//               绝不冒称"结构完整"
FpkContainerState probeFpkContainer(const QString& path)
{
    const qint64 kMaxFile = probeMaxFileSize();
    const qint64 kMaxOutput =
        probeLimitFromEnv("FPK_PROBE_MAX_OUTPUT", qint64(512) * 1024 * 1024);
    const int kMaxMs = static_cast<int>(probeLimitFromEnv("FPK_PROBE_MAX_MS", 5000));

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return FpkContainerState::Broken;
    }
    // 大包连开头都不读，避免打开工程时界面卡死
    if (file.size() > kMaxFile) {
        return FpkContainerState::Unknown;
    }
    if (file.peek(2) != QByteArray::fromHex("1f8b")) {
        return FpkContainerState::Broken; // 不是 gzip 容器
    }

    z_stream stream{};
    // 15 位窗口 + 16 表示按 gzip 头解析
    if (inflateInit2(&stream, 15 + 16) != Z_OK) {
        return FpkContainerState::Broken;
    }

    QByteArray in(64 * 1024, 0);
    QByteArray out(64 * 1024, 0);
    QByteArray header;
    header.reserve(512);
    qint64 nextHeader = 0;     // 下一个 tar 头块在未压缩流中的偏移
    qint64 consumed = 0;       // 已消费的未压缩字节数
    qint64 producedTotal = 0;  // 累计解压输出（用于解压量上限）
    bool found = false;        // 命中 manifest
    QElapsedTimer elapsed;
    elapsed.start();

    // 单层循环：只有上一批输入被完全消费后才读下一块，
    // 这样输出缓冲满、需多轮解压的大流也不会丢掉未消费的输入
    bool eof = false;
    while (true) {
        if (stream.avail_in == 0) {
            const qint64 n = file.read(in.data(), in.size());
            if (n <= 0) {
                eof = true; // 读到 EOF，之后不再补数据
                stream.next_in = nullptr;
                stream.avail_in = 0;
            } else {
                stream.next_in = reinterpret_cast<Bytef*>(in.data());
                stream.avail_in = static_cast<uInt>(n);
            }
        }

        stream.next_out = reinterpret_cast<Bytef*>(out.data());
        stream.avail_out = static_cast<uInt>(out.size());
        const int rc = inflate(&stream, Z_NO_FLUSH);
        const qint64 produced = out.size() - stream.avail_out;
        producedTotal += produced;

        // rc 非 Z_OK 也非 Z_STREAM_END = 硬错误（CRC / 截断 / 畸形）
        if (rc != Z_OK && rc != Z_STREAM_END) {
            inflateEnd(&stream);
            return FpkContainerState::Broken;
        }

        // 先解析 tar 头（找到 manifest 就可以停解析了）
        if (!found) {
            qint64 index = 0;
            while (index < produced) {
                if (consumed < nextHeader) {
                    const qint64 skip = qMin(nextHeader - consumed, produced - index);
                    consumed += skip;
                    index += skip;
                    continue;
                }
                const qint64 take = qMin<qint64>(512 - header.size(), produced - index);
                header.append(out.constData() + index, static_cast<int>(take));
                consumed += take;
                index += take;
                if (header.size() < 512) {
                    continue;
                }
                if (header == QByteArray(512, 0)) {
                    header.clear();
                    break; // tar 归档结束，剩下的只会是 gzip 尾
                }
                QByteArray name = header.left(100);
                const int nul = name.indexOf('\0');
                if (nul >= 0) {
                    name.truncate(nul);
                }
                if (name == "manifest" || name == "./manifest") {
                    found = true;
                    header.clear();
                    break; // 停止 tar 头解析，继续扫尾
                }
                const QByteArray sizeField = header.mid(124, 12).trimmed();
                bool ok = false;
                const qint64 entrySize = sizeField.isEmpty() ? 0 : sizeField.toLongLong(&ok, 8);
                nextHeader += 512 + (ok ? ((entrySize + 511) / 512) * 512 : 0);
                header.clear();
            }
        }

        // Z_STREAM_END：流完整结束且尾 CRC / ISIZE 校验通过
        if (rc == Z_STREAM_END) {
            inflateEnd(&stream);
            return found ? FpkContainerState::Complete : FpkContainerState::Broken;
        }

        // 上限是真正的出口：超了立刻停，不再继续解压
        if (producedTotal > kMaxOutput || elapsed.elapsed() > kMaxMs) {
            inflateEnd(&stream);
            return FpkContainerState::Unknown;
        }

        // EOF 且输入已耗尽、这一轮也没解出任何数据 → 流被截断（缺 gzip 尾）
        if (eof && stream.avail_in == 0 && produced == 0) {
            inflateEnd(&stream);
            return FpkContainerState::Broken;
        }
    }
}
// 清理超过 90 天未更新的标记目录，避免删除工程后留下永久孤儿
void pruneOldMarkerDirs()
{
    const QString rootPath = QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation))
                                 .filePath(QStringLiteral("markers"));
    QDir root(rootPath);
    if (!root.exists()) {
        return;
    }
    const QDateTime cutoff = QDateTime::currentDateTime().addDays(-90);
    for (const QFileInfo& dirInfo : root.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        // 有标记文件时以文件时间为准（目录 mtime 不随内容改写更新）；空目录才看目录自身
        QDateTime newest = dirInfo.lastModified();
        bool hasMarkers = false;
        QDir dir(dirInfo.absoluteFilePath());
        for (const QFileInfo& marker : dir.entryInfoList(QDir::Files)) {
            if (!hasMarkers) {
                newest = marker.lastModified();
                hasMarkers = true;
            } else if (marker.lastModified() > newest) {
                newest = marker.lastModified();
            }
        }
        if (newest < cutoff) {
            dir.removeRecursively();
        }
    }
}

ProductMarkerState checkProductMarker(const QString& product, QString* detail)
{
    const QString markerPath = locateMarker(product);
    if (markerPath.isEmpty()) {
        if (detail) {
            *detail = QStringLiteral("缺少打包校验标记（.ok）");
        }
        return ProductMarkerState::Missing;
    }
    QFile marker(markerPath);
    if (!marker.open(QIODevice::ReadOnly)) {
        if (detail) {
            *detail = QStringLiteral("校验标记不可读：%1").arg(marker.errorString());
        }
        return ProductMarkerState::Missing;
    }
    qint64 markedSize = -1;
    QString markedHash;
    const QStringList lines = QString::fromUtf8(marker.readAll()).split(QLatin1Char('\n'));
    for (const QString& line : lines) {
        if (line.startsWith(QStringLiteral("size="))) {
            markedSize = line.mid(5).toLongLong();
        } else if (line.startsWith(QStringLiteral("sha256="))) {
            markedHash = line.mid(7).trimmed();
        }
    }
    const QFileInfo info(product);
    if (markedSize != info.size()) {
        if (detail) {
            *detail = QStringLiteral("标记记录 %1 字节，实际 %2 字节").arg(markedSize).arg(info.size());
        }
        return ProductMarkerState::Mismatch;
    }
    QFile file(product);
    if (!file.open(QIODevice::ReadOnly)) {
        if (detail) {
            *detail = QStringLiteral("产物不可读：%1").arg(file.errorString());
        }
        return ProductMarkerState::Mismatch;
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&file)) {
        if (detail) {
            *detail = QStringLiteral("计算 SHA-256 失败");
        }
        return ProductMarkerState::Mismatch;
    }
    const QString actual = QString::fromLatin1(hash.result().toHex().left(16));
    if (markedHash.isEmpty() || markedHash != actual) {
        if (detail) {
            *detail = QStringLiteral("标记 SHA-256 为 %1，实际 %2")
                          .arg(markedHash.isEmpty() ? QStringLiteral("空") : markedHash, actual);
        }
        return ProductMarkerState::Mismatch;
    }
    return ProductMarkerState::Valid;
}

QMessageBox::StandardButton askYesNo(QWidget* parent, const QString& title, const QString& text,
                                     QMessageBox::StandardButton defaultButton = QMessageBox::No)
{
    QMessageBox box(QMessageBox::Question, title, text, QMessageBox::Yes | QMessageBox::No, parent);
    box.button(QMessageBox::Yes)->setText(QStringLiteral("是"));
    box.button(QMessageBox::No)->setText(QStringLiteral("否"));
    box.setDefaultButton(defaultButton);
    return static_cast<QMessageBox::StandardButton>(box.exec());
}

// 体积自适应单位：避免大包显示成 409856.1 KB
QString humanSize(qint64 bytes)
{
    const double kb = bytes / 1024.0;
    if (kb < 1024.0) {
        return QStringLiteral("%1 KB").arg(kb, 0, 'f', 1);
    }
    const double mb = kb / 1024.0;
    if (mb < 1024.0) {
        return QStringLiteral("%1 MB").arg(mb, 0, 'f', 1);
    }
    return QStringLiteral("%1 GB").arg(mb / 1024.0, 0, 'f', 2);
}

// 路径输入框：悬浮显示完整路径（输入框较窄时只能看到末尾）
void syncPathToolTip(QLineEdit* edit)
{
    if (!edit) {
        return;
    }
    QObject::connect(edit, &QLineEdit::textChanged, edit, [edit](const QString& text) {
        edit->setToolTip(text.isEmpty() ? QString() : QDir::toNativeSeparators(text));
    });
}

// 切换用于 QSS 命中的 objectName，并强制重新求值样式
void applyTone(QWidget* widget, const QString& objectName)
{
    if (!widget) {
        return;
    }
    widget->setObjectName(objectName);
    widget->style()->unpolish(widget);
    widget->style()->polish(widget);
}

QString levelPrefix(CheckLevel level)
{
    switch (level) {
    case CheckLevel::Error:
        return QStringLiteral("[阻断] ");
    case CheckLevel::Warning:
        return QStringLiteral("[警告] ");
    default:
        return QStringLiteral("[通过] ");
    }
}

// 签名前置校验：显式 --key/--cert 至少要是可读的 PEM。
// 说明：fnpack 只接受飞牛官方签发的证书，本地无法离线判定"是否被 fnOS 认可"，
// 因此这里只做 PEM 结构校验（能挡住空文件/非 PEM 等必然失败的情形），
// 自签名/非官方证书给黄色警告而不是硬阻断（避免误伤合法证书）。
struct CertFileCheck {
    bool ok = true;
    bool selfSigned = false;
    QString error;
};

CertFileCheck checkCertFiles(const QString& keyPath, const QString& crtPath)
{
    CertFileCheck result;
    const auto readAll = [](const QString& path) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            return QByteArray();
        }
        return file.readAll();
    };

    const QByteArray keyData = readAll(keyPath);
    if (keyData.isEmpty()) {
        result.ok = false;
        result.error = QStringLiteral("私钥文件为空或无法读取：%1").arg(keyPath);
        return result;
    }
    if (!keyData.contains("-----BEGIN") || !keyData.contains("PRIVATE KEY")) {
        result.ok = false;
        result.error = QStringLiteral("私钥不是有效的 PEM（缺少 PRIVATE KEY 段）：%1").arg(keyPath);
        return result;
    }

    const QByteArray crtData = readAll(crtPath);
    if (crtData.isEmpty()) {
        result.ok = false;
        result.error = QStringLiteral("证书文件为空或无法读取：%1").arg(crtPath);
        return result;
    }
    if (!crtData.contains("-----BEGIN") || !crtData.contains("CERTIFICATE")) {
        result.ok = false;
        result.error = QStringLiteral("证书不是有效的 PEM（缺少 CERTIFICATE 段）：%1").arg(crtPath);
        return result;
    }

    // 若 TLS 后端能解析，进一步识别自签名（issuer == subject）
    const QSslCertificate cert(crtData, QSsl::Pem);
    const QString issuer = cert.issuerDisplayName();
    const QString subject = cert.subjectDisplayName();
    if (!cert.isNull() && !issuer.isEmpty() && issuer == subject) {
        result.selfSigned = true;
    }
    return result;
}
} // namespace

MainWindow::MainWindow(const QString& initialProject, QWidget* parent)
    : QMainWindow(parent)
    , m_manager(new FnpackManager(this))
    , m_initialProject(initialProject)
{
    setWindowTitle(QStringLiteral("FpkPacker — 飞牛 fnpack 图形化打包外壳"));
    setAcceptDrops(true);

    // 初始尺寸按屏幕可用区域收缩：150% 缩放的 1080p 笔记本上，固定 1140×950 会超出屏幕底部
    QRect avail(0, 0, 1920, 1080);
    if (QScreen* screen = QApplication::primaryScreen()) {
        avail = screen->availableGeometry();
    }
    const int initW = qBound(900, qMin(1140, avail.width() - 40), avail.width());
    const int initH = qBound(560, qMin(950, avail.height() - 60), avail.height());
    resize(initW, initH);
    // 最小尺寸也不超过屏幕，避免小屏/高缩放下窗口必然超出可视区
    setMinimumSize(qMin(1020, avail.width() - 20), qMin(700, avail.height() - 40));

    buildUi();

    connect(m_manager, &FnpackManager::logLine, this, &MainWindow::appendLog);
    connect(m_manager, &FnpackManager::versionChanged, this, [this](const QString&) {
        runPrecheck();
    });
    connect(m_manager, &FnpackManager::probeFinished, this, [this](bool ok, const QString& message) {
        appendLog(message);
        if (!ok) {
            applyTone(m_versionLabel, QStringLiteral("versionBadgeWarn"));
        }
        runPrecheck();
    });
    connect(m_manager, &FnpackManager::busyChanged, this, &MainWindow::setBusy);
    connect(m_manager, &FnpackManager::buildFinished, this,
            [this](bool success, const QString& productPath, const QString& message) {
                setBusy(false);
                releaseProjectLock();
                const QString commandLine = m_manager->lastCommandLine();
                const double elapsedSec = m_buildTimer.isValid() ? m_buildTimer.elapsed() / 1000.0 : 0.0;
                if (success) {
                    m_productPath = productPath;
                    m_lastBuild = LastBuildState::Success;
                    m_productIntegrityWarning.clear();
                    // 写旁路校验标记：下次打开工程可判断产物是否完整（强杀可能留下半个包）
                    QString markerError;
                    if (writeProductMarker(productPath, &markerError)) {
                        appendLog(QStringLiteral("已写入产物校验标记：%1")
                                      .arg(QFileInfo(productMarkerPath(productPath)).fileName()));
                    } else {
                        appendLog(QStringLiteral("警告：无法写入产物校验标记（%1），"
                                                 "下次打开会提示产物可能不完整")
                                      .arg(markerError));
                    }
                    // 调试模式却没带 --nosign 说明走了"兼容旧版"的不带参数 build：产物未签名
                    m_lastUnsignedFallback = m_debugMode->isChecked()
                        && !commandLine.contains(QStringLiteral("--nosign"));
                    const QFileInfo info(productPath);
                    QString note;
                    if (info.size() > 0 && info.size() < 10 * 1024) {
                        // 不再用模态弹窗：连续/脚本化打包会被反复打断。改为产物区灰字 + 日志
                        note = QStringLiteral("\n提示：FPK 体积较小属正常（只打包配置与脚本，不含 Docker 镜像）");
                        appendLog(QStringLiteral("提示：产物体积较小（%1），FPK 只包含配置与脚本，属正常现象")
                                      .arg(humanSize(info.size())));
                    }
                    const QString unsignedTag =
                        m_lastUnsignedFallback
                            ? QStringLiteral("\n【未签名·兼容旧版内核生成，仅供本地调试，不可上架】")
                            : QString();
                    m_productLabel->setText(QStringLiteral("产物：%1（%2，耗时 %3 s）\n本次命令：%4%5%6")
                                                .arg(productPath)
                                                .arg(humanSize(info.size()))
                                                .arg(elapsedSec, 0, 'f', 1)
                                                .arg(commandLine, unsignedTag, note));
                    m_productLabel->setStyleSheet(
                        m_lastUnsignedFallback ? QStringLiteral("color:#b45309;")
                                               : QStringLiteral("color:#2e7d32;"));
                    m_openDirBtn->setEnabled(true);
                    const QString producedName = QFileInfo(productPath).fileName();
                    if (m_existingProductSizes.contains(producedName)) {
                        appendLog(QStringLiteral("已覆盖同名产物 %1（原 %2）")
                                      .arg(producedName,
                                           humanSize(m_existingProductSizes.value(producedName))));
                    }
                    runPrecheck(); // 清掉上一次“产物疑似不完整”的预检提示
                } else if (message == QStringLiteral("用户已取消")) {
                    m_productPath.clear();
                    m_lastBuild = LastBuildState::Cancelled;
                    m_lastUnsignedFallback = false;
                    appendLog(QStringLiteral("打包已运行 %1 秒后取消，临时产物已清理")
                                  .arg(elapsedSec, 0, 'f', 1));
                    m_productLabel->setText(QStringLiteral("产物：无（打包已取消，运行 %1 s）\n本次命令：%2")
                                                .arg(elapsedSec, 0, 'f', 1)
                                                .arg(commandLine));
                    m_productLabel->setStyleSheet(QStringLiteral("color:#b45309;"));
                    m_openDirBtn->setEnabled(false);
                } else {
                    m_productPath.clear();
                    m_lastBuild = LastBuildState::Failure;
                    m_lastUnsignedFallback = false;
                    m_productLabel->setText(QStringLiteral("产物：无\n本次命令：%1\n%2")
                                                .arg(commandLine, message));
                    m_productLabel->setStyleSheet(QStringLiteral("color:#d32f2f;"));
                    m_openDirBtn->setEnabled(false);
                    // 状态栏只放一句摘要：优先取 fnpack 原始报错行，去掉重复的"打包失败："前缀
                    QString reason = message.section(QLatin1Char('\n'), 1, 1);
                    if (reason.startsWith(QStringLiteral("fnpack 原因："))) {
                        reason = reason.mid(QStringLiteral("fnpack 原因：").size());
                    }
                    if (reason.isEmpty()) {
                        reason = message.section(QLatin1Char('\n'), 0, 0);
                        if (reason.startsWith(QStringLiteral("打包失败："))) {
                            reason = reason.mid(QStringLiteral("打包失败：").size());
                        }
                    }
                    constexpr int kMaxReason = 60;
                    if (reason.size() > kMaxReason) {
                        reason = reason.left(kMaxReason) + QStringLiteral("…");
                    }
                    m_failureReason = reason;
                }
                updateUiState();
            });
    connect(m_manager, &FnpackManager::downloadProgress, this,
            [this](qint64 received, qint64 total) {
                if (total > 0) {
                    m_downloadProgress->setRange(0, 100);
                    m_downloadProgress->setValue(int(received * 100 / total));
                } else {
                    m_downloadProgress->setRange(0, 0);
                }
            });
    connect(m_manager, &FnpackManager::downloadFinished, this,
            [this](bool ok, const QString& savedPath, const QString& message) {
                m_downloadBtn->setEnabled(true);
                m_downloadBtn->setText(QStringLiteral("自动下载"));
                m_downloadProgress->setRange(0, 100);
                m_downloadProgress->setValue(ok ? 100 : 0);
                appendLog(message);
                if (ok) {
                    m_fnpackPath->setText(savedPath);
                    saveSettings();
                }
                runPrecheck();
            });
    connect(m_manager, &FnpackManager::certImportFinished, this,
            [this](bool ok, const QString& message) {
                m_importingCert = false;
                m_importCertBtn->setEnabled(true);
                m_importCertBtn->setText(QStringLiteral("导入证书"));
                if (ok) {
                    m_hasImportedCert = true;
                    m_useImportedCert->setChecked(true);
                    saveSettings();
                }
                refreshCertStatus();
                runPrecheck();
                appendLog(message);
            });

    connect(m_manifest, &ManifestEditor::edited, this, [this]() { runPrecheck(); });
    connect(m_manifest, &ManifestEditor::saved, this, [this](const QString& path) {
        appendLog(QStringLiteral("manifest 已保存：%1").arg(path));
    });
    connect(m_icons, &IconProcessor::logMessage, this, &MainWindow::appendLog);
    connect(m_icons, &IconProcessor::iconsChanged, this, [this]() { runPrecheck(); });

    loadSettings();
    appendLog(QStringLiteral("FpkPacker 已启动。本工具只是官方 fnpack.exe 的图形化外壳，"
                           "所有打包与签名动作均由 fnpack.exe 完成。"));
    updateUiState();
}

MainWindow::~MainWindow()
{
    releaseProjectLock();
}

void MainWindow::buildUi()
{
    auto* central = new QWidget(this);
    central->setObjectName(QStringLiteral("centralRoot"));
    auto* root = new QVBoxLayout(central);
    root->setContentsMargins(14, 12, 14, 12);
    root->setSpacing(10);

    // ---------- 品牌头部 ----------
    auto* header = new QWidget(central);
    header->setObjectName(QStringLiteral("header"));
    header->setFixedHeight(74);
    auto* headerLayout = new QHBoxLayout(header);
    headerLayout->setContentsMargins(18, 10, 18, 10);
    headerLayout->setSpacing(13);

    auto* headerIcon = new QLabel(header);
    headerIcon->setPixmap(QIcon(QStringLiteral(":/icons/package.svg")).pixmap(32, 32));
    headerIcon->setStyleSheet(QStringLiteral("background:transparent;"));
    headerLayout->addWidget(headerIcon);

    auto* titleCol = new QVBoxLayout;
    titleCol->setSpacing(2);
    auto* appTitle = new QLabel(QStringLiteral("FpkPacker"), header);
    appTitle->setObjectName(QStringLiteral("appTitle"));
    auto* appSubtitle = new QLabel(
        QStringLiteral("飞牛 fnpack 图形化打包外壳 · 纯本地运行，打包与签名全部交给官方 fnpack.exe"), header);
    appSubtitle->setObjectName(QStringLiteral("appSubtitle"));
    titleCol->addWidget(appTitle);
    titleCol->addWidget(appSubtitle);
    headerLayout->addLayout(titleCol, 1);

    auto* headerBadge = new QLabel(QStringLiteral("外壳 v1.1.0"), header);
    headerBadge->setObjectName(QStringLiteral("headerBadge"));
    headerLayout->addWidget(headerBadge, 0, Qt::AlignVCenter);
    root->addWidget(header);

    // ---------- 签名模式（顶部） ----------
    auto* modeBox = new QGroupBox(QStringLiteral("签名模式"), central);
    auto* modeLayout = new QVBoxLayout(modeBox);
    modeLayout->setSpacing(8);

    auto* modeRow = new QHBoxLayout;
    m_debugMode = new QRadioButton(QStringLiteral("调试模式（build --nosign）"), modeBox);
    m_signMode = new QRadioButton(QStringLiteral("签名模式（可上架）"), modeBox);
    m_debugMode->setObjectName(QStringLiteral("debugModeRadio"));
    m_signMode->setObjectName(QStringLiteral("signModeRadio"));
    m_debugMode->setChecked(true);
    modeRow->addWidget(m_debugMode);
    modeRow->addWidget(m_signMode);
    modeRow->addStretch(1);
    modeLayout->addLayout(modeRow);

    m_debugBanner = new QLabel(QStringLiteral("⚠ 调试包，不可上架"), modeBox);
    m_debugBanner->setObjectName(QStringLiteral("debugBanner"));
    modeLayout->addWidget(m_debugBanner);

    m_legacyFallback = new QCheckBox(
        QStringLiteral("兼容旧版：不支持 --nosign 时改用 build（不签名）"), modeBox);
    m_legacyFallback->setObjectName(QStringLiteral("legacyFallback"));
    m_legacyFallback->setToolTip(
        QStringLiteral("仅在官方 fnpack 不支持 --nosign 时生效；勾选后改用不带参数的 build，该版本不进行签名。"));
    modeLayout->addWidget(m_legacyFallback);

    m_signPanel = new QWidget(modeBox);
    auto* signLayout = new QVBoxLayout(m_signPanel);
    signLayout->setContentsMargins(0, 0, 0, 0);
    signLayout->setSpacing(7);

    auto* certModeRow = new QHBoxLayout;
    certModeRow->setSpacing(14);
    m_useImportedCert = new QRadioButton(QStringLiteral("使用已导入证书（推荐）"), m_signPanel);
    m_useCertFiles = new QRadioButton(QStringLiteral("显式指定 --key / --cert"), m_signPanel);
    m_useImportedCert->setObjectName(QStringLiteral("useImportedCertRadio"));
    m_useCertFiles->setObjectName(QStringLiteral("useCertFilesRadio"));
    m_useImportedCert->setChecked(true);
    certModeRow->addWidget(m_useImportedCert);
    certModeRow->addWidget(m_useCertFiles);
    certModeRow->addStretch(1);
    signLayout->addLayout(certModeRow);

    auto* certActionRow = new QHBoxLayout;
    m_importCertBtn = new QPushButton(QStringLiteral("导入证书"), m_signPanel);
    m_importCertBtn->setIcon(QIcon(QStringLiteral(":/icons/shield.svg")));
    m_certStatus = new QLabel(m_signPanel);
    certActionRow->addWidget(m_importCertBtn);
    certActionRow->addWidget(m_certStatus, 1);
    signLayout->addLayout(certActionRow);

    // 显式 --key/--cert 输入区单独成组：与“使用已导入证书”互斥启用，
    // 避免两组控件同时高亮、看不出到底哪组生效
    m_filesPanel = new QWidget(m_signPanel);
    auto* filesLayout = new QVBoxLayout(m_filesPanel);
    filesLayout->setContentsMargins(0, 0, 0, 0);
    filesLayout->setSpacing(7);

    auto* keyRow = new QHBoxLayout;
    keyRow->addWidget(new QLabel(QStringLiteral("私钥 .key："), m_filesPanel));
    m_keyFile = new QLineEdit(m_filesPanel);
    m_keyFile->setObjectName(QStringLiteral("keyFileEdit"));
    syncPathToolTip(m_keyFile);
    keyRow->addWidget(m_keyFile, 1);
    auto* keyBtn = new QPushButton(QStringLiteral("浏览…"), m_filesPanel);
    keyBtn->setIcon(QIcon(QStringLiteral(":/icons/folder.svg")));
    keyRow->addWidget(keyBtn);
    filesLayout->addLayout(keyRow);

    auto* crtRow = new QHBoxLayout;
    crtRow->addWidget(new QLabel(QStringLiteral("证书 .crt："), m_filesPanel));
    m_certFile = new QLineEdit(m_filesPanel);
    m_certFile->setObjectName(QStringLiteral("certFileEdit"));
    syncPathToolTip(m_certFile);
    crtRow->addWidget(m_certFile, 1);
    auto* crtBtn = new QPushButton(QStringLiteral("浏览…"), m_filesPanel);
    crtBtn->setIcon(QIcon(QStringLiteral(":/icons/folder.svg")));
    crtRow->addWidget(crtBtn);
    filesLayout->addLayout(crtRow);

    signLayout->addWidget(m_filesPanel);

    modeLayout->addWidget(m_signPanel);
    modeBox->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Minimum);

    // ---------- fnpack 程序 ----------
    auto* fnpackBox = new QGroupBox(QStringLiteral("fnpack 程序"), central);
    auto* fnpackLayout = new QVBoxLayout(fnpackBox);

    auto* pathRow = new QHBoxLayout;
    pathRow->addWidget(new QLabel(QStringLiteral("fnpack.exe："), fnpackBox));
    m_fnpackPath = new QLineEdit(fnpackBox);
    m_fnpackPath->setPlaceholderText(QStringLiteral("未找到时可直接填写路径，或使用下方自动下载"));
    syncPathToolTip(m_fnpackPath);
    pathRow->addWidget(m_fnpackPath, 1);
    auto* fnpackBrowse = new QPushButton(QStringLiteral("浏览…"), fnpackBox);
    fnpackBrowse->setIcon(QIcon(QStringLiteral(":/icons/folder.svg")));
    pathRow->addWidget(fnpackBrowse);
    auto* probeBtn = new QPushButton(QStringLiteral("重新探测"), fnpackBox);
    probeBtn->setIcon(QIcon(QStringLiteral(":/icons/refresh.svg")));
    pathRow->addWidget(probeBtn);
    m_versionLabel = new QLabel(QStringLiteral("版本：未探测"), fnpackBox);
    m_versionLabel->setObjectName(QStringLiteral("versionBadgeWarn"));
    m_versionLabel->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
    m_versionLabel->setAlignment(Qt::AlignCenter);
    pathRow->addWidget(m_versionLabel, 0, Qt::AlignVCenter);
    fnpackLayout->addLayout(pathRow);

    auto* downloadRow = new QHBoxLayout;
    m_docLink = new QLabel(fnpackBox);
    m_docLink->setText(QStringLiteral("官方文档：<a href=\"%1\">%1</a>")
                           .arg(FnpackManager::officialDocUrl()));
    m_docLink->setOpenExternalLinks(true);
    downloadRow->addWidget(m_docLink, 1);
    downloadRow->addWidget(new QLabel(QStringLiteral("下载版本："), fnpackBox));
    m_downloadVersion = new QComboBox(fnpackBox);
    m_downloadVersion->setToolTip(QStringLiteral("仅决定“自动下载”获取哪个版本；当前已探测版本见上方徽标"));
    m_downloadVersion->addItems(FnpackManager::supportedDownloadVersions());
    // 默认选最新已知版本，避免冷启动自动探测到旧版后“自动下载”实际是平级/降级
    m_downloadVersion->setCurrentText(FnpackManager::supportedDownloadVersions().last());
    downloadRow->addWidget(m_downloadVersion);
    m_downloadBtn = new QPushButton(QStringLiteral("自动下载"), fnpackBox);
    m_downloadBtn->setIcon(QIcon(QStringLiteral(":/icons/download.svg")));
    downloadRow->addWidget(m_downloadBtn);
    fnpackLayout->addLayout(downloadRow);

    auto* downloadDirRow = new QHBoxLayout;
    downloadDirRow->addWidget(new QLabel(QStringLiteral("保存到："), fnpackBox));
    m_downloadDir = new QLineEdit(fnpackBox);
    m_downloadDir->setText(QCoreApplication::applicationDirPath());
    downloadDirRow->addWidget(m_downloadDir, 1);
    auto* downloadDirBtn = new QPushButton(QStringLiteral("浏览…"), fnpackBox);
    downloadDirBtn->setIcon(QIcon(QStringLiteral(":/icons/folder.svg")));
    downloadDirRow->addWidget(downloadDirBtn);
    m_downloadProgress = new QProgressBar(fnpackBox);
    m_downloadProgress->setRange(0, 100);
    m_downloadProgress->setValue(0);
    m_downloadProgress->setTextVisible(false);
    m_downloadProgress->setFixedWidth(160);
    downloadDirRow->addWidget(m_downloadProgress);
    fnpackLayout->addLayout(downloadDirRow);
    fnpackLayout->addStretch(1);
    fnpackBox->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Minimum);

    // 上部双列：签名模式 / fnpack 程序，节省纵向空间给预检与日志
    auto* topRow = new QHBoxLayout;
    topRow->setSpacing(10);
    topRow->addWidget(modeBox, 46);
    topRow->addWidget(fnpackBox, 54);
    root->addLayout(topRow);

    // ---------- 项目目录 ----------
    auto* projectBox = new QGroupBox(QStringLiteral("FPK 项目目录（可直接拖拽文件夹到窗口）"), central);
    auto* projectLayout = new QHBoxLayout(projectBox);
    auto* projectBtn = new QPushButton(QStringLiteral("选择项目目录"), projectBox);
    projectBtn->setIcon(QIcon(QStringLiteral(":/icons/folder.svg")));
    projectLayout->addWidget(projectBtn);
    m_projectLabel = new QLabel(QStringLiteral("尚未选择项目目录 —— 也可以直接把文件夹拖进窗口"), projectBox);
    m_projectLabel->setObjectName(QStringLiteral("projectPathEmpty"));
    m_projectLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    projectLayout->addWidget(m_projectLabel, 1);
    projectBox->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Minimum);
    root->addWidget(projectBox);

    // ---------- 选项卡 + 日志 ----------
    auto* splitter = new QSplitter(Qt::Vertical, central);

    m_tabs = new QTabWidget(splitter);

    auto* checkTab = new QWidget(m_tabs);
    auto* checkLayout = new QVBoxLayout(checkTab);
    m_summary = new QLabel(QStringLiteral("尚未预检"), checkTab);
    m_summary->setObjectName(QStringLiteral("summaryIdle"));
    // 汇总句带上第一条阻断原因后可能很长：允许换行，避免右侧被容器裁掉
    m_summary->setWordWrap(true);
    checkLayout->addWidget(m_summary);
    m_report = new QTextBrowser(checkTab);
    m_report->setObjectName(QStringLiteral("precheckReport"));
    m_report->setOpenExternalLinks(false);
    m_report->setPlaceholderText(QStringLiteral("点击“预检”或选择项目目录后显示检查结果"));
    m_report->setMinimumHeight(170);
    checkLayout->addWidget(m_report, 1);

    // 三页各套一层外层滚动区：窗口被压到最小尺寸时整页可滚动，
    // 而不是把内部控件压成 0 高、互相覆盖。
    // 内层页必须给出最小高度，否则 QScrollArea 会把内容压到视口高度、
    // 超出的部分被直接裁到窗口外（这正是上一轮"保存按钮跑到窗口外"的根因）。
    const auto scrollWrap = [this](QWidget* inner) -> QScrollArea* {
        auto* scroll = new QScrollArea(m_tabs);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        scroll->setWidget(inner);
        return scroll;
    };

    checkTab->setMinimumHeight(260);
    m_tabs->addTab(scrollWrap(checkTab), QStringLiteral("结构预检"));

    m_manifest = new ManifestEditor(m_tabs);
    m_manifest->setMinimumHeight(440); // 字段区 + 其他字段 + 保存行，保证底部可达
    m_tabs->addTab(scrollWrap(m_manifest), QStringLiteral("Manifest 编辑"));

    m_icons = new IconProcessor(m_tabs);
    m_icons->setMinimumHeight(300); // 两行输入 + 按钮行 + 预览/结果并排区
    m_tabs->addTab(scrollWrap(m_icons), QStringLiteral("图标工具"));

    auto* logWidget = new QWidget(splitter);
    auto* logLayout = new QVBoxLayout(logWidget);
    logLayout->setContentsMargins(0, 0, 0, 0);
    // 日志标题做成可折叠按钮：窗口很矮时可折叠日志，把高度让给标签页内容区。
    // 折叠后按钮直接显示最后一条日志，既省高度又能看到最新进展。
    m_logToggle = new QPushButton(QStringLiteral("▾ 执行日志"), logWidget);
    m_logToggle->setObjectName(QStringLiteral("logToggle"));
    m_logToggle->setFlat(true);
    m_logToggle->setCursor(Qt::PointingHandCursor);
    m_logToggle->setToolTip(QStringLiteral("点击折叠/展开日志；日志内右键可复制/全选/清空"));
    logLayout->addWidget(m_logToggle, 0, Qt::AlignLeft);
    m_log = new QPlainTextEdit(logWidget);
    m_log->setObjectName(QStringLiteral("logView"));
    m_log->setReadOnly(true);
    m_log->setContextMenuPolicy(Qt::CustomContextMenu);
    m_log->setMaximumBlockCount(5000);
    m_log->setMinimumHeight(80);
    logLayout->addWidget(m_log, 1);
    connect(m_logToggle, &QPushButton::clicked, this, [this, logWidget]() {
        const bool show = m_log->isHidden();
        m_log->setVisible(show);
        if (show) {
            logWidget->setMinimumHeight(0);
            logWidget->setMaximumHeight(QWIDGETSIZE_MAX);
            m_logToggle->setText(QStringLiteral("▾ 执行日志"));
            m_logToggle->setToolTip(QStringLiteral("点击折叠日志；日志内右键可复制/全选/清空"));
            QScrollBar* bar = m_log->verticalScrollBar();
            bar->setValue(bar->maximum());
        } else {
            logWidget->setMinimumHeight(0);
            logWidget->setMaximumHeight(m_logToggle->sizeHint().height() + 4);
            updateCollapsedLogText();
        }
    });

    splitter->addWidget(m_tabs);
    splitter->addWidget(logWidget);
    splitter->setStretchFactor(0, 4);
    splitter->setStretchFactor(1, 1);
    splitter->setSizes({560, 160});
    splitter->setCollapsible(0, false);
    root->addWidget(splitter, 1);

    // ---------- 底部操作与状态条 ----------
    auto* statusBar = new QWidget(central);
    statusBar->setObjectName(QStringLiteral("statusBar"));
    auto* statusLayout = new QVBoxLayout(statusBar);
    statusLayout->setContentsMargins(14, 11, 14, 11);
    statusLayout->setSpacing(7);

    auto* actionRow = new QHBoxLayout;
    actionRow->setSpacing(9);
    m_precheckBtn = new QPushButton(QStringLiteral("预检"), central);
    m_precheckBtn->setObjectName(QStringLiteral("precheckButton"));
    m_buildBtn = new QPushButton(QStringLiteral("打包"), central);
    m_buildBtn->setObjectName(QStringLiteral("buildButton"));
    m_buildBtn->setMinimumWidth(136);
    m_buildBtn->setProperty("role", QStringLiteral("primary"));
    m_buildBtn->setIcon(QIcon(QStringLiteral(":/icons/play.svg")));
    m_precheckBtn->setIcon(QIcon(QStringLiteral(":/icons/checklist.svg")));
    m_cancelBtn = new QPushButton(QStringLiteral("取消"), central);
    m_cancelBtn->setObjectName(QStringLiteral("cancelButton"));
    m_cancelBtn->setProperty("role", QStringLiteral("danger"));
    m_cancelBtn->setIcon(QIcon(QStringLiteral(":/icons/stop.svg")));
    m_cancelBtn->setEnabled(false);
    m_openDirBtn = new QPushButton(QStringLiteral("打开所在文件夹"), central);
    m_openDirBtn->setObjectName(QStringLiteral("openDirButton"));
    m_openDirBtn->setIcon(QIcon(QStringLiteral(":/icons/external.svg")));
    m_openDirBtn->setEnabled(false);
    actionRow->addWidget(m_precheckBtn);
    actionRow->addWidget(m_buildBtn);
    actionRow->addWidget(m_cancelBtn);
    actionRow->addWidget(m_openDirBtn);
    m_statusLabel = new QLabel(central);
    m_statusLabel->setObjectName(QStringLiteral("statusLabel"));
    m_statusLabel->setWordWrap(true);
    actionRow->addWidget(m_statusLabel, 1);
    statusLayout->addLayout(actionRow);

    m_productLabel = new QLabel(QStringLiteral("产物：无"), central);
    m_productLabel->setObjectName(QStringLiteral("productLabel"));
    m_productLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_productLabel->setWordWrap(true);
    statusLayout->addWidget(m_productLabel);
    statusBar->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Minimum);
    root->addWidget(statusBar);

    setCentralWidget(central);

    // ---------- 事件连接 ----------
    connect(m_log, &QWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
        QMenu menu(this);
        QAction* copy = menu.addAction(QStringLiteral("复制"));
        copy->setEnabled(m_log->textCursor().hasSelection());
        connect(copy, &QAction::triggered, m_log, &QPlainTextEdit::copy);
        QAction* selectAll = menu.addAction(QStringLiteral("全选"));
        connect(selectAll, &QAction::triggered, m_log, &QPlainTextEdit::selectAll);
        menu.addSeparator();
        QAction* clear = menu.addAction(QStringLiteral("清空"));
        connect(clear, &QAction::triggered, m_log, &QPlainTextEdit::clear);
        menu.exec(m_log->mapToGlobal(pos));
    });

    connect(projectBtn, &QPushButton::clicked, this, [this]() {
        const QString dir = QFileDialog::getExistingDirectory(
            this, QStringLiteral("选择 FPK 项目目录"),
            m_projectDir.isEmpty() ? QDir::homePath() : m_projectDir);
        if (!dir.isEmpty()) {
            loadProject(dir);
        }
    });

    connect(fnpackBrowse, &QPushButton::clicked, this, [this]() {
        const QString file = QFileDialog::getOpenFileName(
            this, QStringLiteral("选择 fnpack.exe"),
            QFileInfo(m_fnpackPath->text()).absolutePath(),
            QStringLiteral("fnpack (fnpack.exe);;可执行文件 (*.exe);;所有文件 (*.*)"));
        if (!file.isEmpty()) {
            m_fnpackPath->setText(file);
            m_manager->setFnpackPath(file);
            saveSettings();
            runPrecheck();
        }
    });
    connect(m_fnpackPath, &QLineEdit::editingFinished, this, [this]() {
        if (!m_fnpackPath->text().isEmpty()) {
            m_fnpackPath->setCursorPosition(0); // 长路径显示开头，而不是只剩末尾
        }
        const QString path = m_fnpackPath->text().trimmed();
        if (path != m_manager->fnpackPath()) {
            m_manager->setFnpackPath(path);
            saveSettings();
            runPrecheck();
        }
    });
    connect(probeBtn, &QPushButton::clicked, this, [this]() {
        // 先读输入框当前文本：用户刚改完路径就点探测时，editingFinished 尚未触发
        const QString path = m_fnpackPath->text().trimmed();
        if (path.isEmpty()) {
            const QString found = m_manager->autoDetect();
            if (!found.isEmpty()) {
                m_fnpackPath->setText(found);
                m_manager->setFnpackPath(found);
                saveSettings();
                runPrecheck();
                appendLog(QStringLiteral("自动探测到 fnpack：%1").arg(found));
                return;
            }
            m_manager->probeVersion();
            return;
        }
        if (path != m_manager->fnpackPath()) {
            m_manager->setFnpackPath(path); // 内部会重新探测版本与能力
            saveSettings();
            runPrecheck();
            return;
        }
        if (m_manager->isProbing()) {
            return; // 编辑框失焦已触发同一路径的探测，避免重复探测/重复日志
        }
        m_manager->probeVersion();
    });

    connect(downloadDirBtn, &QPushButton::clicked, this, [this]() {
        const QString dir = QFileDialog::getExistingDirectory(
            this, QStringLiteral("选择 fnpack.exe 保存目录"), m_downloadDir->text());
        if (!dir.isEmpty()) {
            m_downloadDir->setText(dir);
            saveSettings();
        }
    });
    connect(m_downloadBtn, &QPushButton::clicked, this, [this]() {
        const QString version = m_downloadVersion->currentText();
        const QString dir = m_downloadDir->text().trimmed();
        if (dir.isEmpty()) {
            appendLog(QStringLiteral("请先选择 fnpack.exe 的保存目录"));
            return;
        }
        const QString target = QDir(dir).filePath(QStringLiteral("fnpack.exe"));
        if (QFileInfo::exists(target)) {
            const auto answer = askYesNo(this, QStringLiteral("覆盖确认"),
                                         QStringLiteral("%1 已存在，是否覆盖为 %2 版本？").arg(target, version));
            if (answer != QMessageBox::Yes) {
                return;
            }
        }
        appendLog(QStringLiteral("准备下载版本：%1（下拉框当前选中项）").arg(version));
        m_downloadBtn->setEnabled(false);
        m_downloadBtn->setText(QStringLiteral("下载中…"));
        m_downloadProgress->setRange(0, 0);
        m_manager->downloadVersion(version, dir);
    });

    const auto updateMode = [this]() {
        const bool debug = m_debugMode->isChecked();
        m_debugBanner->setVisible(debug);
        m_signPanel->setVisible(!debug);
        m_signPanel->setEnabled(!debug);
        m_legacyFallback->setVisible(debug); // 兼容旧版只对调试模式有意义
        refreshCertStatus();
        runPrecheck();
        saveSettings();
    };
    connect(m_debugMode, &QRadioButton::toggled, this, updateMode);
    connect(m_legacyFallback, &QCheckBox::toggled, this, [this]() {
        saveSettings();
        runPrecheck();
    });
    connect(m_manager, &FnpackManager::capabilitiesChanged, this, [this]() { runPrecheck(); });
    connect(m_useImportedCert, &QRadioButton::toggled, this, [this]() {
        m_filesPanel->setEnabled(!m_useImportedCert->isChecked());
        refreshCertStatus();
        runPrecheck();
        saveSettings();
    });

    connect(keyBtn, &QPushButton::clicked, this, [this]() {
        const QString file = QFileDialog::getOpenFileName(
            this, QStringLiteral("选择私钥文件"), m_keyFile->text(),
            QStringLiteral("私钥文件 (*.key *.pem);;所有文件 (*.*)"));
        if (!file.isEmpty()) {
            m_keyFile->setText(file);
            saveSettings();
            runPrecheck();
        }
    });
    connect(crtBtn, &QPushButton::clicked, this, [this]() {
        const QString file = QFileDialog::getOpenFileName(
            this, QStringLiteral("选择证书文件"), m_certFile->text(),
            QStringLiteral("证书文件 (*.crt *.pem *.cer);;所有文件 (*.*)"));
        if (!file.isEmpty()) {
            m_certFile->setText(file);
            saveSettings();
            runPrecheck();
        }
    });
    connect(m_keyFile, &QLineEdit::editingFinished, this, [this]() { saveSettings(); runPrecheck(); });
    connect(m_certFile, &QLineEdit::editingFinished, this, [this]() { saveSettings(); runPrecheck(); });

    connect(m_importCertBtn, &QPushButton::clicked, this, [this]() {
        if (m_manager->fnpackPath().isEmpty()) {
            appendLog(QStringLiteral("请先设置 fnpack.exe 路径"));
            return;
        }
        QString key = m_keyFile->text().trimmed();
        QString crt = m_certFile->text().trimmed();
        if (key.isEmpty()) {
            key = QFileDialog::getOpenFileName(this, QStringLiteral("选择私钥文件（.key）"), QString(),
                                               QStringLiteral("私钥文件 (*.key *.pem);;所有文件 (*.*)"));
            if (key.isEmpty()) {
                return;
            }
            m_keyFile->setText(key);
        }
        if (crt.isEmpty()) {
            crt = QFileDialog::getOpenFileName(this, QStringLiteral("选择证书文件（.crt）"), QString(),
                                               QStringLiteral("证书文件 (*.crt *.pem *.cer);;所有文件 (*.*)"));
            if (crt.isEmpty()) {
                return;
            }
            m_certFile->setText(crt);
        }
        m_importingCert = true;
        m_importCertBtn->setEnabled(false);
        m_importCertBtn->setText(QStringLiteral("导入中…"));
        m_manager->importCertificate(key, crt);
    });

    connect(m_precheckBtn, &QPushButton::clicked, this, [this]() {
        runPrecheck();
        appendLog(QStringLiteral("预检完成：%1 项阻断，%2 项警告").arg(m_errorCount).arg(m_warningCount));
    });

    connect(m_buildBtn, &QPushButton::clicked, this, [this]() {
        runPrecheck(); // 打包前自动执行一次预检
        if (m_errorCount > 0) {
            appendLog(QStringLiteral("预检未通过（%1 项红色阻断），已阻止打包。").arg(m_errorCount));
            m_tabs->setCurrentIndex(0);
            return;
        }
        BuildOptions options;
        options.projectDir = m_projectDir;
        options.noSign = m_debugMode->isChecked();
        options.allowPlainBuildFallback = m_legacyFallback->isChecked();
        if (!options.noSign) {
            const bool useFiles = m_useCertFiles->isChecked() || !m_hasImportedCert;
            if (useFiles) {
                options.keyFile = m_keyFile->text().trimmed();
                options.certFile = m_certFile->text().trimmed();
            }
        }
        m_productPath.clear();
        m_lastBuild = LastBuildState::None;
        m_lastUnsignedFallback = false;
        m_failureReason.clear();
        // 项目级互斥：同一工程同时只允许一个窗口打包，避免两进程写同一个 .fpk
        QString lockHolder;
        if (!tryLockProject(&lockHolder)) {
            appendLog(QStringLiteral("该项目正在被另一个窗口打包，已阻止本次打包：%1")
                          .arg(m_projectDir));
            showInfo(this, QStringLiteral("项目正在打包"),
                     QStringLiteral("该项目正在被另一个窗口打包：\n%1\n\n请等待对方完成后重试。%2")
                         .arg(elideMiddlePath(m_projectDir), lockHolder));
            return;
        }
        m_productLabel->setText(QStringLiteral("产物：打包中…"));
        m_productLabel->setStyleSheet(QStringLiteral("color:#555;"));
        m_openDirBtn->setEnabled(false);
        // 记录已有产物，成功后可提示“已覆盖同名产物”
        m_existingProductSizes.clear();
        if (!m_projectDir.isEmpty()) {
            const QFileInfoList existingFpk =
                QDir(m_projectDir).entryInfoList({QStringLiteral("*.fpk")}, QDir::Files);
            for (const QFileInfo& fpkInfo : existingFpk) {
                m_existingProductSizes.insert(fpkInfo.fileName(), fpkInfo.size());
            }
        }
        m_buildTimer.start();
        m_manager->startBuild(options);
    });

    connect(m_cancelBtn, &QPushButton::clicked, this, [this]() {
        m_manager->cancelBuild();
    });

    connect(m_openDirBtn, &QPushButton::clicked, this, [this]() {
        if (m_productPath.isEmpty()) {
            return;
        }
        const QString dir = QFileInfo(m_productPath).absolutePath();
        QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
    });

    m_debugBanner->setVisible(true);
    m_signPanel->setVisible(false);
    m_signPanel->setEnabled(false);
    m_legacyFallback->setVisible(true);
    refreshCertStatus();
}

void MainWindow::refreshCertStatus()
{
    if (m_hasImportedCert) {
        m_certStatus->setText(QStringLiteral("已导入证书，打包将自动使用本地证书"));
        applyTone(m_certStatus, QStringLiteral("certStatusOk"));
    } else {
        m_certStatus->setText(QStringLiteral("尚未导入证书"));
        applyTone(m_certStatus, QStringLiteral("certStatusWarn"));
    }
}

void MainWindow::appendLog(const QString& text)
{
    const QString trimmed = text.endsWith(QLatin1Char('\n')) ? text.chopped(1) : text;
    if (trimmed.isEmpty()) {
        return;
    }
    // 防御海量输出：单次追加超过 500 行时只保留尾部 200 行并注明省略数量，
    // 避免界面线程被超大文本块拖死（真实 fnpack 每次只输出几行，不会触发）
    QString body = trimmed;
    constexpr int kMaxLinesPerAppend = 500;
    constexpr int kKeepTailLines = 200;
    const QStringList lines = body.split(QLatin1Char('\n'));
    if (lines.size() > kMaxLinesPerAppend) {
        const int omitted = lines.size() - kKeepTailLines;
        body = QStringLiteral("…已省略 %1 行…\n%2")
                   .arg(omitted)
                   .arg(lines.mid(omitted).join(QLatin1Char('\n')));
    }
    // 仅当追加前已停在底部时才自动跟随；用户正在翻旧日志时不打断
    QScrollBar* bar = m_log->verticalScrollBar();
    const bool atBottom = bar->value() >= bar->maximum() - 2;
    m_log->appendPlainText(QStringLiteral("[%1] %2")
                               .arg(QTime::currentTime().toString(QStringLiteral("HH:mm:ss")), body));
    if (atBottom) {
        bar->setValue(bar->maximum());
    }
    if (m_log->isHidden()) {
        updateCollapsedLogText(); // 折叠时按钮上同步显示最后一条日志
    }
}

void MainWindow::updateCollapsedLogText()
{
    if (!m_logToggle) {
        return;
    }
    QString last = m_log->document()->lastBlock().text();
    if (last.isEmpty()) {
        last = QStringLiteral("执行日志");
    }
    constexpr int kMaxChars = 56;
    if (last.size() > kMaxChars) {
        last = last.left(kMaxChars) + QStringLiteral("…");
    }
    m_logToggle->setText(QStringLiteral("▸ %1").arg(last));
    m_logToggle->setToolTip(QStringLiteral("日志已折叠，点击展开；按钮上是最后一条日志"));
}

bool MainWindow::tryLockProject(QString* holder)
{
    releaseProjectLock();
    if (m_projectDir.isEmpty()) {
        return true;
    }
    // 锁文件放临时目录（用项目路径哈希命名），避免锁文件混进工程被 fnpack 打进包里
    const QString digest = QString::fromLatin1(
        QCryptographicHash::hash(m_projectDir.toUtf8(), QCryptographicHash::Sha1).toHex().left(16));
    const QString lockPath =
        QDir(QStandardPaths::writableLocation(QStandardPaths::TempLocation))
            .filePath(QStringLiteral("fpkpacker-project-%1.lock").arg(digest));
    auto* lock = new QLockFile(lockPath);
    if (!lock->tryLock(0)) {
        qint64 pid = 0;
        QString host;
        QString app;
        lock->getLockInfo(&pid, &host, &app);
        if (holder) {
            *holder = pid > 0 ? QStringLiteral("\n占用进程 PID：%1").arg(pid) : QString();
        }
        delete lock;
        return false;
    }
    m_projectLock = lock;
    return true;
}

void MainWindow::releaseProjectLock()
{
    if (!m_projectLock) {
        return;
    }
    m_projectLock->unlock();
    delete m_projectLock;
    m_projectLock = nullptr;
}

void MainWindow::openProject(const QString& dir)
{
    loadProject(dir);
}

void MainWindow::loadProject(const QString& dir)
{
    const QFileInfo info(dir);
    if (!info.exists() || !info.isDir()) {
        appendLog(QStringLiteral("不是有效目录：%1").arg(dir));
        return;
    }
    m_projectDir = QDir::cleanPath(info.absoluteFilePath());
    m_projectLabel->setText(m_projectDir);
    applyTone(m_projectLabel, QStringLiteral("projectPath"));
    m_icons->setProjectDir(m_projectDir);

    QString error;
    const QString manifestPath = QDir(m_projectDir).filePath(QStringLiteral("manifest"));
    if (!m_manifest->load(manifestPath, &error)) {
        appendLog(QStringLiteral("manifest 加载失败：%1").arg(error));
    } else {
        appendLog(QStringLiteral("已加载项目：%1").arg(m_projectDir));
    }
    m_lastBuild = LastBuildState::None; // 换了项目，上一次的“打包成功/失败”不再适用
    m_failureReason.clear();
    refreshExistingProduct();

    saveSettings();
    runPrecheck();
}

void MainWindow::refreshExistingProduct()
{
    m_productPath.clear();
    m_productIntegrityWarning.clear();
    m_openDirBtn->setEnabled(false);
    m_productLabel->setStyleSheet(QStringLiteral("color:#555;"));
    if (m_projectDir.isEmpty()) {
        m_productLabel->setText(QStringLiteral("产物：无"));
        return;
    }
    const QFileInfoList products =
        QDir(m_projectDir).entryInfoList({QStringLiteral("*.fpk")}, QDir::Files, QDir::Time);
    if (products.isEmpty()) {
        m_productLabel->setText(QStringLiteral("产物：无"));
        return;
    }
    const QFileInfo newest = products.first(); // 最近修改的那个
    m_productPath = newest.absoluteFilePath();
    m_openDirBtn->setEnabled(true);

    // 逐个校验全部 .fpk：缺标记时先看是否旧产物/结构完整（可放过），
    // 只有安装后生成、结构也读不出 manifest 的才判“疑似不完整”
    QStringList broken;
    QStringList oldUntracked;     // 早于安装基线的旧产物
    QStringList newUntracked;     // 结构完整但未记录校验的新产物
    QStringList unknownTooLarge;  // 超过体积门槛，未做完整性校验的产物
    QStringList unknownTimeout;   // 解压量/超时超限，未完成完整性校验的产物
    ProductMarkerState newestState = ProductMarkerState::Valid;
    FpkContainerState newestContainer = FpkContainerState::Broken;
    QString newestDetail;
    bool newestOldProduct = false;
    for (const QFileInfo& product : products) {
        QString detail;
        const ProductMarkerState state = checkProductMarker(product.absoluteFilePath(), &detail);
        const bool oldProduct = product.lastModified() < m_integrityBaseline;
        FpkContainerState container = FpkContainerState::Broken;
        if (state == ProductMarkerState::Missing && !oldProduct) {
            container = probeFpkContainer(product.absoluteFilePath());
        }
        if (state == ProductMarkerState::Valid) {
            // 校验通过
        } else if (state == ProductMarkerState::Missing && oldProduct) {
            oldUntracked << product.fileName();
        } else if (state == ProductMarkerState::Missing && container == FpkContainerState::Complete) {
            newUntracked << product.fileName();
        } else if (state == ProductMarkerState::Missing && container == FpkContainerState::Unknown) {
            // 区分原因：体积门槛挡下的与解压超限的分别说明并分别计数，用户才知道不是包坏了
            if (product.size() > probeMaxFileSize()) {
                detail = QStringLiteral("文件超过 %1，未做完整性校验").arg(humanSize(probeMaxFileSize()));
                unknownTooLarge << product.fileName();
            } else {
                detail = QStringLiteral("检查超时或解压量过大，未完成完整性校验");
                unknownTimeout << product.fileName();
            }
        } else if (state == ProductMarkerState::Missing) {
            // 坏容器：有产物但 gzip 都解不出来（非 gzip / 已损坏 / 流被截断）
            detail = QStringLiteral("无法解析包内容：非 gzip 或已损坏");
            broken << QStringLiteral("%1（%2）").arg(product.fileName(), detail);
        } else {
            // Mismatch：篡改过，checkProductMarker 自带精确 detail
            broken << QStringLiteral("%1（%2）").arg(product.fileName(), detail);
        }
        if (product.absoluteFilePath() == m_productPath) {
            newestState = state;
            newestContainer = container;
            newestDetail = detail;
            newestOldProduct = oldProduct;
        }
    }

    const bool newestComplete = newestState == ProductMarkerState::Missing
        && newestContainer == FpkContainerState::Complete;
    const bool newestUnknown = newestState == ProductMarkerState::Missing
        && newestContainer == FpkContainerState::Unknown;
    if (newestState == ProductMarkerState::Valid) {
        m_productLabel->setText(QStringLiteral("产物：%1（%2，校验通过）")
                                    .arg(newest.fileName(), humanSize(newest.size())));
        m_productLabel->setStyleSheet(QStringLiteral("color:#2e7d32;"));
    } else if (newestState == ProductMarkerState::Missing && newestOldProduct) {
        m_productLabel->setText(
            QStringLiteral("产物：%1（%2）\n【旧版本生成，未记录校验信息，不影响使用；重新打包即可获得校验】")
                .arg(newest.fileName(), humanSize(newest.size())));
        m_productLabel->setStyleSheet(QStringLiteral("color:#b45309;"));
    } else if (newestComplete) {
        m_productLabel->setText(
            QStringLiteral("产物：%1（%2）\n【产物结构完整，但未记录校验信息，不影响使用；重新打包即可获得校验】")
                .arg(newest.fileName(), humanSize(newest.size())));
        m_productLabel->setStyleSheet(QStringLiteral("color:#b45309;"));
    } else if (newestUnknown) {
        // 超限只代表"没检查完"，绝不能写成"结构完整"；原因由探测分支给出
        m_productLabel->setText(QStringLiteral("产物：%1（%2）\n【%3（不影响使用）】")
                                    .arg(newest.fileName(), humanSize(newest.size()), newestDetail));
        m_productLabel->setStyleSheet(QStringLiteral("color:#b45309;"));
    } else {
        m_productLabel->setText(QStringLiteral("产物：%1（%2）\n【疑似不完整：%3，建议重新打包】")
                                    .arg(newest.fileName(), humanSize(newest.size()), newestDetail));
        m_productLabel->setStyleSheet(QStringLiteral("color:#d32f2f;"));
    }

    QStringList parts;
    if (!broken.isEmpty()) {
        parts << QStringLiteral("%1 个产物疑似不完整：%2；建议重新打包")
                     .arg(broken.size())
                     .arg(broken.join(QStringLiteral("、")));
    }
    if (!oldUntracked.isEmpty()) {
        parts << QStringLiteral("%1 个旧版本产物（早于本软件安装基线）未记录校验信息；不影响使用，重新打包即可获得校验")
                     .arg(oldUntracked.size());
    }
    if (!newUntracked.isEmpty()) {
        parts << QStringLiteral("%1 个产物结构完整但未记录校验信息（换机 / 清理过 LocalAppData）；不影响使用，重新打包即可获得校验")
                     .arg(newUntracked.size());
    }
    if (!unknownTooLarge.isEmpty()) {
        parts << QStringLiteral("%1 个产物文件超过 %2，未做完整性校验（不影响使用）")
                     .arg(unknownTooLarge.size())
                     .arg(humanSize(probeMaxFileSize()));
    }
    if (!unknownTimeout.isEmpty()) {
        parts << QStringLiteral("%1 个产物检查超时或解压量过大，未完成完整性校验（不影响使用）")
                     .arg(unknownTimeout.size());
    }
    m_productIntegrityWarning = parts.join(QStringLiteral("；"));
    if (!m_productIntegrityWarning.isEmpty()) {
        appendLog(m_productIntegrityWarning);
    }
}

CheckList MainWindow::checkStructure() const
{
    CheckList list;
    if (m_projectDir.isEmpty()) {
        list << errItem(QStringLiteral("尚未选择 FPK 项目目录"));
        return list;
    }
    // 项目目录本身被移动/删除/无权访问时，先给出顶层原因，避免用户逐个去补文件
    const QFileInfo dirInfo(m_projectDir);
    if (!dirInfo.exists() || !dirInfo.isDir()) {
        list << errItem(QStringLiteral("项目目录不存在或不可访问：%1").arg(m_projectDir));
        return list;
    }
    const QDir root(m_projectDir);

    const QStringList requiredFiles = {
        QStringLiteral("manifest"),
        QStringLiteral("config/privilege"),
        QStringLiteral("config/resource"),
        QStringLiteral("ICON.PNG"),
        QStringLiteral("ICON_256.PNG")
    };
    for (const QString& rel : requiredFiles) {
        const QFileInfo info(root.filePath(rel));
        if (info.exists() && info.isFile()) {
            list << okItem(QStringLiteral("存在：%1").arg(rel));
        } else {
            list << errItem(QStringLiteral("缺失：%1（文件）").arg(rel));
        }
    }

    // 图标只"存在"不够：尺寸/格式不对会导致桌面显示模糊，这里读取实际像素校验
    const struct { const char* rel; int size; } iconChecks[] = {
        {"ICON.PNG", 64},
        {"ICON_256.PNG", 256},
    };
    for (const auto& iconCheck : iconChecks) {
        const QString rel = QString::fromLatin1(iconCheck.rel);
        const QString path = root.filePath(rel);
        if (!QFileInfo::exists(path)) {
            continue; // 缺失已在上面的存在性检查里报过
        }
        QImageReader reader(path);
        const QByteArray format = reader.format().toLower();
        const QSize size = reader.size();
        if (format != "png") {
            list << warnItem(QStringLiteral("%1 不是 PNG（实际格式：%2），桌面显示可能异常")
                                 .arg(rel, format.isEmpty() ? QStringLiteral("未知")
                                                            : QString::fromLatin1(format)));
        } else if (size != QSize(iconCheck.size, iconCheck.size)) {
            list << warnItem(QStringLiteral("%1 尺寸应为 %2x%2，实际 %3x%4，桌面显示可能模糊")
                                 .arg(rel)
                                 .arg(iconCheck.size)
                                 .arg(size.width())
                                 .arg(size.height()));
        } else {
            list << okItem(QStringLiteral("%1 尺寸与格式正确（%2x%2 PNG）")
                               .arg(rel)
                               .arg(iconCheck.size));
        }
    }

    const QStringList requiredDirs = {
        QStringLiteral("app"), QStringLiteral("cmd"), QStringLiteral("wizard")
    };
    for (const QString& rel : requiredDirs) {
        const QFileInfo info(root.filePath(rel));
        if (info.exists() && info.isDir()) {
            list << okItem(QStringLiteral("存在：%1/").arg(rel));
        } else {
            list << errItem(QStringLiteral("缺失：%1/（目录）").arg(rel));
        }
    }

    // cmd/ 生命周期脚本：main 与 install_init 缺失阻断，其余 7 个仅警告
    const QStringList blockingScripts = {QStringLiteral("main"), QStringLiteral("install_init")};
    const QStringList optionalScripts = {
        QStringLiteral("install_callback"), QStringLiteral("upgrade_init"),
        QStringLiteral("upgrade_callback"), QStringLiteral("uninstall_init"),
        QStringLiteral("uninstall_callback"), QStringLiteral("config_init"),
        QStringLiteral("config_callback")
    };
    for (const QString& name : blockingScripts) {
        const QString rel = QStringLiteral("cmd/%1").arg(name);
        if (QFileInfo::exists(root.filePath(rel))) {
            list << okItem(QStringLiteral("存在：%1").arg(rel));
        } else {
            list << errItem(QStringLiteral("缺失：%1（fnpack 会直接报 Required file %1 is missing，阻断打包）")
                                .arg(rel));
        }
    }
    for (const QString& name : optionalScripts) {
        const QString rel = QStringLiteral("cmd/%1").arg(name);
        if (QFileInfo::exists(root.filePath(rel))) {
            list << okItem(QStringLiteral("存在：%1").arg(rel));
        } else {
            list << warnItem(QStringLiteral(
                                 "缺失：%1（按规则不阻断；实测 1.3.4 打包会逐个强制校验 cmd 脚本，建议补齐）")
                                 .arg(rel));
        }
    }

    const QString uiDir = m_manifest->value(QStringLiteral("desktop_uidir"));
    if (!uiDir.isEmpty()) {
        const QString rel = QStringLiteral("app/%1").arg(uiDir);
        const QFileInfo info(root.filePath(rel));
        if (info.exists() && info.isDir()) {
            list << okItem(QStringLiteral("存在：%1/（desktop_uidir）").arg(rel));
        } else {
            list << errItem(QStringLiteral("缺失：%1/（manifest 已声明 desktop_uidir）").arg(rel));
        }
        list << IconProcessor::checkEntryIcons(m_projectDir, uiDir);
    }
    return list;
}

CheckList MainWindow::checkConfigJson() const
{
    CheckList list;
    if (m_projectDir.isEmpty()) {
        return list;
    }
    const QStringList names = {QStringLiteral("config/privilege"), QStringLiteral("config/resource")};
    for (const QString& rel : names) {
        const QString path = QDir(m_projectDir).filePath(rel);
        if (!QFileInfo::exists(path)) {
            continue; // 结构校验已报告缺失
        }
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            list << errItem(QStringLiteral("%1 无法读取：%2").arg(rel, file.errorString()));
            continue;
        }
        const QByteArray data = file.readAll();
        file.close();

        QJsonParseError parseError{};
        const QJsonDocument doc = QJsonDocument::fromJson(data, &parseError);
        if (parseError.error != QJsonParseError::NoError || doc.isNull()) {
            list << errItem(QStringLiteral("%1 不是合法 JSON：%2（偏移 %3）")
                                .arg(rel, parseError.errorString())
                                .arg(parseError.offset));
        } else {
            list << okItem(QStringLiteral("%1 JSON 合法").arg(rel));
        }
    }
    return list;
}

CheckList MainWindow::checkFnpackState() const
{
    CheckList list;
    const QString path = m_manager->fnpackPath();
    if (path.isEmpty() || !QFileInfo::exists(path)) {
        list << errItem(QStringLiteral("未找到 fnpack.exe：请设置路径或点击“自动下载”"));
        return list;
    }
    list << okItem(QStringLiteral("fnpack 路径：%1").arg(path));

    const QString version = m_manager->version();
    if (version.isEmpty()) {
        if (m_manager->probeFailed()) {
            // 探测已明确失败（超时/无法解析）：路径多半不是 fnpack，点打包会拿它跑 build，
            // 直接阻断，避免界面长时间卡在"正在打包"
            list << errItem(QStringLiteral(
                "fnpack 未就绪：版本探测失败（路径可能不是 fnpack 程序）。"
                "请确认路径后点击“重新探测”"));
        } else {
            // 首次探测尚未完成：只是暂时不确定，给黄色警告而不是阻断
            list << warnItem(QStringLiteral("正在探测 fnpack 版本…若长时间未变，请点击“重新探测”"));
        }
    } else if (m_manager->isVersionBlocked()) {
        list << errItem(FnpackManager::blockedVersionMessage());
    } else {
        list << okItem(QStringLiteral("fnpack 版本：%1").arg(version));
        if (m_manager->mayLackSignSupport() && m_signMode->isChecked()) {
            list << warnItem(QStringLiteral("当前版本可能不支持签名"));
        }
    }

    // 实测：1.2.3 的 build 只有 -d/--directory，没有 --nosign / --key / --cert，也没有 cert 子命令
    if (m_manager->capabilitiesKnown()) {
        if (m_debugMode->isChecked() && !m_manager->supportsNoSign()) {
            if (m_legacyFallback->isChecked()) {
                list << warnItem(QStringLiteral("当前 fnpack 不支持 --nosign，将按兼容选项改用不带参数的 build"));
            } else {
                // 这种组合点下去 fnpack 一定报 unknown flag，不能一边说"预检通过"一边允许打包
                list << errItem(QStringLiteral(
                                    "当前 fnpack 不支持 --nosign，直接打包必失败（unknown flag）："
                                    "请勾选“兼容旧版”，或改用 1.3.4"));
            }
        }
        if (m_signMode->isChecked() && !m_manager->supportsKeyCert()) {
            // 与“不支持 --nosign”同级：1.2.3 没有 --key/--cert，点下去必然 unknown flag，
            // 不能一边给黄色警告一边放行打包，必须红色阻断
            list << errItem(QStringLiteral(
                "当前 fnpack 不支持 --key / --cert，直接打包必失败（unknown flag）："
                "签名请改用 1.3.4"));
        }
        if (m_signMode->isChecked() && m_useImportedCert->isChecked()
            && !m_manager->supportsCertCommand()) {
            list << warnItem(QStringLiteral("当前 fnpack 没有 cert 子命令，无法导入证书，请改用 1.3.4"));
        }
    }

    if (m_signMode->isChecked()) {
        const QString key = m_keyFile->text().trimmed();
        const QString crt = m_certFile->text().trimmed();
        const bool keyGiven = !key.isEmpty();
        const bool crtGiven = !crt.isEmpty();
        const bool keyOk = keyGiven && QFileInfo::exists(key);
        const bool crtOk = crtGiven && QFileInfo::exists(crt);
        const bool filesReady = keyOk && crtOk;
        // 选了"使用已导入证书"但实际没有导入成功的证书：直接阻断，否则点打包必然失败
        if (m_useImportedCert->isChecked() && !m_hasImportedCert && !filesReady) {
            list << errItem(QStringLiteral(
                "已选择“使用已导入证书”，但尚未成功导入证书：请先点击“导入证书”，"
                "或改选“指定私钥/证书文件”"));
        } else if (m_hasImportedCert && m_useImportedCert->isChecked()) {
            list << okItem(QStringLiteral("将使用已导入的本地证书签名"));
        } else if (!keyGiven && !crtGiven) {
            list << errItem(QStringLiteral("签名模式需要私钥和证书文件"));
        } else if (!filesReady) {
            // 只报具体缺哪个文件，不再叠一条“签名模式需要私钥和证书文件”的通用句，
            // 否则同一根因会出现 3 条红、汇总条却只显示最泛的那条
            if (keyGiven && !keyOk) {
                list << errItem(QStringLiteral("私钥文件不存在：%1").arg(key));
            }
            if (crtGiven && !crtOk) {
                list << errItem(QStringLiteral("证书文件不存在：%1").arg(crt));
            }
            if (!keyGiven || !crtGiven) {
                list << errItem(QStringLiteral("签名模式需要私钥和证书文件"));
            }
        } else {
            const CertFileCheck check = checkCertFiles(key, crt);
            if (!check.ok) {
                list << errItem(QStringLiteral("%1；签名打包会失败").arg(check.error));
            } else if (check.selfSigned) {
                list << warnItem(QStringLiteral(
                    "证书疑似自签名/非 fnOS 签发，fnpack 很可能报 Invalid certificate；"
                    "正式签名请使用飞牛官方签发的开发者证书"));
            } else {
                list << okItem(QStringLiteral("将使用显式 --key / --cert 文件签名"));
            }
        }
    }
    return list;
}

void MainWindow::renderReport(const CheckList& list)
{
    QString html = QStringLiteral("<div style='font-family:Microsoft YaHei;font-size:13px;'>");
    for (const CheckItem& item : list) {
        // 徽章底色 + 深色正文，保证长清单的可读性；徽章文字仍保留 [阻断]/[警告]/[通过]
        const QString bg = item.level == CheckLevel::Error
            ? QStringLiteral("#fdecec")
            : (item.level == CheckLevel::Warning ? QStringLiteral("#fdf3e0")
                                                 : QStringLiteral("#eaf7ef"));
        html += QStringLiteral(
                    "<p style='margin:5px 0;'>"
                    "<span style='background-color:%1;color:%2;font-weight:700;'>&nbsp;%3&nbsp;</span>"
                    "&nbsp;<span style='color:#3b4557;'>%4</span></p>")
                    .arg(bg, levelColor(item.level), levelPrefix(item.level).trimmed(),
                         item.text.toHtmlEscaped());
    }
    html += QStringLiteral("</div>");
    m_report->setHtml(html);
}

void MainWindow::runPrecheck()
{
    if (m_projectDir.isEmpty()) {
        m_errorCount = 0;
        m_warningCount = 0;
        m_summary->setText(QStringLiteral("尚未选择项目目录"));
        applyTone(m_summary, QStringLiteral("summaryIdle"));
        m_report->clear();
        updateUiState();
        return;
    }

    // manifest 在磁盘上被外部改过（且界面没有未保存修改）时先重新载入，
    // 保证预检依据的是磁盘真实内容，而不是打开时的内存快照
    if (m_manifest && m_manifest->isLoaded() && m_manifest->externalModified()
        && !m_manifest->isDirty()) {
        QString reloadError;
        if (m_manifest->reload(&reloadError)) {
            appendLog(QStringLiteral("检测到 manifest 被外部修改，已自动重新载入"));
        } else {
            appendLog(QStringLiteral("manifest 外部修改后重新载入失败：%1").arg(reloadError));
        }
    }

    CheckList all;
    all << checkStructure();
    all << checkConfigJson();
    all << m_manifest->validate();
    all << checkFnpackState();
    if (!m_productIntegrityWarning.isEmpty()) {
        all << warnItem(m_productIntegrityWarning);
    }

    // 红色阻断置顶：问题多时用户能第一时间看到必须处理的那几条
    std::stable_sort(all.begin(), all.end(), [](const CheckItem& a, const CheckItem& b) {
        return static_cast<int>(a.level) > static_cast<int>(b.level);
    });

    m_errorCount = countLevel(all, CheckLevel::Error);
    m_warningCount = countLevel(all, CheckLevel::Warning);
    renderReport(all);

    if (m_errorCount > 0) {
        // banner 直接带一条原因摘要，而不是只给数量
        QString firstError;
        for (const CheckItem& item : all) {
            if (item.level == CheckLevel::Error) {
                firstError = item.text;
                break;
            }
        }
        m_summary->setText(QStringLiteral("预检未通过：%1 项红色阻断，%2 项黄色警告（打包已禁用）　—　%3")
                               .arg(m_errorCount)
                               .arg(m_warningCount)
                               .arg(firstError));
        applyTone(m_summary, QStringLiteral("summaryError"));
    } else if (m_warningCount > 0) {
        m_summary->setText(QStringLiteral("预检通过：%1 项黄色警告（不阻断打包）").arg(m_warningCount));
        applyTone(m_summary, QStringLiteral("summaryWarn"));
    } else {
        m_summary->setText(QStringLiteral("预检全部通过"));
        applyTone(m_summary, QStringLiteral("summaryOk"));
    }
    updateUiState();
}

void MainWindow::updateUiState()
{
    const QString version = m_manager->version();
    m_versionLabel->setText(version.isEmpty() ? QStringLiteral("版本：未探测")
                                              : QStringLiteral("版本 %1").arg(version));
    applyTone(m_versionLabel, version.isEmpty()
                                  ? QStringLiteral("versionBadgeWarn")
                                  : (m_manager->isVersionBlocked() ? QStringLiteral("versionBadgeError")
                                                                   : QStringLiteral("versionBadgeOk")));

    // 标明“当前已装”，避免把“下载版本”误当成当前版本
    m_downloadVersion->setToolTip(
        QStringLiteral("当前已装：%1；此处仅决定“自动下载”获取哪个版本")
            .arg(version.isEmpty() ? QStringLiteral("未探测") : version));

    const bool debug = m_debugMode->isChecked();
    m_debugBanner->setVisible(debug);
    // 调试模式下签名控件不适用：直接隐藏，避免灰字堆叠造成视觉噪音
    m_signPanel->setVisible(!debug);
    m_signPanel->setEnabled(!debug && !m_busy);
    // 只有选了“显式指定 --key/--cert”才启用文件输入区，避免两组控件的歧义
    m_filesPanel->setEnabled(!debug && !m_busy && m_useCertFiles->isChecked());
    m_legacyFallback->setVisible(debug);

    QString reason;
    if (m_busy) {
        reason = QStringLiteral("正在打包，输入已锁定");
    } else if (m_projectDir.isEmpty()) {
        reason = QStringLiteral("请先选择或拖入 FPK 项目目录");
    } else if (m_manager->fnpackPath().isEmpty()
               || !QFileInfo::exists(m_manager->fnpackPath())) {
        reason = QStringLiteral("未找到 fnpack.exe，请设置路径或使用自动下载");
    } else if (m_manager->isVersionBlocked()) {
        reason = FnpackManager::blockedVersionMessage();
    } else if (!debug && !m_hasImportedCert
               && (m_keyFile->text().trimmed().isEmpty() || m_certFile->text().trimmed().isEmpty())) {
        reason = QStringLiteral("签名模式需要私钥和证书文件");
    } else if (m_errorCount > 0) {
        reason = QStringLiteral("预检存在 %1 项红色阻断，请先修复").arg(m_errorCount);
    }

    const bool canBuild = reason.isEmpty() && !m_busy;
    m_buildBtn->setEnabled(canBuild);
    m_buildBtn->setText(m_busy ? QStringLiteral("正在打包…") : QStringLiteral("打包"));
    m_cancelBtn->setEnabled(m_busy);
    m_precheckBtn->setEnabled(!m_busy);
    m_openDirBtn->setEnabled(!m_busy && !m_productPath.isEmpty());

    if (m_busy) {
        m_statusLabel->setStyleSheet(QStringLiteral("color:#1565c0;"));
        m_statusLabel->setText(reason);
    } else if (canBuild) {
        if (m_lastBuild == LastBuildState::Success) {
            if (m_lastUnsignedFallback) {
                m_statusLabel->setStyleSheet(QStringLiteral("color:#b45309;"));
                m_statusLabel->setText(
                    QStringLiteral("打包成功（未签名·兼容旧版，不可上架），可再次打包"));
            } else {
                m_statusLabel->setStyleSheet(QStringLiteral("color:#2e7d32;"));
                m_statusLabel->setText(QStringLiteral("打包成功，可再次打包"));
            }
        } else if (m_lastBuild == LastBuildState::Failure) {
            m_statusLabel->setStyleSheet(QStringLiteral("color:#d32f2f;"));
            m_statusLabel->setText(m_failureReason.isEmpty()
                                       ? QStringLiteral("上次打包失败，详见产物行与日志")
                                       : QStringLiteral("打包失败：%1（详见日志）").arg(m_failureReason));
        } else if (m_lastBuild == LastBuildState::Cancelled) {
            m_statusLabel->setStyleSheet(QStringLiteral("color:#b45309;"));
            m_statusLabel->setText(QStringLiteral("打包已取消，可再次打包"));
        } else {
            // 兼容回退生效时不能再说"本次用 --nosign"，那与实际执行的命令不符
            const bool plainFallback = debug && m_manager->capabilitiesKnown()
                && !m_manager->supportsNoSign() && m_legacyFallback->isChecked();
            m_statusLabel->setStyleSheet(QStringLiteral("color:#2e7d32;"));
            m_statusLabel->setText(
                debug ? (plainFallback
                             ? QStringLiteral("可以打包（调试模式：兼容旧版，build 不签名）")
                             : QStringLiteral("可以打包（调试模式：--nosign，产物不可上架）"))
                      : QStringLiteral("可以打包（签名模式）"));
        }
    } else {
        m_statusLabel->setStyleSheet(QStringLiteral("color:#d32f2f;"));
        m_statusLabel->setText(reason);
    }
}

void MainWindow::setBusy(bool busy)
{
    m_busy = busy;
    const auto boxes = findChildren<QGroupBox*>();
    for (QGroupBox* box : boxes) {
        box->setEnabled(!busy);
    }
    m_tabs->setEnabled(!busy);
    if (busy) {
        appendLog(QStringLiteral("打包开始，界面输入已锁定"));
    }
    updateUiState();
}

void MainWindow::loadSettings()
{
    // 守卫：恢复过程中 setChecked 等会触发 toggled → saveSettings()，
    // 若此时其它字段还没读出来，就会把默认值（空路径 / dist 目录）写回设置，覆盖用户原值
    m_loadingSettings = true;
    QSettings settings;
    // 产物完整性基线：首次运行时间。早于它的 .fpk 视为旧版本产物，缺标记只给温和提示
    const QString baselineText = settings.value(QStringLiteral("integrity/baseline")).toString();
    m_integrityBaseline = QDateTime::fromString(baselineText, Qt::ISODate);
    if (!m_integrityBaseline.isValid()) {
        m_integrityBaseline = QDateTime::currentDateTime();
        settings.setValue(QStringLiteral("integrity/baseline"),
                          m_integrityBaseline.toString(Qt::ISODate));
    }
    pruneOldMarkerDirs(); // 删除工程后留下的标记目录不能永久累积
    m_hasImportedCert = settings.value(QStringLiteral("cert/imported"), false).toBool();
    m_keyFile->setText(settings.value(QStringLiteral("cert/key")).toString());
    m_certFile->setText(settings.value(QStringLiteral("cert/crt")).toString());

    const bool sign = settings.value(QStringLiteral("mode/sign"), false).toBool();
    (sign ? m_signMode : m_debugMode)->setChecked(true);
    m_legacyFallback->setChecked(settings.value(QStringLiteral("mode/legacyFallback"), false).toBool());
    const bool useFiles = settings.value(QStringLiteral("cert/useFiles"), false).toBool();
    (useFiles ? m_useCertFiles : m_useImportedCert)->setChecked(true);

    m_downloadDir->setText(settings
                               .value(QStringLiteral("download/dir"),
                                      QCoreApplication::applicationDirPath())
                               .toString());
    const QString version = settings
                                .value(QStringLiteral("download/version"),
                                       FnpackManager::supportedDownloadVersions().last())
                                .toString();
    if (FnpackManager::supportedDownloadVersions().contains(version)) {
        m_downloadVersion->setCurrentText(version);
    }

    QString path = settings.value(QStringLiteral("fnpack/path")).toString();
    if (path.isEmpty() || !QFileInfo::exists(path)) {
        const QString found = m_manager->autoDetect();
        if (!found.isEmpty()) {
            path = found;
            appendLog(QStringLiteral("自动探测到 fnpack：%1").arg(found));
        }
    }
    m_fnpackPath->setText(path);
    m_manager->setFnpackPath(path);

    // 有命令行参数时跳过"恢复上次项目"，避免启动时先跑一遍旧项目的预检与报错
    if (m_initialProject.isEmpty()) {
        const QString projectDir = settings.value(QStringLiteral("project/dir")).toString();
        if (!projectDir.isEmpty() && QFileInfo(projectDir).isDir()) {
            loadProject(projectDir);
        }
    }
    refreshCertStatus();
    m_loadingSettings = false;
}

void MainWindow::saveSettings()
{
    if (m_loadingSettings) {
        return; // 恢复设置期间的中间态不落盘，避免覆盖用户已保存的路径
    }
    QSettings settings;
    settings.setValue(QStringLiteral("fnpack/path"), m_fnpackPath->text().trimmed());
    settings.setValue(QStringLiteral("project/dir"), m_projectDir);
    settings.setValue(QStringLiteral("mode/sign"), m_signMode->isChecked());
    settings.setValue(QStringLiteral("mode/legacyFallback"), m_legacyFallback->isChecked());
    settings.setValue(QStringLiteral("cert/useFiles"), m_useCertFiles->isChecked());
    settings.setValue(QStringLiteral("cert/imported"), m_hasImportedCert);
    settings.setValue(QStringLiteral("cert/key"), m_keyFile->text().trimmed());
    settings.setValue(QStringLiteral("cert/crt"), m_certFile->text().trimmed());
    settings.setValue(QStringLiteral("download/dir"), m_downloadDir->text().trimmed());
    settings.setValue(QStringLiteral("download/version"), m_downloadVersion->currentText());
    // 立即落盘：进程被强杀/崩溃/断电时也不丢设置（QSettings 默认可能延后写回）
    settings.sync();
}

void MainWindow::dragEnterEvent(QDragEnterEvent* event)
{
    if (!event->mimeData()->hasUrls()) {
        return;
    }
    for (const QUrl& url : event->mimeData()->urls()) {
        if (url.isLocalFile()) {
            // 打包中或拖入普通文件也接受拖入，由 dropEvent 给出明确提示，而不是静默无反应
            event->acceptProposedAction();
            return;
        }
    }
}

void MainWindow::dropEvent(QDropEvent* event)
{
    if (m_busy) {
        appendLog(QStringLiteral("打包进行中，暂不能切换项目（请等待完成或取消打包后再拖入）"));
        return; // 打包参数已固定，中途不允许换项目
    }
    bool sawLocalFile = false;
    for (const QUrl& url : event->mimeData()->urls()) {
        if (!url.isLocalFile()) {
            continue;
        }
        sawLocalFile = true;
        const QString path = url.toLocalFile();
        if (QFileInfo(path).isDir()) {
            loadProject(path);
            event->acceptProposedAction();
            return;
        }
    }
    if (sawLocalFile) {
        appendLog(QStringLiteral("只能拖入 FPK 项目目录（当前拖入的是文件）：请拖入整个项目文件夹"));
    }
}

void MainWindow::closeEvent(QCloseEvent* event)
{
    if (m_busy) {
        const auto answer = askYesNo(this, QStringLiteral("打包进行中"),
                                     QStringLiteral("打包尚未结束，退出将终止 fnpack 进程。确定退出？"));
        if (answer != QMessageBox::Yes) {
            event->ignore();
            return;
        }
        m_manager->cancelBuild();
    }
    releaseProjectLock();
    saveSettings();
    event->accept();
}
