#include "IconProcessor.h"

#include <QColorSpace>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QIcon>
#include <QImage>
#include <QImageReader>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPainter>
#include <QPushButton>
#include <QTextBrowser>
#include <QVBoxLayout>

namespace {
constexpr qint64 kMaxIconBytes = 1024 * 1024; // 1024 KB

struct IconTarget {
    int size;
    const char* name;
};

const IconTarget kTargets[] = {
    {64, "ICON.PNG"},
    {256, "ICON_256.PNG"}
};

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

// 读图失败时按扩展名给具体原因：用户从“所有文件”里选了 WebP/AVIF 时能知道是不支持而非图片坏了
QString unreadableReason(const QString& path)
{
    const QFileInfo info(path);
    if (!info.exists()) {
        return QStringLiteral("文件不存在或路径不可访问");
    }
    const QString suffix = info.suffix().toLower();
    static const QStringList supported = {QStringLiteral("png"), QStringLiteral("jpg"),
                                          QStringLiteral("jpeg"), QStringLiteral("bmp"),
                                          QStringLiteral("gif")};
    if (!suffix.isEmpty() && !supported.contains(suffix)) {
        return QStringLiteral(".%1 不在本版本支持的格式内（PNG/JPG/BMP/GIF），可先另存为 PNG")
            .arg(suffix);
    }
    return QStringLiteral("文件可能已损坏，或不是有效图片");
}

} // namespace

// 保留最近 keep 个 .bak.<时间戳> 备份；历史遗留的无时间戳 .bak 也纳入清理范围，
// 避免新旧两种命名混在一起，用户分不清哪个是本次生成的
QStringList IconProcessor::pruneBackups(const QString& dir, const QString& name, int keep)
{
    QDir directory(dir);
    QStringList backups =
        directory.entryList({name + QStringLiteral(".bak.*")}, QDir::Files, QDir::Name);
    const QString legacy = name + QStringLiteral(".bak");
    if (QFileInfo::exists(directory.filePath(legacy))) {
        backups << legacy;
    }
    backups.sort(); // 无时间戳的 ".bak" 是 ".bak.<时间戳>" 的前缀，排在前面优先清理
    QStringList removed;
    for (int i = 0; i < backups.size() - keep; ++i) {
        const QString file = backups.at(i);
        if (directory.remove(file)) {
            removed << file;
        }
    }
    return removed;
}

IconProcessor::IconProcessor(QWidget* parent)
    : QWidget(parent)
{
    buildUi();
}

void IconProcessor::buildUi()
{
    auto* root = new QVBoxLayout(this);

    root->setSpacing(10);

    auto* srcRow = new QHBoxLayout;
    auto* srcLabel = new QLabel(QStringLiteral("源图片"), this);
    srcLabel->setProperty("fieldLabel", true);
    srcLabel->setFixedWidth(64);
    srcRow->addWidget(srcLabel);
    m_srcEdit = new QLineEdit(this);
    // 格式提示放进 placeholder / tooltip：常驻可见又不占用竖直空间（日志展开时
    // 单独一行会被挤出可视区）
    m_srcEdit->setPlaceholderText(
        QStringLiteral("支持 PNG / JPG / BMP / GIF；建议源图 ≥ 256×256"));
    m_srcEdit->setToolTip(QStringLiteral("支持格式：PNG / JPG / BMP / GIF；建议源图不小于 256×256"));
    srcRow->addWidget(m_srcEdit, 1);
    auto* srcBtn = new QPushButton(QStringLiteral("浏览…"), this);
    srcBtn->setIcon(QIcon(QStringLiteral(":/icons/image.svg")));
    srcBtn->setToolTip(QStringLiteral("支持格式：PNG / JPG / BMP / GIF；建议源图不小于 256×256"));
    srcRow->addWidget(srcBtn);
    root->addLayout(srcRow);

    auto* outRow = new QHBoxLayout;
    auto* outLabel = new QLabel(QStringLiteral("输出目录"), this);
    outLabel->setProperty("fieldLabel", true);
    outLabel->setFixedWidth(64);
    outRow->addWidget(outLabel);
    m_outEdit = new QLineEdit(this);
    m_outEdit->setPlaceholderText(QStringLiteral("留空则输出到项目根目录（未选项目时输出到程序目录）"));
    outRow->addWidget(m_outEdit, 1);
    auto* outBtn = new QPushButton(QStringLiteral("浏览…"), this);
    outBtn->setIcon(QIcon(QStringLiteral(":/icons/folder.svg")));
    outRow->addWidget(outBtn);
    root->addLayout(outRow);

    // 生成/复制按钮放在输入行下方、预览之前：窗口再矮也能在顶部直接看到并点到，
    // 不会被下方预览/结果区或日志遮挡
    auto* btnRow = new QHBoxLayout;
    btnRow->setSpacing(10);
    m_generateBtn = new QPushButton(QStringLiteral("生成 ICON.PNG 与 ICON_256.PNG"), this);
    m_generateBtn->setProperty("role", QStringLiteral("primary"));
    m_generateBtn->setIcon(QIcon(QStringLiteral(":/icons/image.svg")));
    m_generateBtn->setMinimumHeight(34);
    m_copyBtn = new QPushButton(QStringLiteral("复制到项目根目录"), this);
    m_copyBtn->setIcon(QIcon(QStringLiteral(":/icons/folder.svg")));
    m_copyBtn->setMinimumHeight(34);
    m_copyBtn->setEnabled(false);
    btnRow->addWidget(m_generateBtn, 1);
    btnRow->addWidget(m_copyBtn, 1);
    root->addLayout(btnRow);

    // 预览与结果并排：结果区不再单独占一满行，默认窗口高度下两行校验结果也能看到
    auto* midRow = new QHBoxLayout;
    midRow->setSpacing(14);
    m_preview = new QLabel(QStringLiteral("预览"), this);
    m_preview->setObjectName(QStringLiteral("iconPreview"));
    m_preview->setFixedSize(120, 120);
    m_preview->setAlignment(Qt::AlignCenter);
    midRow->addWidget(m_preview, 0, Qt::AlignTop);

    m_result = new QTextBrowser(this);
    m_result->setObjectName(QStringLiteral("iconResult"));
    m_result->setOpenExternalLinks(false);
    m_result->setPlaceholderText(QStringLiteral("生成后在此显示尺寸、格式与体积校验结果"));
    m_result->setMinimumHeight(120);
    midRow->addWidget(m_result, 1);
    root->addLayout(midRow, 1);

    connect(srcBtn, &QPushButton::clicked, this, &IconProcessor::chooseSource);
    connect(outBtn, &QPushButton::clicked, this, &IconProcessor::chooseOutputDir);
    connect(m_generateBtn, &QPushButton::clicked, this, &IconProcessor::generate);
    connect(m_copyBtn, &QPushButton::clicked, this, &IconProcessor::copyToProject);
    connect(m_srcEdit, &QLineEdit::textChanged, this, [this](const QString& text) {
        updatePreview(QImage(text));
    });
}

void IconProcessor::updatePreview(const QImage& image)
{
    if (image.isNull()) {
        m_preview->setPixmap(QPixmap());
        m_preview->setText(QStringLiteral("预览"));
        return;
    }
    m_preview->setText(QString());
    m_preview->setPixmap(QPixmap::fromImage(image).scaled(
        m_preview->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation));
}

void IconProcessor::setProjectDir(const QString& dir)
{
    m_projectDir = dir;
    m_copyBtn->setEnabled(m_hasGenerated && !m_projectDir.isEmpty());
    if (m_outEdit->text().isEmpty() && !dir.isEmpty()) {
        m_outEdit->setText(dir);
    }
}

void IconProcessor::chooseSource()
{
    const QString file = QFileDialog::getOpenFileName(
        this, QStringLiteral("选择源图片"), QString(),
        QStringLiteral("图片文件 (*.png *.jpg *.jpeg *.bmp *.gif);;所有文件 (*.*)"));
    if (!file.isEmpty()) {
        m_srcEdit->setText(file);
        // 同一个路径重复选择时 textChanged 不会触发，这里显式刷新一次预览
        updatePreview(QImage(file));
    }
}

void IconProcessor::chooseOutputDir()
{
    const QString dir = QFileDialog::getExistingDirectory(
        this, QStringLiteral("选择图标输出目录"),
        m_outEdit->text().isEmpty() ? m_projectDir : m_outEdit->text());
    if (!dir.isEmpty()) {
        m_outEdit->setText(dir);
    }
}

void IconProcessor::showResult(const CheckList& list)
{
    QString html = QStringLiteral("<div style='font-family:Microsoft YaHei;font-size:13px;'>");
    for (const CheckItem& item : list) {
        const QString badge = item.level == CheckLevel::Error
            ? QStringLiteral("失败")
            : (item.level == CheckLevel::Warning ? QStringLiteral("注意") : QStringLiteral("完成"));
        html += QStringLiteral(
                    "<p style='margin:5px 0;'>"
                    "<span style='background-color:%1;color:#ffffff;font-weight:700;'>&nbsp;%2&nbsp;</span>"
                    "&nbsp;<span style='color:#3b4557;'>%3</span></p>")
                    .arg(levelColor(item.level), badge, item.text.toHtmlEscaped());
    }
    html += QStringLiteral("</div>");
    m_result->setHtml(html);
}

void IconProcessor::generate()
{
    CheckList report;
    const QString srcPath = m_srcEdit->text().trimmed();
    if (srcPath.isEmpty()) {
        report << errItem(QStringLiteral("请先选择源图片"));
        showResult(report);
        return;
    }

    QImage source(srcPath);
    if (source.isNull()) {
        const QString reason = unreadableReason(srcPath);
        report << errItem(QStringLiteral("无法读取图片：%1（%2）").arg(srcPath, reason));
        showResult(report);
        emit logMessage(QStringLiteral("图标处理失败：无法读取图片 %1（%2）").arg(srcPath, reason));
        return;
    }
    // 生成时以实际读到的源图刷新预览，避免预览仍是旧图（如源文件被同名替换）
    updatePreview(source);

    // 源图低于 256 px 时必然被放大，边缘会发虚：与体积校验并列给黄色提醒（不阻断）
    if (source.width() < 256 || source.height() < 256) {
        report << warnItem(QStringLiteral("源图仅 %1×%2，放大到 256 会失真，建议使用 ≥256×256 的图")
                               .arg(source.width())
                               .arg(source.height()));
    }

    QString outDir = m_outEdit->text().trimmed();
    if (outDir.isEmpty()) {
        outDir = m_projectDir;
    }
    if (outDir.isEmpty()) {
        outDir = QDir::currentPath();
    }
    if (!QDir().mkpath(outDir)) {
        report << errItem(QStringLiteral("无法创建输出目录：%1").arg(outDir));
        showResult(report);
        return;
    }

    // 输出目录恰好是项目根目录时（默认就是），生成会直接覆盖项目图标：
    // 与“复制到项目根目录”走同一套覆盖确认 + 备份，避免绕过保护
    QStringList existingInProject;
    if (!m_projectDir.isEmpty()
        && QDir::cleanPath(QDir(outDir).absolutePath())
            == QDir::cleanPath(QDir(m_projectDir).absolutePath())) {
        for (const IconTarget& target : kTargets) {
            const QString path = QDir(outDir).filePath(QString::fromLatin1(target.name));
            if (QFileInfo::exists(path)) {
                existingInProject << QString::fromLatin1(target.name);
            }
        }
    }
    if (!existingInProject.isEmpty()) {
        QMessageBox box(QMessageBox::Question, QStringLiteral("覆盖确认"),
                        QStringLiteral("生成会覆盖项目根目录已有的：%1\n是否继续？"
                                       "原图标会备份为 .bak.<时间戳>")
                            .arg(existingInProject.join(QStringLiteral("、"))),
                        QMessageBox::Yes | QMessageBox::No, this);
        box.button(QMessageBox::Yes)->setText(QStringLiteral("是"));
        box.button(QMessageBox::No)->setText(QStringLiteral("否"));
        box.setDefaultButton(QMessageBox::No);
        if (box.exec() != QMessageBox::Yes) {
            CheckList cancelled;
            cancelled << warnItem(QStringLiteral("已取消生成，未改动项目根目录图标"));
            showResult(cancelled);
            emit logMessage(QStringLiteral("已取消图标生成（避免覆盖项目图标）"));
            return;
        }
        const QString stamp =
            QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss"));
        QStringList removedBackups;
        for (const QString& name : existingInProject) {
            const QString path = QDir(outDir).filePath(name);
            const QString backup = path + QStringLiteral(".bak.") + stamp;
            if (QFile::exists(backup)) {
                QFile::remove(backup);
            }
            if (QFile::rename(path, backup)) {
                emit logMessage(QStringLiteral("已备份原图标 %1 → %2").arg(name, backup));
                removedBackups << IconProcessor::pruneBackups(outDir, name, 3);
            } else {
                emit logMessage(QStringLiteral("无法备份原图标 %1（继续覆盖）").arg(name));
            }
        }
        if (!removedBackups.isEmpty()) {
            emit logMessage(QStringLiteral("已清理 %1 个旧备份：%2（每个图标保留最近 3 个）")
                                .arg(removedBackups.size())
                                .arg(removedBackups.join(QStringLiteral("、"))));
        }
    }

    // 建议处理为 sRGB 色彩空间
    QImage base = source.convertToFormat(QImage::Format_ARGB32);
    const QColorSpace srgb = QColorSpace::SRgb;
    if (srgb.isValid()) {
        base.convertToColorSpace(srgb);
    }

    bool allOk = true;
    for (const IconTarget& target : kTargets) {
        // 等比缩放后居中放到透明画布，保证输出恰好为 target x target
        const QImage scaled = base.scaled(target.size, target.size, Qt::KeepAspectRatio,
                                          Qt::SmoothTransformation);
        QImage canvas(target.size, target.size, QImage::Format_ARGB32);
        canvas.fill(Qt::transparent);
        QPainter painter(&canvas);
        painter.drawImage((target.size - scaled.width()) / 2,
                          (target.size - scaled.height()) / 2, scaled);
        painter.end();

        const QString outPath = QDir(outDir).filePath(QString::fromLatin1(target.name));
        if (!canvas.save(outPath, "PNG")) {
            report << errItem(QStringLiteral("写入失败：%1").arg(outPath));
            allOk = false;
            continue;
        }

        QFileInfo info(outPath);
        QImageReader reader(outPath);
        const QByteArray format = reader.format();
        const QSize realSize = reader.size();
        const qint64 bytes = info.size();

        if (format.toLower() != "png") {
            report << errItem(QStringLiteral("%1 格式不是 PNG（实际 %2）")
                                  .arg(QString::fromLatin1(target.name), QString::fromLatin1(format)));
            allOk = false;
        } else if (realSize != QSize(target.size, target.size)) {
            report << errItem(QStringLiteral("%1 尺寸异常：%2x%3")
                                  .arg(QString::fromLatin1(target.name))
                                  .arg(realSize.width())
                                  .arg(realSize.height()));
            allOk = false;
        } else if (bytes > kMaxIconBytes) {
            report << errItem(QStringLiteral("%1 体积 %2 KB 超过 1024 KB 上限")
                                  .arg(QString::fromLatin1(target.name))
                                  .arg(bytes / 1024.0, 0, 'f', 1));
            allOk = false;
        } else {
            report << okItem(QStringLiteral("%1：%2x%3 PNG，%4 KB（≤1024 KB），sRGB → %5")
                                 .arg(QString::fromLatin1(target.name))
                                 .arg(target.size)
                                 .arg(target.size)
                                 .arg(bytes / 1024.0, 0, 'f', 1)
                                 .arg(outPath));
        }
    }

    m_hasGenerated = allOk;
    m_generatedDir = outDir;
    m_copyBtn->setEnabled(allOk && !m_projectDir.isEmpty());
    showResult(report);
    emit logMessage(allOk ? QStringLiteral("图标已生成到：%1").arg(outDir)
                          : QStringLiteral("图标生成存在问题，详见图标工具面板"));
    emit iconsChanged();
}

void IconProcessor::copyToProject()
{
    if (!m_hasGenerated || m_generatedDir.isEmpty() || m_projectDir.isEmpty()) {
        return;
    }

    QStringList existing;
    for (const IconTarget& target : kTargets) {
        const QString name = QString::fromLatin1(target.name);
        if (QFileInfo::exists(QDir(m_projectDir).filePath(name))) {
            existing << name;
        }
    }
    if (!existing.isEmpty()) {
        QMessageBox box(QMessageBox::Question, QStringLiteral("覆盖确认"),
                        QStringLiteral("项目根目录已存在：%1\n是否覆盖？原图标会备份为 .bak.<时间戳>")
                            .arg(existing.join(QStringLiteral("、"))),
                        QMessageBox::Yes | QMessageBox::No, this);
        box.button(QMessageBox::Yes)->setText(QStringLiteral("是"));
        box.button(QMessageBox::No)->setText(QStringLiteral("否"));
        box.setDefaultButton(QMessageBox::No);
        if (box.exec() != QMessageBox::Yes) {
            emit logMessage(QStringLiteral("已取消复制图标到项目根目录"));
            return;
        }
    }

    const QString backupStamp =
        QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss"));
    bool allOk = true;
    QStringList removedBackups;
    for (const IconTarget& target : kTargets) {
        const QString name = QString::fromLatin1(target.name);
        const QString src = QDir(m_generatedDir).filePath(name);
        const QString dst = QDir(m_projectDir).filePath(name);
        if (QFileInfo::exists(dst)) {
            // 覆盖前先备份原图标，避免旧图标不可恢复
            const QString backup = dst + QStringLiteral(".bak.") + backupStamp;
            if (QFile::exists(backup)) {
                QFile::remove(backup);
            }
            if (!QFile::rename(dst, backup)) {
                emit logMessage(QStringLiteral("复制失败：无法备份原图标 %1").arg(dst));
                allOk = false;
                continue;
            }
            emit logMessage(QStringLiteral("已备份原图标 %1 → %2").arg(name, backup));
            removedBackups << IconProcessor::pruneBackups(m_projectDir, name, 3);
        }
        if (!QFile::copy(src, dst)) {
            emit logMessage(QStringLiteral("复制失败：%1 → %2").arg(src, dst));
            allOk = false;
            continue;
        }
        emit logMessage(QStringLiteral("已复制 %1 → %2").arg(name, dst));
    }
    if (!removedBackups.isEmpty()) {
        emit logMessage(QStringLiteral("已清理 %1 个旧备份：%2（每个图标保留最近 3 个）")
                            .arg(removedBackups.size())
                            .arg(removedBackups.join(QStringLiteral("、"))));
    }

    if (allOk) {
        emit iconsChanged();
    }
}

CheckList IconProcessor::checkEntryIcons(const QString& projectDir, const QString& uiDir)
{
    CheckList list;
    if (projectDir.isEmpty() || uiDir.isEmpty()) {
        return list;
    }
    const QString imagesDir = QDir(projectDir).filePath(QStringLiteral("app/%1/images").arg(uiDir));
    const QStringList names = {QStringLiteral("icon_64.png"), QStringLiteral("icon_256.png")};
    QStringList missing;
    for (const QString& name : names) {
        const QString path = QDir(imagesDir).filePath(name);
        if (!QFileInfo::exists(path)) {
            missing << QStringLiteral("app/%1/images/%2").arg(uiDir, name);
        }
    }
    if (missing.isEmpty()) {
        list << okItem(QStringLiteral("入口图标齐全：app/%1/images/icon_64.png、icon_256.png").arg(uiDir));
    } else {
        list << warnItem(QStringLiteral("入口图标可能缺失，桌面显示异常：缺少 %1")
                             .arg(missing.join(QStringLiteral("、"))));
    }
    return list;
}