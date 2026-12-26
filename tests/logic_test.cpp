// 逻辑自检：在 offscreen 平台上验证外壳的关键判定，不做任何真实 FPK 处理。
// 运行：FpkPackerTests.exe -platform offscreen

#include <QApplication>
#include <QCheckBox>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QSettings>
#include <QStandardPaths>
#include <QStringDecoder>
#include <QTemporaryDir>
#include <QTextBrowser>
#include <QTimer>
#include <QPlainTextEdit>

#include <QtZlib/zlib.h>

#include <cstdio>

#include "FnpackManager.h"
#include "IconProcessor.h"
#include "MainWindow.h"
#include "ManifestEditor.h"

static int g_failed = 0;
static int g_passed = 0;

static void check(bool condition, const QString& name)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (condition) {
        ++g_passed;
        std::printf("[PASS] %s\n", name.toUtf8().constData());
    } else {
        ++g_failed;
        std::printf("[FAIL] %s\n", name.toUtf8().constData());
    }
}

template <typename Sender, typename Signal>
static bool waitSignal(Sender* sender, Signal signal, int timeoutMs = 20000)
{
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(sender, signal, &loop, &QEventLoop::quit);
    QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    timer.start(timeoutMs);
    loop.exec();
    return timer.isActive();
}

static void writeFile(const QString& path, const QByteArray& data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    file.open(QIODevice::WriteOnly | QIODevice::Truncate);
    file.write(data);
    file.close();
}

// 生成与 fnpack 一致的 gzip 容器（1F 8B 头 + deflate + CRC32 + ISIZE trailer）。
// 必须确保 trailer 完整写入，否则 inflate 不会回报 Z_STREAM_END 而是 Z_DATA_ERROR，
// 新版 fpkHasManifest 会把它判成坏包。
static QByteArray gzipCompress(const QByteArray& data)
{
    z_stream stream{};
    if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8,
                     Z_DEFAULT_STRATEGY)
        != Z_OK) {
        return QByteArray();
    }
    QByteArray out;
    const uLong upperBound = deflateBound(&stream, static_cast<uLong>(data.size()));
    // deflateBound 是纯 deflate 流上界；gzip 头 10B + trailer 8B 另加
    out.resize(static_cast<int>(upperBound) + 256 + 18);
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.constData()));
    stream.avail_in = static_cast<uInt>(data.size());
    stream.next_out = reinterpret_cast<Bytef*>(out.data());
    stream.avail_out = static_cast<uInt>(out.size());

    int rc = Z_OK;
    while (true) {
        rc = deflate(&stream, Z_FINISH);
        if (rc == Z_STREAM_END) break;
        if (rc < 0) { deflateEnd(&stream); return QByteArray(); }
        // rc == Z_OK：可能还要继续写（avail_out 不够 or trailer 未结束）
        if (stream.avail_out == 0) {
            const int used = static_cast<int>(out.size()) - static_cast<int>(stream.avail_out);
            out.resize(out.size() + 256 * 1024);
            stream.next_out = reinterpret_cast<Bytef*>(out.data() + used);
            stream.avail_out = static_cast<uInt>(out.size() - used);
        }
    }
    const int totalProduced =
        static_cast<int>(out.size()) - static_cast<int>(stream.avail_out);
    deflateEnd(&stream);
    out.resize(totalProduced);
    return out;
}
static QString makeFixture(const QString& root, bool complete)
{
    QDir().mkpath(root);
    writeFile(root + "/manifest",
              "# comment line\n"
              "appname=demoapp\n"
              "version=1.0.0\n"
              "display_name=演示应用\n"
              "desc=用于自检的示例\n"
              "source=thirdparty\n"
              "platform=x86\n"
              "desktop_uidir=ui\n"
              "desktop_applaunchname=\n"
              "service_port=\n"
              "checkport=\n"
              "custom_field=keepme\n"
              "another_unknown=42\n");
    writeFile(root + "/config/privilege", "{\"privilege\":{}}");
    writeFile(root + "/config/resource", "{\"resource\":{}}");
    QImage icon(64, 64, QImage::Format_ARGB32);
    icon.fill(Qt::blue);
    icon.save(root + "/ICON.PNG", "PNG");
    QImage icon256(256, 256, QImage::Format_ARGB32);
    icon256.fill(Qt::blue);
    icon256.save(root + "/ICON_256.PNG", "PNG");
    QDir().mkpath(root + "/app/ui");
    QDir().mkpath(root + "/wizard");
    QDir().mkpath(root + "/cmd");
    writeFile(root + "/cmd/main", "#!/bin/sh\n");
    if (complete) {
        writeFile(root + "/cmd/install_init", "#!/bin/sh\n");
    }
    return root;
}

int main(int argc, char* argv[])
{
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("FpkPackerTests"));
    QApplication::setOrganizationName(QStringLiteral("hbxdss-tests"));

    // 与正式程序一致地加载视觉主题，保证截图反映真实外观
    QFile qss(QStringLiteral(":/style/style.qss"));
    if (qss.open(QIODevice::ReadOnly | QIODevice::Text)) {
        app.setStyleSheet(QString::fromUtf8(qss.readAll()));
        qss.close();
    }

    QTemporaryDir temp;
    const QString root = temp.path();
    const QString stubPath = QCoreApplication::applicationDirPath() + "/fnpack.exe";
    check(QFileInfo::exists(stubPath), QStringLiteral("测试替身 fnpack.exe 存在"));

    // ---------- 1. manifest 纯文本解析 / 未知字段保留 ----------
    const QString project = makeFixture(root + "/proj", true);
    ManifestEditor editor;
    QString error;
    check(editor.load(project + "/manifest", &error), QStringLiteral("manifest 加载成功"));
    check(editor.value("appname") == "demoapp", QStringLiteral("manifest 读取 appname"));
    check(editor.unknownKeys().contains("custom_field")
              && editor.unknownKeys().contains("another_unknown"),
          QStringLiteral("manifest 识别未知字段"));
    check(editor.value("custom_field") == "keepme", QStringLiteral("manifest 读取未知字段原值"));

    const CheckList manifestChecks = editor.validate();
    check(countLevel(manifestChecks, CheckLevel::Error) == 0,
          QStringLiteral("manifest 必填齐全时无红色阻断"));
    check(countLevel(manifestChecks, CheckLevel::Warning) >= 2,
          QStringLiteral("manifest 语义警告（launchname 空 / checkport 未设 false）"));

    // 修改字段后保存，未知字段与注释必须保留
    bool savedSignal = false;
    QObject::connect(&editor, &ManifestEditor::saved,
                     [&savedSignal](const QString&) { savedSignal = true; });
    editor.findChild<QLineEdit*>()->setText("changed");
    check(editor.save(&error), QStringLiteral("manifest 保存成功"));
    check(savedSignal, QStringLiteral("manifest 保存后发出 saved 信号（供日志追溯）"));
    QFile saved(project + "/manifest");
    saved.open(QIODevice::ReadOnly);
    const QString savedText = QString::fromUtf8(saved.readAll());
    saved.close();
    check(savedText.contains("custom_field=keepme")
              && savedText.contains("another_unknown=42")
              && savedText.contains("# comment line"),
          QStringLiteral("manifest 保存保留未知字段与注释"));
    check(savedText.contains("appname=changed"), QStringLiteral("manifest 保存写回编辑值"));
    check(!QJsonDocument::fromJson(savedText.toUtf8()).isObject(),
          QStringLiteral("manifest 不是 JSON（按纯文本处理）"));

    // 外部修改检测：磁盘文件被外部改动后，保存必须拒绝，避免静默覆盖
    {
        QFile external(project + "/manifest");
        external.open(QIODevice::Append | QIODevice::Text);
        external.write("\ndesc=external-edit\n");
        external.close();
        check(editor.externalModified(), QStringLiteral("检测到 manifest 外部修改"));
        check(!editor.save(&error), QStringLiteral("外部修改后拒绝静默保存"));
        check(error.contains(QStringLiteral("外部修改")),
              QStringLiteral("拒绝原因说明是外部修改"));
        check(editor.reload(&error), QStringLiteral("重新载入外部修改成功"));
        check(!editor.externalModified(), QStringLiteral("重新载入后不再判定外部修改"));
        check(editor.save(&error), QStringLiteral("重新载入后可正常保存"));
    }

    // GBK manifest：加载按 GB18030 解码、预检阻断、保存转为合法 UTF-8 并先备份
    {
        const QString gbkPath = root + "/gbk_manifest";
        // 固定 GBK 字节：显示名“演示应用”、描述“中文描述”
        QByteArray gbk("appname=demo\nversion=1.0\ndisplay_name=");
        gbk += QByteArray::fromHex("D1DDCABED3A6D3C3");
        gbk += "\ndesc=";
        gbk += QByteArray::fromHex("D6D0CEC4C3E8CAF6");
        gbk += "\nsource=thirdparty\n";
        {
            QFile gbkFile(gbkPath);
            gbkFile.open(QIODevice::WriteOnly);
            gbkFile.write(gbk);
        }
        ManifestEditor gbkEditor;
        check(gbkEditor.load(gbkPath, &error), QStringLiteral("GBK manifest 加载成功"));
        check(gbkEditor.sourceWasLegacy(), QStringLiteral("识别 manifest 非 UTF-8"));
        check(gbkEditor.value("display_name") == QStringLiteral("演示应用"),
              QStringLiteral("GBK 中文正确解码"));
        check(!gbkEditor.value("desc").contains(QChar(0xFFFD)),
              QStringLiteral("GBK 解码无 U+FFFD 替换字符"));
        check(countLevel(gbkEditor.validate(), CheckLevel::Error) >= 1,
              QStringLiteral("非 UTF-8 manifest 预检阻断"));
        check(gbkEditor.save(&error), QStringLiteral("GBK manifest 保存（转 UTF-8）成功"));
        QFile gbkBack(gbkPath);
        gbkBack.open(QIODevice::ReadOnly);
        const QByteArray nowBytes = gbkBack.readAll();
        gbkBack.close();
        QStringDecoder u8Decoder(QStringDecoder::Utf8);
        const QString nowText = u8Decoder.decode(nowBytes);
        check(!u8Decoder.hasError() && nowText.contains(QStringLiteral("演示应用")),
              QStringLiteral("保存后为合法 UTF-8 且中文保留"));
        check(!QDir(root).entryList({QStringLiteral("gbk_manifest.bak.*")}, QDir::Files).isEmpty(),
              QStringLiteral("转码保存前已备份原文件"));
    }

    // 必填缺失 → 红色阻断
    ManifestEditor broken;
    writeFile(root + "/broken_manifest", "appname=\nversion=\n");
    broken.load(root + "/broken_manifest", &error);
    check(countLevel(broken.validate(), CheckLevel::Error) >= 4,
          QStringLiteral("manifest 必填为空时红色阻断"));

    // ---------- 2. 图标处理 ----------
    QImage source(300, 200, QImage::Format_ARGB32);
    source.fill(Qt::red);
    const QString srcImage = root + "/source.png";
    source.save(srcImage, "PNG");

    IconProcessor icons;
    icons.setProjectDir(project);
    auto* srcEdit = icons.findChildren<QLineEdit*>().at(0);
    auto* outEdit = icons.findChildren<QLineEdit*>().at(1);
    srcEdit->setText(srcImage);
    outEdit->setText(root + "/icons");
    auto buttons = icons.findChildren<QPushButton*>();
    QPushButton* generateBtn = nullptr;
    for (QPushButton* button : buttons) {
        if (button->text().contains("生成")) {
            generateBtn = button;
        }
    }
    check(generateBtn != nullptr, QStringLiteral("图标面板存在生成按钮"));
    generateBtn->click();

    const QString icon64 = root + "/icons/ICON.PNG";
    const QString icon256 = root + "/icons/ICON_256.PNG";
    check(QImageReader(icon64).size() == QSize(64, 64), QStringLiteral("生成 ICON.PNG 为 64x64"));
    check(QImageReader(icon256).size() == QSize(256, 256), QStringLiteral("生成 ICON_256.PNG 为 256x256"));
    check(QImageReader(icon64).format() == "png" && QImageReader(icon256).format() == "png",
          QStringLiteral("生成图标格式为 PNG"));
    check(QFileInfo(icon64).size() <= 1024 * 1024 && QFileInfo(icon256).size() <= 1024 * 1024,
          QStringLiteral("生成图标体积 ≤ 1024KB"));

    const CheckList entryMissing = IconProcessor::checkEntryIcons(project, "ui");
    check(countLevel(entryMissing, CheckLevel::Warning) == 1,
          QStringLiteral("入口图标缺失时黄色警告"));
    QDir().mkpath(project + "/app/ui/images");
    writeFile(project + "/app/ui/images/icon_64.png", QByteArray("x"));
    writeFile(project + "/app/ui/images/icon_256.png", QByteArray("x"));
    check(countLevel(IconProcessor::checkEntryIcons(project, "ui"), CheckLevel::Warning) == 0,
          QStringLiteral("入口图标齐全时无警告"));

    // 旧式无时间戳 .bak 与带时间戳备份混在一起时，超出保留数的一并清理
    {
        const QString bakDir = root + "/bakdir";
        QDir().mkpath(bakDir);
        writeFile(bakDir + "/ICON.PNG.bak", QByteArray("legacy"));
        for (int i = 1; i <= 3; ++i) {
            writeFile(bakDir + QStringLiteral("/ICON.PNG.bak.2026010%1_000000").arg(i),
                      QByteArray("v"));
        }
        const QStringList removed =
            IconProcessor::pruneBackups(bakDir, QStringLiteral("ICON.PNG"), 3);
        check(removed == QStringList{QStringLiteral("ICON.PNG.bak")},
              QStringLiteral("旧式无时间戳 .bak 纳入清理并回报"));
        check(QDir(bakDir).entryList({QStringLiteral("ICON.PNG.bak.*")}, QDir::Files).size() == 3,
              QStringLiteral("清理后保留最近 3 个备份"));
        check(!QFileInfo::exists(bakDir + "/ICON.PNG.bak"),
              QStringLiteral("旧式 .bak 已删除"));
    }

    // 一次清理多个备份时全部回报，日志可合并成一行
    {
        const QString bakDir = root + "/bakdir_multi";
        QDir().mkpath(bakDir);
        writeFile(bakDir + "/ICON_256.PNG.bak", QByteArray("legacy"));
        for (int i = 1; i <= 4; ++i) {
            writeFile(bakDir + QStringLiteral("/ICON_256.PNG.bak.2026010%1_000000").arg(i),
                      QByteArray("v"));
        }
        const QStringList removed =
            IconProcessor::pruneBackups(bakDir, QStringLiteral("ICON_256.PNG"), 3);
        check(removed.size() == 2
                  && removed.contains(QStringLiteral("ICON_256.PNG.bak")),
              QStringLiteral("一次清理多个备份时全部回报（供日志合并成一行）"));
    }

    // 生成时刷新预览：源文件同名替换后预览不能停留在旧图
    {
        const QString previewSrc = root + "/preview_source.png";
        QImage green(64, 64, QImage::Format_ARGB32);
        green.fill(Qt::green);
        green.save(previewSrc, "PNG");
        IconProcessor previewIcons;
        previewIcons.setProjectDir(project);
        auto* previewSrcEdit = previewIcons.findChildren<QLineEdit*>().at(0);
        auto* previewOutEdit = previewIcons.findChildren<QLineEdit*>().at(1);
        previewSrcEdit->setText(previewSrc);
        previewOutEdit->setText(root + "/icons_preview");
        QImage red(64, 64, QImage::Format_ARGB32);
        red.fill(Qt::red);
        red.save(previewSrc, "PNG"); // 同名替换，textChanged 不会触发
        QPushButton* previewGen = nullptr;
        for (QPushButton* button : previewIcons.findChildren<QPushButton*>()) {
            if (button->text().contains(QStringLiteral("生成"))) {
                previewGen = button;
            }
        }
        check(previewGen != nullptr, QStringLiteral("预览刷新场景存在生成按钮"));
        if (previewGen) {
            previewGen->click();
            auto* preview = previewIcons.findChild<QLabel*>(QStringLiteral("iconPreview"));
            check(preview != nullptr && !preview->pixmap().isNull(),
                  QStringLiteral("生成后预览有图像"));
            check(preview != nullptr
                      && preview->pixmap().toImage().pixelColor(60, 60).red() > 200,
                  QStringLiteral("同名替换源图后预览刷新为新图"));
        }
    }

    // 32 px 源图：仍能生成，但结果区必须黄字提醒放大失真
    {
        QImage tiny(32, 32, QImage::Format_ARGB32);
        tiny.fill(Qt::green);
        const QString tinyPath = root + "/tiny_source.png";
        tiny.save(tinyPath, "PNG");
        IconProcessor tinyIcons;
        tinyIcons.setProjectDir(project);
        auto* tinySrc = tinyIcons.findChildren<QLineEdit*>().at(0);
        auto* tinyOut = tinyIcons.findChildren<QLineEdit*>().at(1);
        tinySrc->setText(tinyPath);
        tinyOut->setText(root + "/icons_tiny");
        QPushButton* tinyGen = nullptr;
        for (QPushButton* button : tinyIcons.findChildren<QPushButton*>()) {
            if (button->text().contains("生成")) {
                tinyGen = button;
            }
        }
        check(tinyGen != nullptr, QStringLiteral("小图场景存在生成按钮"));
        if (tinyGen) {
            tinyGen->click();
            auto* tinyResult = tinyIcons.findChild<QTextBrowser*>(QStringLiteral("iconResult"));
            check(tinyResult != nullptr
                      && tinyResult->toPlainText().contains(QStringLiteral("放大到 256 会失真")),
                  QStringLiteral("源图过小时黄色提示放大失真"));
            check(QImageReader(root + "/icons_tiny/ICON_256.PNG").size() == QSize(256, 256),
                  QStringLiteral("小图仍能生成 256x256 图标"));
        }
    }

    // 不支持的格式：读图失败时说明具体原因，并常驻一行支持格式提示
    {
        const QString webpPath = root + "/unsupported.webp";
        writeFile(webpPath, QByteArray("RIFFxxxxWEBP"));
        IconProcessor webpIcons;
        webpIcons.setProjectDir(project);
        auto* webpSrc = webpIcons.findChildren<QLineEdit*>().at(0);
        auto* webpOut = webpIcons.findChildren<QLineEdit*>().at(1);
        webpSrc->setText(webpPath);
        webpOut->setText(root + "/icons_webp");
        QPushButton* webpGen = nullptr;
        for (QPushButton* button : webpIcons.findChildren<QPushButton*>()) {
            if (button->text().contains(QStringLiteral("生成"))) {
                webpGen = button;
            }
        }
        check(webpGen != nullptr, QStringLiteral("不支持格式场景存在生成按钮"));
        if (webpGen) {
            webpGen->click();
            auto* webpResult = webpIcons.findChild<QTextBrowser*>(QStringLiteral("iconResult"));
            check(webpResult != nullptr
                      && webpResult->toPlainText().contains(
                          QStringLiteral(".webp 不在本版本支持的格式内")),
                  QStringLiteral("WebP 读图失败时给出格式原因"));
        }
        auto* formatHint = webpIcons.findChildren<QLineEdit*>().at(0);
        check(formatHint != nullptr
                  && (formatHint->placeholderText().contains(
                          QStringLiteral("PNG / JPG / BMP / GIF"))
                      || formatHint->toolTip().contains(QStringLiteral("PNG / JPG / BMP / GIF"))),
              QStringLiteral("图标页格式说明并入输入框（不占竖直空间）"));
    }

    // ---------- 3. fnpack 版本探测与拦截 ----------
    qputenv("STUB_VERSION", "1.2.3");
    FnpackManager manager;
    manager.setFnpackPath(stubPath);
    check(waitSignal(&manager, &FnpackManager::probeFinished), QStringLiteral("版本探测异步完成"));
    check(manager.version() == "1.2.3", QStringLiteral("解析版本号 1.2.3"));
    check(!manager.isVersionBlocked(), QStringLiteral("1.2.3 未被拦截"));
    check(manager.mayLackSignSupport(), QStringLiteral("低于 1.3.3 提示可能不支持签名"));

    qputenv("STUB_VERSION", "1.3.3");
    manager.probeVersion();
    check(waitSignal(&manager, &FnpackManager::probeFinished), QStringLiteral("1.3.3 探测完成"));
    check(manager.isVersionBlocked(), QStringLiteral("1.3.3 被拦截"));
    check(FnpackManager::blockedVersionMessage().contains("退出码为 0"),
          QStringLiteral("1.3.3 拦截文案包含已知 Bug 说明"));
    check(!FnpackManager::supportedDownloadVersions().contains("1.3.3"),
          QStringLiteral("下载版本选项不含 1.3.3"));
    check(FnpackManager::supportedDownloadVersions().contains("1.2.3")
              && FnpackManager::supportedDownloadVersions().contains("1.3.4"),
          QStringLiteral("下载版本选项含 1.2.3 与 1.3.4"));
    check(FnpackManager::downloadUrlFor("1.2.3")
              == "https://static2.fnnas.com/fnpack/fnpack-1.2.3-windows-amd64",
          QStringLiteral("下载地址规律正确"));
    check(waitSignal(&manager, &FnpackManager::capabilitiesChanged),
          QStringLiteral("命令行能力探测完成"));
    check(manager.capabilitiesKnown() && manager.supportsNoSign() && manager.supportsKeyCert()
              && manager.supportsCertCommand(),
          QStringLiteral("1.3.x 识别为支持 --nosign / --key / --cert / cert"));

    // ---------- 4. 打包执行与产物真实性校验 ----------
    qputenv("STUB_VERSION", "1.2.3");
    qunsetenv("STUB_NO_PRODUCT");
    qunsetenv("STUB_SLEEP_MS");

    QString logText;
    QObject::connect(&manager, &FnpackManager::logLine, [&](const QString& line) {
        logText += line + "\n";
    });

    BuildOptions options;
    options.projectDir = project;
    options.noSign = true;

    bool buildOk = false;
    QString productPath;
    QString buildMessage;
    QObject::connect(&manager, &FnpackManager::buildFinished,
                     [&](bool ok, const QString& path, const QString& message) {
                         buildOk = ok;
                         productPath = path;
                         buildMessage = message;
                     });

    manager.startBuild(options);
    check(waitSignal(&manager, &FnpackManager::buildFinished), QStringLiteral("打包异步完成"));
    check(buildOk, QStringLiteral("有产物时判定打包成功"));
    check(QFileInfo::exists(productPath) && QFileInfo(productPath).size() > 0,
          QStringLiteral("产物真实存在且非空"));
    check(logText.contains(QStringLiteral("打包中")), QStringLiteral("GBK 输出解码为中文"));
    check(logText.contains("--nosign"), QStringLiteral("调试模式传入 --nosign"));

    // extractErrorLine：优先取最后一行 Error:，供失败原因进界面
    check(FnpackManager::extractErrorLine(QStringLiteral("start\nError: first\nmiddle\nError: last one\nend\n"))
              == QStringLiteral("Error: last one"),
          QStringLiteral("extractErrorLine 取最后一行 Error"));
    // 1.2.3 不打 Error: 前缀，退而取最后一行含 failed / invalid 的输出
    check(FnpackManager::extractErrorLine(
              QStringLiteral("building...\nPacking failed. The value for platform in manifest is invalid.\n"))
              == QStringLiteral("Packing failed. The value for platform in manifest is invalid."),
          QStringLiteral("extractErrorLine 回退提取 failed/invalid 行（1.2.3 风格）"));
    check(FnpackManager::extractErrorLine(QStringLiteral("nothing wrong here\n")).isEmpty(),
          QStringLiteral("无 Error/failed/invalid 行时返回空"));

    // 退出码 0 但无产物 → 必须判失败
    QFile::remove(productPath);
    qputenv("STUB_NO_PRODUCT", "1");
    buildOk = true;
    buildMessage.clear();
    manager.startBuild(options);
    check(waitSignal(&manager, &FnpackManager::buildFinished), QStringLiteral("无产物场景异步完成"));
    check(!buildOk, QStringLiteral("退出码 0 但产物缺失时判定失败"));
    check(buildMessage == QStringLiteral("打包失败：未生成有效的 .fpk 文件。fnpack 退出码为 0，但产物缺失。"),
          QStringLiteral("产物缺失文案与要求一致"));
    qunsetenv("STUB_NO_PRODUCT");

    // fnpack 自己报 Error 且退出码非 0 → 判失败，且真实原因要拼进失败消息
    qputenv("STUB_ERROR", "1");
    buildMessage.clear();
    manager.startBuild(options);
    check(waitSignal(&manager, &FnpackManager::buildFinished), QStringLiteral("fnpack 报错场景异步完成"));
    check(!buildOk, QStringLiteral("fnpack 报 Error 且无产物时判定失败"));
    check(buildMessage.contains(QStringLiteral("fnpack 原因：Error: Packing failed. Invalid certificate.")),
          QStringLiteral("失败消息包含 fnpack 的 Error 行"));
    qunsetenv("STUB_ERROR");

    // ---------- 5. 取消打包 ----------
    qputenv("STUB_SLEEP_MS", "6000");
    buildMessage.clear();
    manager.startBuild(options);
    QTimer::singleShot(500, [&]() { manager.cancelBuild(); });
    check(waitSignal(&manager, &FnpackManager::buildFinished), QStringLiteral("取消后进程结束"));
    check(buildMessage == QStringLiteral("用户已取消"), QStringLiteral("取消日志标注“用户已取消”"));
    check(!manager.isBusy(), QStringLiteral("取消后恢复非忙碌状态"));
    qunsetenv("STUB_SLEEP_MS");

    // ---------- 5b. 旧版兼容：1.2.3 不支持 --nosign ----------
    qputenv("STUB_VERSION", "1.2.3");
    manager.probeVersion();
    waitSignal(&manager, &FnpackManager::probeFinished);
    check(waitSignal(&manager, &FnpackManager::capabilitiesChanged),
          QStringLiteral("1.2.3 能力探测完成"));
    check(manager.capabilitiesKnown() && !manager.supportsNoSign() && !manager.supportsCertCommand(),
          QStringLiteral("1.2.3 识别为不支持 --nosign 与 cert"));

    logText.clear();
    BuildOptions fallback;
    fallback.projectDir = project;
    fallback.noSign = true;
    fallback.allowPlainBuildFallback = true;
    manager.startBuild(fallback);
    check(waitSignal(&manager, &FnpackManager::buildFinished), QStringLiteral("兼容模式打包完成"));
    QString commandEcho;
    for (const QString& line : logText.split('\n')) {
        if (line.startsWith('>')) {
            commandEcho += line + "\n";
        }
    }
    check(!commandEcho.contains("--nosign"), QStringLiteral("兼容模式命令行不再传 --nosign"));
    check(logText.contains(QStringLiteral("兼容选项")), QStringLiteral("兼容模式在日志中明确说明"));
    check(buildOk, QStringLiteral("兼容模式仍能判定产物"));

    // ---------- 6. 证书导入 ----------
    bool certOk = false;
    QObject::connect(&manager, &FnpackManager::certImportFinished,
                     [&](bool ok, const QString&) { certOk = ok; });
    manager.importCertificate(root + "/a.key", root + "/a.crt");
    check(waitSignal(&manager, &FnpackManager::certImportFinished), QStringLiteral("证书导入异步完成"));
    check(certOk, QStringLiteral("证书导入成功判定"));
    check(logText.contains("cert import") && logText.contains("-key") && logText.contains("-crt"),
          QStringLiteral("证书导入参数为 cert import -key -crt"));

    // ---------- 7. 主窗口结构校验与 UI 状态 ----------
    // 先把测试替身改名，避免 MainWindow 自动探测到它，才能验证“未配置 fnpack”的禁用状态
    const QString stubHidden = QCoreApplication::applicationDirPath() + "/fnpack_stub.exe";
    QFile::rename(stubPath, stubHidden);
    QSettings().clear(); // 隔离历史设置，避免上一轮自检留下的 fnpack 路径干扰
    QSettings().sync();
    // 隔离环境：把用户桌面 fpk打包 目录里的真实 fnpack.exe 临时移走，自检结束后原样恢复
    const QString realFnpack = QDir::homePath() + "/Desktop/fpk打包/fnpack.exe";
    const QString realFnpackParked = root + "/real_fnpack_parked.exe";
    const bool realFnpackMoved = QFileInfo::exists(realFnpack) && QFile::rename(realFnpack, realFnpackParked);
    std::printf("[INFO] stub_hidden_exists=%d autodetect=%s\n",
                QFileInfo::exists(stubHidden) ? 1 : 0,
                FnpackManager().autoDetect().toUtf8().constData());

    QString reportText;
    QString statusText;
    bool buildEnabled = true;
    {
        MainWindow window;
        window.openProject(project);
        QApplication::processEvents();
        reportText = window.findChild<QTextBrowser*>("precheckReport")->toPlainText();
        statusText = window.findChild<QLabel*>("statusLabel")->text();
        buildEnabled = window.findChild<QPushButton*>("buildButton")->isEnabled();

        // 日志折叠：折叠后只留按钮一行，并在按钮上显示最后一条日志
        auto* logToggle = window.findChild<QPushButton*>(QStringLiteral("logToggle"));
        auto* logView = window.findChild<QPlainTextEdit*>(QStringLiteral("logView"));
        check(logToggle != nullptr && logView != nullptr,
              QStringLiteral("主窗口存在可折叠日志"));
        if (logToggle && logView) {
            logToggle->click();
            QApplication::processEvents();
            check(logView->isHidden(), QStringLiteral("折叠日志后日志区隐藏"));
            QString expectedLast = logView->toPlainText().split(QLatin1Char('\n')).last();
            if (expectedLast.size() > 56) {
                expectedLast = expectedLast.left(56) + QStringLiteral("…");
            }
            check(logToggle->text() == QStringLiteral("▸ ") + expectedLast,
                  QStringLiteral("折叠后按钮显示最后一条日志"));
            logToggle->click();
            QApplication::processEvents();
            check(!logView->isHidden(), QStringLiteral("再次点击恢复展开日志"));
        }

        // 保存 manifest 必须写进执行日志，便于追溯
        QPushButton* saveManifestBtn = nullptr;
        for (QPushButton* button : window.findChildren<QPushButton*>()) {
            if (button->text().contains(QStringLiteral("保存 manifest"))) {
                saveManifestBtn = button;
            }
        }
        check(saveManifestBtn != nullptr, QStringLiteral("Manifest 页存在保存按钮"));
        if (saveManifestBtn && logView) {
            saveManifestBtn->click();
            QApplication::processEvents();
            check(logView->toPlainText().contains(QStringLiteral("manifest 已保存")),
                  QStringLiteral("保存 manifest 写入执行日志"));
        }

        check(reportText.contains("cmd/main"), QStringLiteral("预检报告包含 cmd 脚本清单"));
        check(reportText.contains("app/ui"), QStringLiteral("预检报告包含 desktop_uidir 目录检查"));
        std::printf("[INFO] phaseA status=%s buildEnabled=%d\n",
                    statusText.toUtf8().constData(), buildEnabled ? 1 : 0);
        check(!buildEnabled, QStringLiteral("未配置 fnpack 时打包按钮禁用"));
        check(statusText.contains("fnpack.exe"), QStringLiteral("状态栏提示未找到 fnpack.exe"));

        // 缺 install_init 的项目 → 红色阻断；其余脚本缺失 → 黄色警告
        const QString brokenProject = makeFixture(root + "/proj_broken", false);
        window.openProject(brokenProject);
        QApplication::processEvents();
        const QString brokenReport =
            window.findChild<QTextBrowser*>("precheckReport")->toPlainText();
        check(brokenReport.contains(QStringLiteral("cmd/install_init"))
                  && brokenReport.contains(QStringLiteral("[阻断]")),
              QStringLiteral("install_init 缺失列为红色阻断"));
        check(brokenReport.contains(QStringLiteral("[警告]")),
              QStringLiteral("其余脚本缺失列为黄色警告"));

        // 配置 JSON 非法 → 红色阻断
        writeFile(brokenProject + "/config/privilege", "{not json");
        window.openProject(brokenProject);
        QApplication::processEvents();
        check(window.findChild<QTextBrowser*>("precheckReport")->toPlainText().contains(
                  QStringLiteral("不是合法 JSON")),
              QStringLiteral("config JSON 非法时红色阻断"));

        window.resize(1060, 880);
        QApplication::processEvents();
        QDir().mkpath(QCoreApplication::applicationDirPath() + "/screenshots");
        window.grab().save(QCoreApplication::applicationDirPath() + "/screenshots/mainwindow.png");
        check(QFileInfo::exists(QCoreApplication::applicationDirPath() + "/screenshots/mainwindow.png"),
              QStringLiteral("主窗口截图已生成"));
    }

    // 产物校验标记：三态、旧式旁路兼容、新位置（AppData）、全量产物汇总
    {
        const QString markerProject = makeFixture(root + "/proj_marker", true);
        const QByteArray fakeProduct("FAKEFPK-DATA");
        const QString productPath = markerProject + "/newapp.fpk";
        writeFile(productPath, fakeProduct);
        // 产物晚于安装基线：缺标记应判“疑似不完整”，而不是旧版本产物
        {
            QFile futureFile(productPath);
            futureFile.open(QIODevice::ReadWrite);
            futureFile.setFileTime(QDateTime::currentDateTime().addSecs(120),
                                   QFileDevice::FileModificationTime);
            futureFile.close();
        }
        MainWindow window;
        window.openProject(markerProject);
        QApplication::processEvents();
        auto* productLabel = window.findChild<QLabel*>(QStringLiteral("productLabel"));
        check(productLabel != nullptr
                  && productLabel->text().contains(QStringLiteral("无法解析包内容")),
              QStringLiteral("缺 .ok 标记时产物行提示具体原因"));
        check(productLabel != nullptr
                  && productLabel->styleSheet().contains(QStringLiteral("d32f2f")),
              QStringLiteral("不完整产物用红色标注"));
        check(window.findChild<QTextBrowser*>("precheckReport")->toPlainText().contains(
                  QStringLiteral("建议重新打包")),
              QStringLiteral("预检报告提示建议重新打包"));

        const QString digest = QString::fromLatin1(
            QCryptographicHash::hash(fakeProduct, QCryptographicHash::Sha256).toHex().left(16));
        const QByteArray markerContent = QStringLiteral("size=%1\nsha256=%2\n")
                                             .arg(fakeProduct.size())
                                             .arg(digest)
                                             .toUtf8();
        // 旧式旁路 .ok（与产物同级）仍兼容
        writeFile(productPath + ".ok", markerContent);
        window.openProject(markerProject);
        QApplication::processEvents();
        check(productLabel != nullptr
                  && productLabel->text().contains(QStringLiteral("校验通过")),
              QStringLiteral("旧式旁路标记仍兼容"));
        check(!window.findChild<QTextBrowser*>("precheckReport")->toPlainText().contains(
                  QStringLiteral("建议重新打包")),
              QStringLiteral("标记匹配后预检不再提示重新打包"));

        // 新位置：%LOCALAPPDATA%/<org>/<app>/markers/<项目哈希>/
        QFile::remove(productPath + ".ok");
        const QString projectKey = QString::fromLatin1(
            QCryptographicHash::hash(QFileInfo(productPath).absolutePath().toUtf8(),
                                     QCryptographicHash::Sha1)
                .toHex()
                .left(16));
        const QString newMarkerPath =
            QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation))
                .filePath(QStringLiteral("markers/%1/newapp.fpk.ok").arg(projectKey));
        writeFile(newMarkerPath, markerContent);
        window.openProject(markerProject);
        QApplication::processEvents();
        check(productLabel != nullptr
                  && productLabel->text().contains(QStringLiteral("校验通过")),
              QStringLiteral("标记移到 AppData 后仍能校验通过"));

        // 同尺寸篡改一个字节：SHA 必须识别出来
        {
            QFile tampered(productPath);
            tampered.open(QIODevice::ReadWrite);
            char first = 0;
            tampered.getChar(&first);
            tampered.seek(0);
            tampered.putChar(static_cast<char>(first ^ 0x5A));
            tampered.close();
        }
        window.openProject(markerProject);
        QApplication::processEvents();
        check(productLabel != nullptr
                  && productLabel->text().contains(QStringLiteral("疑似不完整")),
              QStringLiteral("同尺寸篡改被 SHA 识别"));
        check(window.findChild<QTextBrowser*>("precheckReport")->toPlainText().contains(
                  QStringLiteral("疑似不完整")),
              QStringLiteral("预检汇总疑似不完整产物"));

        // 老产物（早于安装基线）缺标记：温和文案，不判坏包；多个产物汇总
        const QString legacyProject = makeFixture(root + "/proj_legacy", true);
        for (const QString& name : {QStringLiteral("oldapp.fpk"), QStringLiteral("oldapp2.fpk")}) {
            const QString path = legacyProject + "/" + name;
            writeFile(path, "OLD-FPK");
            QFile oldFile(path);
            oldFile.open(QIODevice::ReadWrite);
            oldFile.setFileTime(QDateTime(QDate(2020, 1, 1), QTime(0, 0)),
                                QFileDevice::FileModificationTime);
            oldFile.close();
        }
        window.openProject(legacyProject);
        QApplication::processEvents();
        check(productLabel != nullptr
                  && productLabel->text().contains(QStringLiteral("旧版本生成")),
              QStringLiteral("老产物缺标记时用旧版本温和文案"));
        check(productLabel != nullptr
                  && productLabel->styleSheet().contains(QStringLiteral("b45309")),
              QStringLiteral("老产物用琥珀色而非红色"));
        const QString legacyReport =
            window.findChild<QTextBrowser*>("precheckReport")->toPlainText();
        check(!legacyReport.contains(QStringLiteral("疑似不完整")),
              QStringLiteral("老产物不被判为疑似不完整"));
        check(legacyReport.contains(QStringLiteral("2 个旧版本产物（早于本软件安装基线）未记录校验信息")),
              QStringLiteral("全部 .fpk 参与校验并汇总数量"));
    }

    // 结构完整但无标记的新产物（如换机/清过 LocalAppData）：判“未记录校验”，不误报坏包
    {
        const QString tarProject = makeFixture(root + "/proj_tar", true);
        const QString tarProduct = tarProject + "/tarball.fpk";
        QByteArray header(512, '\0');
        header.replace(0, 8, QByteArray("manifest"));
        header.replace(124, 12, QByteArray("00000000000\0", 12));
        // fpk 真实容器是 gzip 流（1F 8B），不是裸 tar
        const QByteArray gz = gzipCompress(header + QByteArray(1024, '\0'));
        writeFile(tarProduct, gz);
        {
            QFile gzFile(tarProduct);
            gzFile.open(QIODevice::ReadOnly);
            check(gzFile.peek(2) == QByteArray::fromHex("1f8b"),
                  QStringLiteral("测试夹具与 fnpack 一致使用 gzip 容器"));
        }
        check(!gz.isEmpty(), QStringLiteral("测试夹具 gzip 压缩成功"));
        QFile tarFile(tarProduct);
        tarFile.open(QIODevice::ReadWrite);
        tarFile.setFileTime(QDateTime::currentDateTime().addSecs(120),
                            QFileDevice::FileModificationTime);
        tarFile.close();
        MainWindow window;
        window.openProject(tarProject);
        QApplication::processEvents();
        auto* productLabel = window.findChild<QLabel*>(QStringLiteral("productLabel"));
        check(productLabel != nullptr
                  && productLabel->text().contains(QStringLiteral("结构完整")),
              QStringLiteral("gzip 包内 manifest 可被识别（按“未记录校验”放过）"));
        check(productLabel != nullptr
                  && productLabel->styleSheet().contains(QStringLiteral("b45309")),
              QStringLiteral("结构完整的无标记产物用琥珀色"));
        const QString tarReport =
            window.findChild<QTextBrowser*>("precheckReport")->toPlainText();
        check(!tarReport.contains(QStringLiteral("疑似不完整")),
              QStringLiteral("结构完整时不误报疑似不完整"));
        check(tarReport.contains(QStringLiteral("1 个产物结构完整但未记录校验信息")),
              QStringLiteral("预检汇总未记录校验信息的产物"));
    }

    // 解压后 > 64 KB 的完好包需要多轮 inflate：必须仍识别为结构完整
    // （防护"输出缓冲满 → 丢掉未消费输入"的回归）
    {
        const QString multiProject = makeFixture(root + "/proj_multiblock", true);
        const QString multiProduct = multiProject + "/multi.fpk";
        QByteArray header(512, '\0');
        header.replace(0, 8, QByteArray("manifest"));
        header.replace(124, 12, QByteArray("00000000000\0", 12));
        writeFile(multiProduct, gzipCompress(header + QByteArray(2 * 1024 * 1024, '\0')));
        QFile multiFile(multiProduct);
        multiFile.open(QIODevice::ReadWrite);
        multiFile.setFileTime(QDateTime::currentDateTime().addSecs(120),
                              QFileDevice::FileModificationTime);
        multiFile.close();
        MainWindow window;
        window.openProject(multiProject);
        QApplication::processEvents();
        auto* multiLabel = window.findChild<QLabel*>(QStringLiteral("productLabel"));
        check(multiLabel != nullptr
                  && multiLabel->text().contains(QStringLiteral("结构完整")),
              QStringLiteral("多轮解压的完好包仍识别为结构完整"));
    }

    // 尾部损坏（manifest 之后被翻转 / 截断）必须判坏包，且底部产物栏与预检文案一致
    {
        const QString tailProject = makeFixture(root + "/proj_tailbad", true);
        const QString tailProduct = tailProject + "/tailbad.fpk";
        QByteArray header(512, '\0');
        header.replace(0, 8, QByteArray("manifest"));
        header.replace(124, 12, QByteArray("00000000000\0", 12));
        QByteArray gz = gzipCompress(header + QByteArray(1024, '\0'));
        // 翻转 gzip trailer 最后一个字节（ISIZE），manifest 本身完好
        gz[gz.size() - 1] = static_cast<char>(gz.at(gz.size() - 1) ^ 0xFF);
        writeFile(tailProduct, gz);
        QFile tailFile(tailProduct);
        tailFile.open(QIODevice::ReadWrite);
        tailFile.setFileTime(QDateTime::currentDateTime().addSecs(120),
                             QFileDevice::FileModificationTime);
        tailFile.close();
        MainWindow window;
        window.openProject(tailProject);
        QApplication::processEvents();
        auto* tailLabel = window.findChild<QLabel*>(QStringLiteral("productLabel"));
        check(tailLabel != nullptr && tailLabel->text().contains(QStringLiteral("疑似不完整")),
              QStringLiteral("尾部损坏的包被判疑似不完整"));
        check(tailLabel != nullptr
                  && tailLabel->styleSheet().contains(QStringLiteral("d32f2f")),
              QStringLiteral("尾部损坏用红色标注"));
        // P3 回归：底部产物栏必须给出"无法解析包内容"，不能仍写"缺少打包校验标记"
        check(tailLabel != nullptr
                  && tailLabel->text().contains(QStringLiteral("无法解析包内容"))
                  && !tailLabel->text().contains(QStringLiteral("缺少打包校验标记")),
              QStringLiteral("底部产物栏与预检一致给出容器损坏原因"));
    }

    // 尾部截断 8 字节（gzip trailer 不完整）同样必须判坏包
    {
        const QString cutProject = makeFixture(root + "/proj_tailcut", true);
        const QString cutProduct = cutProject + "/tailcut.fpk";
        QByteArray header(512, '\0');
        header.replace(0, 8, QByteArray("manifest"));
        header.replace(124, 12, QByteArray("00000000000\0", 12));
        QByteArray gz = gzipCompress(header + QByteArray(1024, '\0'));
        gz.chop(8); // 截掉 CRC32 + ISIZE
        writeFile(cutProduct, gz);
        QFile cutFile(cutProduct);
        cutFile.open(QIODevice::ReadWrite);
        cutFile.setFileTime(QDateTime::currentDateTime().addSecs(120),
                            QFileDevice::FileModificationTime);
        cutFile.close();
        MainWindow window;
        window.openProject(cutProject);
        QApplication::processEvents();
        auto* cutLabel = window.findChild<QLabel*>(QStringLiteral("productLabel"));
        check(cutLabel != nullptr && cutLabel->text().contains(QStringLiteral("疑似不完整")),
              QStringLiteral("尾部截断的包被判疑似不完整"));
    }

    // 探测上限必须是真出口：超限立即返回"未知"，不停留、也不冒称结构完整
    {
        const QString bigProject = makeFixture(root + "/proj_oversize", true);
        const QString bigProduct = bigProject + "/big.fpk";
        // 解压后 8 MB 的零流（压缩后约 8 KB），把解压量上限压到 1 MB
        writeFile(bigProduct, gzipCompress(QByteArray(8 * 1024 * 1024, '\0')));
        QFile bigFile(bigProduct);
        bigFile.open(QIODevice::ReadWrite);
        bigFile.setFileTime(QDateTime::currentDateTime().addSecs(120),
                            QFileDevice::FileModificationTime);
        bigFile.close();
        qputenv("FPK_PROBE_MAX_OUTPUT", QByteArray::number(1024 * 1024));
        QElapsedTimer timer;
        timer.start();
        MainWindow window;
        window.openProject(bigProject);
        QApplication::processEvents();
        const qint64 elapsed = timer.elapsed();
        qunsetenv("FPK_PROBE_MAX_OUTPUT");
        auto* bigLabel = window.findChild<QLabel*>(QStringLiteral("productLabel"));
        check(elapsed < 3000,
              QStringLiteral("超限时立即停止解压（打开工程耗时 %1 ms）").arg(elapsed));
        check(bigLabel != nullptr
                  && bigLabel->text().contains(QStringLiteral("未完成完整性校验")),
              QStringLiteral("超限产物提示未完成完整性校验"));
        check(bigLabel != nullptr
                  && !bigLabel->text().contains(QStringLiteral("结构完整")),
              QStringLiteral("超限产物不得冒称结构完整"));
        check(bigLabel != nullptr
                  && bigLabel->styleSheet().contains(QStringLiteral("b45309")),
              QStringLiteral("超限产物用琥珀色而非红色"));
        const QString oversizeReport =
            window.findChild<QTextBrowser*>(QStringLiteral("precheckReport"))->toPlainText();
        check(oversizeReport.contains(QStringLiteral("检查超时或解压量过大")),
              QStringLiteral("预检汇总写明超时/解压量超限原因"));
        check(!oversizeReport.contains(QStringLiteral("文件过大或检查超时")),
              QStringLiteral("预检不再使用笼统的超限措辞"));
    }

    // 文件体积预检：超过读取阈值时连开头都不读，直接判"未完成完整性校验"
    {
        const QString hugeProject = makeFixture(root + "/proj_hugefile", true);
        const QString hugeProduct = hugeProject + "/huge.fpk";
        QByteArray header(512, '\0');
        header.replace(0, 8, QByteArray("manifest"));
        // 用不规则数据保证压缩后体积远大于 64 字节，才可能触发"读前体积阈值"
        QByteArray payload(8192, '\0');
        for (int i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<char>((i * 37 + (i >> 3) * 91) & 0xFF);
        }
        writeFile(hugeProduct, gzipCompress(header + payload));
        QFile hugeFile(hugeProduct);
        hugeFile.open(QIODevice::ReadWrite);
        hugeFile.setFileTime(QDateTime::currentDateTime().addSecs(120),
                             QFileDevice::FileModificationTime);
        hugeFile.close();
        qputenv("FPK_PROBE_MAX_FILE", QByteArray::number(64));
        MainWindow window;
        window.openProject(hugeProject);
        QApplication::processEvents();
        qunsetenv("FPK_PROBE_MAX_FILE");
        auto* hugeLabel = window.findChild<QLabel*>(QStringLiteral("productLabel"));
        check(hugeLabel != nullptr
                  && hugeLabel->text().contains(QStringLiteral("文件超过"))
                  && hugeLabel->text().contains(QStringLiteral("未做完整性校验"))
                  && !hugeLabel->text().contains(QStringLiteral("疑似不完整")),
              QStringLiteral("超过体积阈值时不读文件直接判未做校验"));
        const QString hugeReport =
            window.findChild<QTextBrowser*>(QStringLiteral("precheckReport"))->toPlainText();
        check(hugeReport.contains(QStringLiteral("个产物文件超过")),
              QStringLiteral("体积门槛的预检汇总单独说明超过体积"));
    }

    // 真实 fnpack 产物回归：设 FPK_REAL_SAMPLE 指向真实 .fpk 后运行（默认跳过，不计项）。
    // 自检替身覆盖不了真实压缩器输出，用真实样包确认 gzip 探测对实际产物生效
    {
        const QString realSample = qEnvironmentVariable("FPK_REAL_SAMPLE");
        if (!realSample.isEmpty() && QFileInfo(realSample).isFile()) {
            const QString realProject = makeFixture(root + "/proj_real", true);
            const QString realProduct = realProject + "/real.fpk";
            QFile::copy(realSample, realProduct);
            // CopyFile 保留源 mtime，晚于安装基线才能按“新产物”走结构探测分支
            QFile realFile(realProduct);
            realFile.open(QIODevice::ReadWrite);
            realFile.setFileTime(QDateTime::currentDateTime().addSecs(120),
                                 QFileDevice::FileModificationTime);
            realFile.close();
            {
                QFile gzFile(realProduct);
                gzFile.open(QIODevice::ReadOnly);
                check(gzFile.peek(2) == QByteArray::fromHex("1f8b"),
                      QStringLiteral("真实样包为 gzip 容器"));
            }
            MainWindow window;
            window.openProject(realProject);
            QApplication::processEvents();
            auto* realLabel = window.findChild<QLabel*>(QStringLiteral("productLabel"));
            check(realLabel != nullptr
                      && realLabel->text().contains(QStringLiteral("结构完整")),
                  QStringLiteral("真实 fnpack gzip 产物可识别为结构完整"));
            const QString realReport =
                window.findChild<QTextBrowser*>("precheckReport")->toPlainText();
            check(!realReport.contains(QStringLiteral("疑似不完整")),
                  QStringLiteral("真实产物不被误报疑似不完整"));
        }
    }

    // 标记目录清理：90 天未更新的孤儿目录在启动时删除
    {
        const QString markersRoot =
            QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation))
                .filePath(QStringLiteral("markers"));
        const QString orphanDir = markersRoot + "/orphan_cleanup_test";
        QDir().mkpath(orphanDir);
        writeFile(orphanDir + "/old.fpk.ok", QByteArray("x"));
        QFile orphanFile(orphanDir + "/old.fpk.ok");
        orphanFile.open(QIODevice::ReadWrite);
        orphanFile.setFileTime(QDateTime(QDate(2020, 1, 1), QTime(0, 0)),
                               QFileDevice::FileModificationTime);
        orphanFile.close();
        const QString keepDir = markersRoot + "/active_marker_test";
        QDir().mkpath(keepDir);
        writeFile(keepDir + "/recent.fpk.ok", QByteArray("x"));
        MainWindow window; // 构造时调用 loadSettings → pruneOldMarkerDirs
        check(!QDir(orphanDir).exists(), QStringLiteral("90 天未更新的标记目录被清理"));
        check(QDir(keepDir).exists(), QStringLiteral("未到期的标记目录保留"));
        QDir(keepDir).removeRecursively();
    }

    // 恢复替身并模拟 1.3.3：主窗口应禁用打包并给出已知 Bug 红字
    QFile::rename(stubHidden, stubPath);
    qputenv("STUB_VERSION", "1.3.3");
    {
        MainWindow window;
        window.openProject(project);
        QElapsedTimer timer;
        timer.start();
        QString status;
        while (timer.elapsed() < 10000) {
            QApplication::processEvents(QEventLoop::AllEvents, 50);
            status = window.findChild<QLabel*>("statusLabel")->text();
            if (status.contains("1.3.3")) {
                break;
            }
        }
        std::printf("[INFO] phaseB status=%s\n", status.toUtf8().constData());
        check(status.contains("1.3.3"), QStringLiteral("1.3.3 时主窗口给出已知 Bug 提示"));
        check(!window.findChild<QPushButton*>("buildButton")->isEnabled(),
              QStringLiteral("1.3.3 时打包按钮禁用"));
        check(window.findChild<QTextBrowser*>("precheckReport")->toPlainText().contains(
                  QStringLiteral("[阻断]")),
              QStringLiteral("1.3.3 在预检报告中列为阻断"));
        window.grab().save(QCoreApplication::applicationDirPath() + "/screenshots/mainwindow_blocked.png");
    }
    qputenv("STUB_VERSION", "1.2.3");

    // 模拟 1.2.3 + 调试模式且未勾兼容：不支持 --nosign 必须红色阻断并禁用打包
    {
        QSettings().clear();
        QSettings().sync();
        MainWindow window;
        window.openProject(project);
        QElapsedTimer timer;
        timer.start();
        QString status;
        bool blocked = false;
        while (timer.elapsed() < 10000) {
            QApplication::processEvents(QEventLoop::AllEvents, 50);
            status = window.findChild<QLabel*>("statusLabel")->text();
            if (status.contains(QStringLiteral("红色阻断"))) {
                blocked = true;
                break;
            }
        }
        std::printf("[INFO] phaseC status=%s\n", status.toUtf8().constData());
        check(blocked, QStringLiteral("1.2.3 不支持 --nosign 时预检红色阻断"));
        check(!window.findChild<QPushButton*>("buildButton")->isEnabled(),
              QStringLiteral("不支持 --nosign 且未勾兼容时打包按钮禁用"));
        check(window.findChild<QTextBrowser*>("precheckReport")->toPlainText().contains(
                  QStringLiteral("unknown flag")),
              QStringLiteral("预检报告注明直接打包必失败"));

        // 勾选兼容旧版后：降为黄色警告，允许打包，状态栏回显真实命令形态
        auto* legacy = window.findChild<QCheckBox*>(QStringLiteral("legacyFallback"));
        check(legacy != nullptr, QStringLiteral("兼容旧版复选框存在"));
        if (legacy) {
            legacy->setChecked(true);
            QApplication::processEvents();
            check(window.findChild<QPushButton*>("buildButton")->isEnabled(),
                  QStringLiteral("勾选兼容旧版后允许打包"));
            check(window.findChild<QLabel*>("statusLabel")->text().contains(QStringLiteral("兼容旧版")),
                  QStringLiteral("状态栏回显兼容旧版的真实命令"));
        }
        window.grab().save(QCoreApplication::applicationDirPath() + "/screenshots/mainwindow_legacy_block.png");
    }

    // 模拟 1.2.3 + 签名模式：不支持 --key/--cert 必须红色阻断并禁用打包（与 --nosign 同级）
    {
        QSettings().clear();
        QSettings().sync();
        MainWindow window;
        window.openProject(project);
        QApplication::processEvents();
        auto* signRadio = window.findChild<QRadioButton*>(QStringLiteral("signModeRadio"));
        check(signRadio != nullptr, QStringLiteral("签名模式单选框存在"));
        if (signRadio) {
            signRadio->setChecked(true);
            QElapsedTimer timer;
            timer.start();
            while (timer.elapsed() < 10000) {
                QApplication::processEvents(QEventLoop::AllEvents, 50);
                if (window.findChild<QTextBrowser*>(QStringLiteral("precheckReport"))
                        ->toPlainText().contains(QStringLiteral("不支持 --key"))) {
                    break;
                }
            }
            const QString signReport =
                window.findChild<QTextBrowser*>(QStringLiteral("precheckReport"))->toPlainText();
            check(signReport.contains(QStringLiteral("不支持 --key")),
                  QStringLiteral("1.2.3 签名模式预检给出阻断提示"));
            check(signReport.contains(QStringLiteral("[阻断]")),
                  QStringLiteral("1.2.3 签名模式阻断级别为红色"));
            check(!window.findChild<QPushButton*>(QStringLiteral("buildButton"))->isEnabled(),
                  QStringLiteral("1.2.3 签名模式打包按钮禁用"));

            // 显式指定不存在的 key/crt：只报两条具体项，不再叠通用句
            auto* filesRadio = window.findChild<QRadioButton*>(QStringLiteral("useCertFilesRadio"));
            auto* keyEdit = window.findChild<QLineEdit*>(QStringLiteral("keyFileEdit"));
            auto* crtEdit = window.findChild<QLineEdit*>(QStringLiteral("certFileEdit"));
            check(filesRadio != nullptr && keyEdit != nullptr && crtEdit != nullptr,
                  QStringLiteral("显式指定 key/crt 控件存在"));
            if (filesRadio && keyEdit && crtEdit) {
                filesRadio->setChecked(true);
                keyEdit->setText(root + "/nope/missing.key");
                crtEdit->setText(root + "/nope/missing.crt");
                QApplication::processEvents();
                window.findChild<QPushButton*>(QStringLiteral("precheckButton"))->click();
                QApplication::processEvents();
                const QString missingReport =
                    window.findChild<QTextBrowser*>(QStringLiteral("precheckReport"))->toPlainText();
                check(missingReport.contains(QStringLiteral("私钥文件不存在"))
                          && missingReport.contains(QStringLiteral("证书文件不存在")),
                      QStringLiteral("缺失的私钥/证书分别给出具体原因"));
                check(!missingReport.contains(QStringLiteral("签名模式需要私钥和证书文件")),
                      QStringLiteral("已给出具体原因时不再叠通用句"));
            }
        }
    }

    if (realFnpackMoved) {
        const bool restored = QFile::rename(realFnpackParked, realFnpack);
        check(restored, QStringLiteral("自检后已恢复用户原有的真实 fnpack.exe"));
    }

    std::printf("[INFO] screenshots=%s\n",
                (QCoreApplication::applicationDirPath() + "/screenshots").toUtf8().constData());
    std::printf("[INFO] fixture=%s\n", project.toUtf8().constData());

    std::printf("\nRESULT passed=%d failed=%d\n", g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
