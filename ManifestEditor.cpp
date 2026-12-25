#include "ManifestEditor.h"

#include <QBuffer>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QIcon>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QStringDecoder>
#include <QTextStream>
#include <QVBoxLayout>

#include <string>

#ifdef Q_OS_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace {
// 兼容老编码清单（GBK/GB18030）。这套 Qt 未编译 ICU，QStringDecoder("GB18030") 不可用，
// 因此 Windows 下直接用系统 API 以代码页 936 解码
QString decodeLegacy(const QByteArray& bytes)
{
    if (bytes.isEmpty()) {
        return QString();
    }
#ifdef Q_OS_WIN
    const int wideLength =
        MultiByteToWideChar(936, 0, bytes.constData(), bytes.size(), nullptr, 0);
    if (wideLength > 0) {
        std::wstring buffer(static_cast<size_t>(wideLength), L'\0');
        MultiByteToWideChar(936, 0, bytes.constData(), bytes.size(), buffer.data(), wideLength);
        return QString::fromWCharArray(buffer.data(), wideLength);
    }
#endif
    return QStringDecoder(QStringConverter::System).decode(bytes);
}

const QStringList kEditableKeys = {
    QStringLiteral("appname"),
    QStringLiteral("version"),
    QStringLiteral("display_name"),
    QStringLiteral("desc"),
    QStringLiteral("source"),
    QStringLiteral("platform"),
    QStringLiteral("desktop_uidir"),
    QStringLiteral("desktop_applaunchname"),
    QStringLiteral("service_port"),
    QStringLiteral("checkport")
};

const QStringList kRequiredKeys = {
    QStringLiteral("appname"),
    QStringLiteral("version"),
    QStringLiteral("display_name"),
    QStringLiteral("desc"),
    QStringLiteral("source")
};
} // namespace

QStringList ManifestEditor::knownKeys()
{
    return kEditableKeys;
}

ManifestEditor::ManifestEditor(QWidget* parent)
    : QWidget(parent)
{
    buildUi();
}

bool ManifestEditor::eventFilter(QObject* watched, QEvent* event)
{
    // 下拉框未聚焦时忽略滚轮，防止滚动页面误改 platform / checkport
    if (event->type() == QEvent::Wheel) {
        auto* widget = qobject_cast<QWidget*>(watched);
        if (widget && !widget->hasFocus()) {
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void ManifestEditor::buildUi()
{
    auto* root = new QVBoxLayout(this);

    root->setSpacing(10);

    m_fileLabel = new QLabel(QStringLiteral("尚未加载 manifest"), this);
    m_fileLabel->setObjectName(QStringLiteral("hintLabel"));
    root->addWidget(m_fileLabel);

    // 保存/重新载入放在页面顶部：窗口再矮也能直接看到并操作，
    // 不受下方字段区滚动影响（避免"保存按钮滚不进视野"）
    auto* saveRow = new QHBoxLayout;
    auto* saveBtn = new QPushButton(QStringLiteral("保存 manifest"), this);
    saveBtn->setProperty("role", QStringLiteral("primary"));
    saveBtn->setIcon(QIcon(QStringLiteral(":/icons/save.svg")));
    auto* reloadBtn = new QPushButton(QStringLiteral("重新载入"), this);
    reloadBtn->setIcon(QIcon(QStringLiteral(":/icons/refresh.svg")));
    auto* hint = new QLabel(QStringLiteral("必填字段标 *；未知字段与注释不会被删除。"), this);
    hint->setObjectName(QStringLiteral("hintLabel"));
    saveRow->addWidget(saveBtn);
    saveRow->addWidget(reloadBtn);
    saveRow->addWidget(hint, 1);
    root->addLayout(saveRow);

    auto* formBox = new QGroupBox(QStringLiteral("manifest 字段（key=value 纯文本）"), this);
    auto* form = new QFormLayout(formBox);
    // QFormLayout 默认按字段名推导列宽；这里显式限制两列并让输入框可横向伸展，
    // 保证 Tab 内可用高度被压缩时输入框仍保持最小可点击高度，不会整片塌成 0 高
    form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
    form->setRowWrapPolicy(QFormLayout::DontWrapRows);
    form->setLabelAlignment(Qt::AlignRight | Qt::AlignVCenter);
    form->setHorizontalSpacing(12);
    form->setVerticalSpacing(8);

    const auto makeEdit = [formBox](QLineEdit* edit) {
        edit->setMinimumHeight(30);
        edit->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        return edit;
    };
    const auto makeCombo = [formBox](QComboBox* combo) {
        combo->setMinimumHeight(30);
        combo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        return combo;
    };

    m_appname = makeEdit(new QLineEdit(formBox));
    m_appname->setPlaceholderText(QStringLiteral("应用唯一标识，例如 myapp"));
    form->addRow(QStringLiteral("appname *"), m_appname);

    m_version = makeEdit(new QLineEdit(formBox));
    m_version->setPlaceholderText(QStringLiteral("例如 1.0.0"));
    form->addRow(QStringLiteral("version *"), m_version);

    m_displayName = makeEdit(new QLineEdit(formBox));
    m_displayName->setPlaceholderText(QStringLiteral("应用显示名称"));
    form->addRow(QStringLiteral("display_name *"), m_displayName);

    m_desc = makeEdit(new QLineEdit(formBox));
    m_desc->setPlaceholderText(QStringLiteral("应用简介"));
    form->addRow(QStringLiteral("desc *"), m_desc);

    m_source = makeEdit(new QLineEdit(QStringLiteral("thirdparty"), formBox));
    m_source->setReadOnly(true);
    m_source->setStyleSheet(QStringLiteral("background:#f0f0f0;color:#333;"));
    form->addRow(QStringLiteral("source *（固定）"), m_source);

    m_platform = makeCombo(new QComboBox(formBox));
    m_platform->addItems({QStringLiteral("x86"), QStringLiteral("arm"), QStringLiteral("all")});
    form->addRow(QStringLiteral("platform"), m_platform);

    m_desktopUiDir = makeEdit(new QLineEdit(formBox));
    m_desktopUiDir->setPlaceholderText(QStringLiteral("可留空；填写后需存在 app/{desktop_uidir}/"));
    form->addRow(QStringLiteral("desktop_uidir"), m_desktopUiDir);

    m_desktopAppLaunchName = makeEdit(new QLineEdit(formBox));
    form->addRow(QStringLiteral("desktop_applaunchname"), m_desktopAppLaunchName);

    m_servicePort = makeEdit(new QLineEdit(formBox));
    m_servicePort->setPlaceholderText(QStringLiteral("可留空；留空时建议 checkport=false"));
    form->addRow(QStringLiteral("service_port"), m_servicePort);

    m_checkPort = makeCombo(new QComboBox(formBox));
    m_checkPort->addItems({QString(), QStringLiteral("true"), QStringLiteral("false")});
    m_checkPort->setItemText(0, QStringLiteral("（未设置）"));
    form->addRow(QStringLiteral("checkport"), m_checkPort);

    // 滚轮误触保护：下拉框未聚焦时吞掉滚轮，避免滚动表单时把 platform/checkport 改掉
    m_platform->installEventFilter(this);
    m_checkPort->installEventFilter(this);

    // 放进滚动区：Tab 可用高度不足时改为滚动，而不是把内部控件压成 0 高
    auto* formScroll = new QScrollArea(this);
    formScroll->setWidgetResizable(true);
    formScroll->setFrameShape(QFrame::NoFrame);
    formScroll->setMinimumHeight(200); // 保证字段区始终有可填写的可视高度
    formScroll->setWidget(formBox);
    root->addWidget(formScroll, 1);

    auto* unknownBox = new QGroupBox(QStringLiteral("其他字段（只读，保存时原样写回）"), this);
    auto* unknownLayout = new QVBoxLayout(unknownBox);
    m_unknownView = new QPlainTextEdit(unknownBox);
    m_unknownView->setObjectName(QStringLiteral("unknownFields"));
    m_unknownView->setReadOnly(true);
    m_unknownView->setMaximumHeight(90);
    unknownLayout->addWidget(m_unknownView);
    root->addWidget(unknownBox);

    const auto notify = [this]() {
        if (!m_filling) {
            m_dirty = true;
            emit edited();
        }
    };
    for (QLineEdit* edit : {m_appname, m_version, m_displayName, m_desc, m_desktopUiDir,
                            m_desktopAppLaunchName, m_servicePort}) {
        connect(edit, &QLineEdit::textChanged, this, notify);
    }
    connect(m_platform, &QComboBox::currentIndexChanged, this, notify);
    connect(m_checkPort, &QComboBox::currentIndexChanged, this, notify);

    connect(reloadBtn, &QPushButton::clicked, this, [this]() {
        if (m_dirty) {
            QMessageBox box(QMessageBox::Question, QStringLiteral("重新载入"),
                            QStringLiteral("当前有未保存的修改，重新载入会丢弃它们。继续？"),
                            QMessageBox::Yes | QMessageBox::No, this);
            box.button(QMessageBox::Yes)->setText(QStringLiteral("是"));
            box.button(QMessageBox::No)->setText(QStringLiteral("否"));
            box.setDefaultButton(QMessageBox::No);
            if (box.exec() != QMessageBox::Yes) {
                return;
            }
        }
        QString error;
        if (!reload(&error)) {
            m_fileLabel->setText(QStringLiteral("重新载入失败：%1").arg(error));
            m_fileLabel->setStyleSheet(QStringLiteral("color:#d32f2f;"));
            return;
        }
        m_fileLabel->setText(QStringLiteral("已重新载入：%1").arg(m_path));
        m_fileLabel->setStyleSheet(QStringLiteral("color:#2e7d32;"));
        emit edited();
    });

    connect(saveBtn, &QPushButton::clicked, this, [this]() {
        QString error;
        if (!save(&error)) {
            m_fileLabel->setText(QStringLiteral("保存失败：%1").arg(error));
            m_fileLabel->setStyleSheet(QStringLiteral("color:#d32f2f;"));
        } else {
            m_fileLabel->setText(QStringLiteral("已保存：%1").arg(m_path));
            m_fileLabel->setStyleSheet(QStringLiteral("color:#2e7d32;"));
            emit edited();
        }
    });
}

void ManifestEditor::parseLines(const QStringList& lines)
{
    m_lines = lines;
    m_lineIndex.clear();
    m_values.clear();

    for (int i = 0; i < lines.size(); ++i) {
        const QString line = lines.at(i);
        const QString trimmed = line.trimmed();
        if (trimmed.isEmpty() || trimmed.startsWith(QLatin1Char('#'))) {
            continue;
        }
        const int eq = trimmed.indexOf(QLatin1Char('='));
        if (eq <= 0) {
            continue;
        }
        const QString key = trimmed.left(eq).trimmed();
        const QString val = trimmed.mid(eq + 1).trimmed();
        if (!m_lineIndex.contains(key)) {
            m_lineIndex.insert(key, i);
            m_values.insert(key, val);
        }
    }
}

bool ManifestEditor::load(const QString& filePath, QString* error)
{
    QFile file(filePath);
    if (!file.exists()) {
        if (error) {
            *error = QStringLiteral("文件不存在：%1").arg(filePath);
        }
        clear();
        return false;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        if (error) {
            *error = QStringLiteral("无法读取：%1").arg(file.errorString());
        }
        clear();
        return false;
    }
    // 读取原始字节，识别并剥离 UTF-8 BOM，保存时再写回
    QByteArray raw = file.readAll();
    file.close();
    m_hasBom = raw.startsWith("\xEF\xBB\xBF");
    if (m_hasBom) {
        raw.remove(0, 3);
    }

    // 先按严格 UTF-8 解码；失败说明是老编码（GBK/GB18030），回退解码，
    // 否则非法字节会被替换成 U+FFFD，保存时把乱码写回导致原文不可逆损坏
    QStringDecoder utf8Decoder(QStringDecoder::Utf8);
    QString content = utf8Decoder.decode(raw);
    if (utf8Decoder.hasError()) {
        content = decodeLegacy(raw);
        m_sourceWasUtf8 = false;
    } else {
        m_sourceWasUtf8 = true;
    }

    QStringList lines;
    if (!content.isEmpty()) {
        if (content.endsWith(QLatin1Char('\n'))) {
            content.chop(1);
        }
        lines = content.split(QLatin1Char('\n'));
        for (QString& line : lines) {
            if (line.endsWith(QLatin1Char('\r'))) {
                line.chop(1);
            }
        }
    }

    m_path = filePath;
    m_loaded = true;
    parseLines(lines);
    m_originalPlatform = m_values.value(QStringLiteral("platform"));
    fillWidgets();
    m_dirty = false;
    const QFileInfo loadedInfo(filePath);
    m_loadedMtime = loadedInfo.lastModified();
    m_loadedSize = loadedInfo.size();

    if (m_sourceWasUtf8) {
        m_fileLabel->setText(QStringLiteral("已加载：%1").arg(filePath));
        m_fileLabel->setStyleSheet(QStringLiteral("color:#555;"));
    } else {
        m_fileLabel->setText(QStringLiteral(
            "已加载：%1　⚠ 该文件不是 UTF-8（已按 GB18030 显示），保存会转为 UTF-8 并先备份原文件")
                                 .arg(filePath));
        m_fileLabel->setStyleSheet(QStringLiteral("color:#b26a00;"));
    }
    return true;
}

void ManifestEditor::fillWidgets()
{
    m_filling = true;
    m_appname->setText(m_values.value(QStringLiteral("appname")));
    m_version->setText(m_values.value(QStringLiteral("version")));
    m_displayName->setText(m_values.value(QStringLiteral("display_name")));
    m_desc->setText(m_values.value(QStringLiteral("desc")));
    m_source->setText(QStringLiteral("thirdparty"));
    m_desktopUiDir->setText(m_values.value(QStringLiteral("desktop_uidir")));
    m_desktopAppLaunchName->setText(m_values.value(QStringLiteral("desktop_applaunchname")));
    m_servicePort->setText(m_values.value(QStringLiteral("service_port")));

    const QString platform = m_values.value(QStringLiteral("platform"));
    const int platformIdx = m_platform->findText(platform);
    m_platform->setCurrentIndex(platformIdx); // 非法值时保持未选中，保存时写回原值

    const QString checkPort = m_values.value(QStringLiteral("checkport"));
    if (checkPort == QLatin1String("true")) {
        m_checkPort->setCurrentIndex(1);
    } else if (checkPort == QLatin1String("false")) {
        m_checkPort->setCurrentIndex(2);
    } else {
        m_checkPort->setCurrentIndex(0);
    }

    // 只读区展示所有“非可编辑键”的原始行：注释、无等号行、未知 key=value 都列出，
    // 让人一眼看到它们会被原样保留，而不是以为保存后丢了
    QStringList others;
    for (const QString& line : m_lines) {
        const QString trimmed = line.trimmed();
        if (trimmed.isEmpty()) {
            continue;
        }
        const int eq = trimmed.indexOf(QLatin1Char('='));
        if (eq >= 0) {
            const QString key = trimmed.left(eq).trimmed();
            if (kEditableKeys.contains(key)) {
                continue;
            }
        }
        others << line;
    }
    m_unknownView->setPlainText(others.isEmpty() ? QStringLiteral("（无其他字段）")
                                                 : others.join(QLatin1Char('\n')));
    m_filling = false;
}

QString ManifestEditor::widgetValue(const QString& key) const
{
    if (key == QLatin1String("appname")) {
        return m_appname->text().trimmed();
    }
    if (key == QLatin1String("version")) {
        return m_version->text().trimmed();
    }
    if (key == QLatin1String("display_name")) {
        return m_displayName->text().trimmed();
    }
    if (key == QLatin1String("desc")) {
        return m_desc->text().trimmed();
    }
    if (key == QLatin1String("source")) {
        return QStringLiteral("thirdparty");
    }
    if (key == QLatin1String("platform")) {
        return m_platform->currentIndex() >= 0 ? m_platform->currentText() : m_originalPlatform;
    }
    if (key == QLatin1String("desktop_uidir")) {
        return m_desktopUiDir->text().trimmed();
    }
    if (key == QLatin1String("desktop_applaunchname")) {
        return m_desktopAppLaunchName->text().trimmed();
    }
    if (key == QLatin1String("service_port")) {
        return m_servicePort->text().trimmed();
    }
    if (key == QLatin1String("checkport")) {
        return m_checkPort->currentIndex() <= 0 ? QString() : m_checkPort->currentText();
    }
    return QString();
}

QString ManifestEditor::value(const QString& key) const
{
    if (!m_loaded) {
        return QString();
    }
    if (kEditableKeys.contains(key)) {
        return widgetValue(key);
    }
    return m_values.value(key);
}

QStringList ManifestEditor::unknownKeys() const
{
    QStringList keys;
    for (auto it = m_values.constBegin(); it != m_values.constEnd(); ++it) {
        if (!kEditableKeys.contains(it.key())) {
            keys << it.key();
        }
    }
    return keys;
}

CheckList ManifestEditor::validate() const
{
    CheckList list;
    if (!m_loaded) {
        list << errItem(QStringLiteral("manifest 未加载或不存在，无法校验必填字段"));
        return list;
    }

    // 非 UTF-8 清单：fnpack 解析行为不可预期，且界面显示的是转码后的文本，
    // 先让用户保存转成 UTF-8（会备份原文件）再打包
    if (!m_sourceWasUtf8) {
        list << errItem(QStringLiteral(
            "manifest 不是 UTF-8 编码（当前按 GB18030 显示）：请到“Manifest 编辑”页点击"
            "“保存 manifest”转为 UTF-8（会先备份原文件）后再打包"));
    }

    for (const QString& key : kRequiredKeys) {
        if (widgetValue(key).isEmpty()) {
            list << errItem(QStringLiteral("manifest 必填字段为空：%1").arg(key));
        }
    }

    const QString platform = m_values.value(QStringLiteral("platform"));
    if (m_platform->currentIndex() < 0 && !platform.isEmpty()) {
        list << warnItem(QStringLiteral("platform 当前值“%1”不在 x86 / arm / all 范围内，请重新选择")
                             .arg(platform));
    }

    const QString uiDir = widgetValue(QStringLiteral("desktop_uidir"));
    const QString launchName = widgetValue(QStringLiteral("desktop_applaunchname"));
    if (!uiDir.isEmpty() && launchName.isEmpty()) {
        list << warnItem(QStringLiteral("已声明 desktop_uidir，但 desktop_applaunchname 为空"));
    }

    const QString port = widgetValue(QStringLiteral("service_port"));
    const QString checkPort = widgetValue(QStringLiteral("checkport"));
    if (port.isEmpty() && checkPort != QLatin1String("false")) {
        list << warnItem(QStringLiteral("service_port 为空且 checkport 未显式设为 false"));
    }

    if (list.isEmpty()) {
        list << okItem(QStringLiteral("manifest 必填字段与语义检查通过"));
    }
    return list;
}

bool ManifestEditor::save(QString* error)
{
    if (!m_loaded) {
        if (error) {
            *error = QStringLiteral("尚未加载 manifest");
        }
        return false;
    }

    // 磁盘文件在加载后被外部改过：拒绝静默覆盖，交由用户决定重新载入还是放弃保存
    if (externalModified()) {
        if (error) {
            *error = QStringLiteral(
                "manifest 已被外部修改（文件时间/大小变化），已拒绝保存以免覆盖外部改动；"
                "请点击“重新载入”后再编辑");
        }
        return false;
    }

    // 必填字段校验：为空则直接拒绝保存并高亮空字段，避免写出残缺 manifest
    const auto editForKey = [this](const QString& key) -> QLineEdit* {
        if (key == QLatin1String("appname")) return m_appname;
        if (key == QLatin1String("version")) return m_version;
        if (key == QLatin1String("display_name")) return m_displayName;
        if (key == QLatin1String("desc")) return m_desc;
        if (key == QLatin1String("source")) return m_source;
        return nullptr;
    };
    QStringList missing;
    for (const QString& key : kRequiredKeys) {
        QLineEdit* edit = editForKey(key);
        if (edit) {
            edit->setStyleSheet(QString());
        }
        if (widgetValue(key).isEmpty()) {
            missing << key;
            if (edit) {
                edit->setStyleSheet(QStringLiteral("border:1px solid #e53935;"));
            }
        }
    }
    if (!missing.isEmpty()) {
        if (error) {
            *error = QStringLiteral("必填字段不能为空：%1").arg(missing.join(QStringLiteral("、")));
        }
        return false;
    }

    QStringList out = m_lines;
    for (const QString& key : kEditableKeys) {
        const QString val = widgetValue(key);
        if (m_lineIndex.contains(key)) {
            out[m_lineIndex.value(key)] = QStringLiteral("%1=%2").arg(key, val);
        } else if (!val.isEmpty() || key == QLatin1String("source")) {
            out << QStringLiteral("%1=%2").arg(key, val);
        }
    }

    // 非 UTF-8 源文件在转为 UTF-8 前先备份原始字节，万一转换有问题可回退
    if (!m_sourceWasUtf8) {
        const QString backup = m_path + QStringLiteral(".bak.")
            + QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss"));
        if (QFile::exists(backup)) {
            QFile::remove(backup);
        }
        QFile::copy(m_path, backup);
        // 只保留最近 3 个备份，避免无限累积
        const QFileInfo manifestInfo(m_path);
        QDir manifestDir = manifestInfo.absoluteDir();
        const QStringList backups =
            manifestDir.entryList({manifestInfo.fileName() + QStringLiteral(".bak.*")},
                                  QDir::Files, QDir::Name);
        for (int i = 0; i < backups.size() - 3; ++i) {
            manifestDir.remove(backups.at(i));
        }
    }

    QFile file(m_path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate)) {
        if (error) {
            *error = QStringLiteral("无法写入：%1").arg(file.errorString());
        }
        return false;
    }
    QTextStream stream(&file);
    if (m_hasBom) {
        stream << QChar(0xFEFF); // 原文带 BOM：写回，保持字节级一致
    }
    stream << out.join(QLatin1Char('\n'));
    stream << QLatin1Char('\n');
    stream.flush();
    file.close();

    m_sourceWasUtf8 = true; // 已按 UTF-8 写出
    parseLines(out);
    m_originalPlatform = m_values.value(QStringLiteral("platform"));
    // 保存成功后刷新基准，后续外部修改检测以本次写入为准
    const QFileInfo savedInfo(m_path);
    m_loadedMtime = savedInfo.lastModified();
    m_loadedSize = savedInfo.size();
    m_dirty = false;
    emit saved(m_path);
    return true;
}

bool ManifestEditor::externalModified() const
{
    if (!m_loaded || m_path.isEmpty()) {
        return false;
    }
    const QFileInfo info(m_path);
    if (!info.exists()) {
        return true; // 文件被删除/改名也算外部改动
    }
    return info.lastModified() != m_loadedMtime || info.size() != m_loadedSize;
}

bool ManifestEditor::reload(QString* error)
{
    if (m_path.isEmpty()) {
        if (error) {
            *error = QStringLiteral("尚未加载 manifest");
        }
        return false;
    }
    return load(m_path, error);
}

void ManifestEditor::clear()
{
    m_loaded = false;
    m_path.clear();
    m_hasBom = false;
    m_lines.clear();
    m_lineIndex.clear();
    m_values.clear();
    m_originalPlatform.clear();

    m_filling = true;
    m_appname->clear();
    m_version->clear();
    m_displayName->clear();
    m_desc->clear();
    m_desktopUiDir->clear();
    m_desktopAppLaunchName->clear();
    m_servicePort->clear();
    m_platform->setCurrentIndex(0);
    m_checkPort->setCurrentIndex(0);
    m_unknownView->setPlainText(QStringLiteral("（尚未加载）"));
    m_filling = false;

    m_fileLabel->setText(QStringLiteral("尚未加载 manifest"));
    m_fileLabel->setStyleSheet(QStringLiteral("color:#555;"));
}