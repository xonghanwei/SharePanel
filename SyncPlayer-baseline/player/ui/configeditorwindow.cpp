#include "configeditorwindow.h"

#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QSizeGrip>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>

namespace {
constexpr int kWindowWidth = 760;
constexpr int kWindowHeight = 560;
} // namespace

ConfigEditorWindow::ConfigEditorWindow(QWidget* parent)
    : QWidget(parent, Qt::Tool | Qt::FramelessWindowHint)
{
    setObjectName(QStringLiteral("ConfigEditor"));
    setAttribute(Qt::WA_StyledBackground, true);
    setWindowTitle(QStringLiteral("配置文件编辑"));
    setStyleSheet(QStringLiteral(
        "#ConfigEditor { background: #121824; border: 1px solid rgba(255, 255, 255, 45); }"
        "#PanelTitle { color: #e6eefc; font-weight: 600; }"
        "#HintLabel { color: rgba(210, 222, 240, 150); }"
        "#ConfigEditor QPlainTextEdit { background: #0d121b; color: #dbe6f5;"
        " border: 1px solid rgba(255, 255, 255, 28); border-radius: 6px;"
        " selection-background-color: #2f6fd0; }"));

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 10, 12, 10);
    layout->setSpacing(8);

    auto* header = new QHBoxLayout();
    header->setSpacing(8);
    auto* title = new QLabel(QStringLiteral("配置文件"), this);
    title->setObjectName(QStringLiteral("PanelTitle"));
    header->addWidget(title);
    pathLabel_ = new QLabel(this);
    pathLabel_->setObjectName(QStringLiteral("HintLabel"));
    pathLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    header->addWidget(pathLabel_, 1);
    auto* closeButton = new QToolButton(this);
    closeButton->setText(QStringLiteral("×"));
    closeButton->setObjectName(QStringLiteral("ToolButton"));
    closeButton->setFocusPolicy(Qt::NoFocus);
    QObject::connect(closeButton, &QToolButton::clicked, this, &QWidget::hide);
    header->addWidget(closeButton);
    layout->addLayout(header);

    editor_ = new QPlainTextEdit(this);
    editor_->setLineWrapMode(QPlainTextEdit::NoWrap);
    editor_->setTabChangesFocus(false);
    layout->addWidget(editor_, 1);

    statusLabel_ = new QLabel(QStringLiteral("修改后点“保存”，重启播放器后生效"), this);
    statusLabel_->setObjectName(QStringLiteral("HintLabel"));
    layout->addWidget(statusLabel_);

    auto* buttons = new QHBoxLayout();
    buttons->setSpacing(8);
    auto* openFolderButton = new QPushButton(QStringLiteral("打开所在目录"), this);
    buttons->addWidget(openFolderButton);
    buttons->addStretch();
    auto* reloadButton = new QPushButton(QStringLiteral("重新载入"), this);
    buttons->addWidget(reloadButton);
    auto* saveButton = new QPushButton(QStringLiteral("保存"), this);
    saveButton->setDefault(true);
    buttons->addWidget(saveButton);
    buttons->addWidget(new QSizeGrip(this), 0, Qt::AlignBottom | Qt::AlignRight);
    layout->addLayout(buttons);

    QObject::connect(reloadButton, &QPushButton::clicked, this, &ConfigEditorWindow::load);
    QObject::connect(saveButton, &QPushButton::clicked, this, &ConfigEditorWindow::save);
    QObject::connect(openFolderButton, &QPushButton::clicked, this, [this] {
        if (path_.isEmpty()) {
            return;
        }
        QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path_).absolutePath()));
    });
}

void ConfigEditorWindow::openFor(const QString& path)
{
    path_ = path;
    pathLabel_->setText(path.isEmpty()
                            ? QStringLiteral("未找到配置文件路径")
                            : QDir::toNativeSeparators(path));
    load();

    if (!placed_) {
        resize(kWindowWidth, kWindowHeight);
        if (parentWidget() != nullptr) {
            const QRect parentRect = parentWidget()->frameGeometry();
            move(parentRect.center() - QPoint(width() / 2, height() / 2));
        }
        placed_ = true;
    }
    show();
    raise();
    activateWindow();
    editor_->setFocus();
}

void ConfigEditorWindow::load()
{
    if (path_.isEmpty()) {
        editor_->setPlainText(QString());
        statusLabel_->setText(QStringLiteral("当前实例没有配置文件，无法编辑"));
        return;
    }
    QFile file(path_);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        editor_->setPlainText(QString());
        statusLabel_->setText(QStringLiteral("读取失败：%1").arg(file.errorString()));
        return;
    }
    editor_->setPlainText(QString::fromUtf8(file.readAll()));
    statusLabel_->setText(QStringLiteral("已载入 %1").arg(QFileInfo(path_).fileName()));
}

void ConfigEditorWindow::save()
{
    if (path_.isEmpty()) {
        statusLabel_->setText(QStringLiteral("当前实例没有配置文件，无法保存"));
        return;
    }
    QSaveFile file(path_);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        statusLabel_->setText(QStringLiteral("保存失败：%1").arg(file.errorString()));
        return;
    }
    const QByteArray content = editor_->toPlainText().toUtf8();
    if (file.write(content) != content.size() || !file.commit()) {
        statusLabel_->setText(QStringLiteral("保存失败：%1").arg(file.errorString()));
        return;
    }
    statusLabel_->setText(QStringLiteral("已保存，重启播放器后生效"));
}

void ConfigEditorWindow::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        dragging_ = true;
        dragOffset_ = event->globalPos() - frameGeometry().topLeft();
    }
    QWidget::mousePressEvent(event);
}

void ConfigEditorWindow::mouseMoveEvent(QMouseEvent* event)
{
    if (dragging_ && (event->buttons() & Qt::LeftButton) != 0) {
        move(event->globalPos() - dragOffset_);
        return;
    }
    QWidget::mouseMoveEvent(event);
}

void ConfigEditorWindow::mouseReleaseEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        dragging_ = false;
    }
    QWidget::mouseReleaseEvent(event);
}
