#include "syncplayer/lighting_ui/AssetLibraryPage.h"

#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QVBoxLayout>

#include <algorithm>

#include "syncplayer/lighting_ui/LightingStudioController.h"

namespace syncplayer::lighting_ui {
namespace {

QString formatDuration(std::uint64_t durationUs)
{
    const std::uint64_t totalMs = durationUs / 1000;
    const std::uint64_t ms = totalMs % 1000;
    const std::uint64_t totalSeconds = totalMs / 1000;
    const std::uint64_t seconds = totalSeconds % 60;
    const std::uint64_t minutes = (totalSeconds / 60) % 60;
    const std::uint64_t hours = totalSeconds / 3600;
    return QStringLiteral("%1:%2:%3.%4")
        .arg(hours, 2, 10, QLatin1Char('0'))
        .arg(minutes, 2, 10, QLatin1Char('0'))
        .arg(seconds, 2, 10, QLatin1Char('0'))
        .arg(ms, 3, 10, QLatin1Char('0'));
}

QString formatSize(std::uint64_t sizeBytes)
{
    if (sizeBytes >= 1024ULL * 1024ULL) {
        return QStringLiteral("%1 MB").arg(sizeBytes / (1024.0 * 1024.0), 0, 'f', 1);
    }
    if (sizeBytes >= 1024ULL) {
        return QStringLiteral("%1 KB").arg(sizeBytes / 1024.0, 0, 'f', 1);
    }
    return QStringLiteral("%1 B").arg(sizeBytes);
}

QString formatUniverses(const std::vector<std::uint16_t>& universes)
{
    QStringList parts;
    for (const std::uint16_t universe : universes) {
        parts.append(QString::number(universe));
    }
    return parts.join(QStringLiteral(","));
}

QString conflictMessage(const lighting::LightingEntryResult& result)
{
    switch (result.status) {
    case lighting::LightingEntryStatus::MaterialTaken:
        return QStringLiteral("该素材已关联灯光「%1」（%2）。\n一个素材只能关联一条灯光记录。")
            .arg(QString::fromStdString(result.existingName),
                 QString::fromStdString(result.existingEntryId));
    case lighting::LightingEntryStatus::FileTaken:
        return QStringLiteral("该灯光文件已关联素材「%1」（%2）。\n一个灯光文件只能关联一个素材。")
            .arg(QString::fromStdString(result.existingMaterialId),
                 QString::fromStdString(result.existingEntryId));
    default:
        return QString::fromStdString(result.detail);
    }
}

} // namespace

AssetLibraryPage::AssetLibraryPage(LightingStudioController& controller, QWidget* parent)
    : QWidget(parent)
    , controller_(controller)
{
    setObjectName(QStringLiteral("LightingPage"));
    setAttribute(Qt::WA_StyledBackground, true);
    buildUi();
    connect(&controller_, &LightingStudioController::libraryChanged,
            this, [this] { reload(); });
    reload();
}

void AssetLibraryPage::buildUi()
{
    auto* layout = new QVBoxLayout(this);

    auto* header = new QHBoxLayout();
    summaryLabel_ = new QLabel(this);
    header->addWidget(summaryLabel_);
    header->addStretch(1);

    auto* refreshButton = new QPushButton(QStringLiteral("刷新"), this);
    auto* addFileButton = new QPushButton(QStringLiteral("添加灯光文件…"), this);
    auto* recordButton = new QPushButton(QStringLiteral("录制灯光…"), this);
    header->addWidget(refreshButton);
    header->addWidget(addFileButton);
    header->addWidget(recordButton);
    layout->addLayout(header);

    table_ = new QTableWidget(this);
    table_->setColumnCount(12);
    table_->setHorizontalHeaderLabels({
        QStringLiteral("文件名"),
        QStringLiteral("ID"),
        QStringLiteral("名称"),
        QStringLiteral("关联素材"),
        QStringLiteral("起播点(ms)"),
        QStringLiteral("停止点(ms)"),
        QStringLiteral("帧率"),
        QStringLiteral("域"),
        QStringLiteral("时间长度"),
        QStringLiteral("大小"),
        QStringLiteral("SHA-256"),
        QStringLiteral("状态"),
    });
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setSelectionMode(QAbstractItemView::SingleSelection);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->verticalHeader()->setVisible(false);
    table_->horizontalHeader()->setStretchLastSection(true);
    table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    layout->addWidget(table_, 1);

    auto* buttons = new QHBoxLayout();
    auto* associateButton = new QPushButton(QStringLiteral("建立关联…"), this);
    auto* editButton = new QPushButton(QStringLiteral("编辑关联…"), this);
    auto* unassociateButton = new QPushButton(QStringLiteral("解除关联"), this);
    auto* deleteButton = new QPushButton(QStringLiteral("删除文件"), this);
    auto* replayButton = new QPushButton(QStringLiteral("试演"), this);
    buttons->addWidget(associateButton);
    buttons->addWidget(editButton);
    buttons->addWidget(unassociateButton);
    buttons->addWidget(deleteButton);
    buttons->addStretch(1);
    buttons->addWidget(replayButton);
    layout->addLayout(buttons);

    connect(refreshButton, &QPushButton::clicked, this, [this] { reload(); });
    connect(addFileButton, &QPushButton::clicked, this, &AssetLibraryPage::addLightingFile);
    connect(recordButton, &QPushButton::clicked, this, &AssetLibraryPage::recordRequested);
    connect(associateButton, &QPushButton::clicked, this, &AssetLibraryPage::addAssociation);
    connect(editButton, &QPushButton::clicked, this, &AssetLibraryPage::editAssociation);
    connect(unassociateButton, &QPushButton::clicked, this, &AssetLibraryPage::removeAssociation);
    connect(deleteButton, &QPushButton::clicked, this, &AssetLibraryPage::deleteLightingFile);
    connect(replayButton, &QPushButton::clicked, this, &AssetLibraryPage::replayLighting);
    connect(table_, &QTableWidget::itemSelectionChanged,
            this, &AssetLibraryPage::onSelectionChanged);
    connect(table_, &QTableWidget::cellDoubleClicked, this,
            [this](int, int) { replayLighting(); });
}

void AssetLibraryPage::reload(const QString& selectFileName)
{
    fillTable(selectFileName);
}

void AssetLibraryPage::fillTable(const QString& selectFileName)
{
    rows_.clear();
    const QVector<lighting::LightingFileInfo> files = controller_.scanFiles();
    for (const lighting::LightingFileInfo& file : files) {
        Row row;
        row.file = file;
        if (const lighting::LightingEntry* entry =
                controller_.associationForFile(QString::fromStdString(file.fileName))) {
            row.hasEntry = true;
            row.entry = *entry;
        }
        rows_.push_back(std::move(row));
    }

    table_->setRowCount(rows_.size());
    int selectedRowIndex = -1;
    int associationCount = 0;
    for (int index = 0; index < rows_.size(); ++index) {
        const Row& row = rows_[index];
        if (row.hasEntry) {
            ++associationCount;
        }

        auto* nameItem = new QTableWidgetItem(QString::fromStdString(row.file.fileName));
        nameItem->setData(Qt::UserRole, QString::fromStdString(row.file.fileName));
        table_->setItem(index, 0, nameItem);

        table_->setItem(index, 1, new QTableWidgetItem(
            row.hasEntry ? QString::fromStdString(row.entry.entryId).left(12)
                         : QStringLiteral("-")));
        if (row.hasEntry) {
            table_->item(index, 1)->setToolTip(QString::fromStdString(row.entry.entryId));
        }

        table_->setItem(index, 2, new QTableWidgetItem(
            row.hasEntry ? QString::fromStdString(row.entry.name) : QStringLiteral("-")));
        table_->setItem(index, 3, new QTableWidgetItem(
            row.hasEntry ? QString::fromStdString(row.entry.mediaMaterialId) : QStringLiteral("-")));

        const QString fileName = QString::fromStdString(row.file.fileName);
        const qint64 pendingOffsetUs = pendingOffsetsUs_.value(fileName, 0);
        // 起止点 = 素材侧起点(entry.timecodeOffsetUs) + 帧记录区的首/末帧时间戳。
        // offset 缺失/为 0 时即退回按帧记录计算；帧解析失败才回退关联记录。
        const bool framesKnown = row.file.artrec.totalFrames > 0;
        const std::int64_t mediaOffsetUs = row.hasEntry ? row.entry.timecodeOffsetUs
                                                        : pendingOffsetUs;
        const std::int64_t startPointUs = framesKnown
            ? mediaOffsetUs + row.file.artrec.firstFrameTimestampUs
            : (row.hasEntry ? row.entry.timecodeOffsetUs : pendingOffsetUs);
        const bool startPointKnown = framesKnown || row.hasEntry || pendingOffsetUs > 0;
        table_->setItem(index, 4, new QTableWidgetItem(
            startPointKnown ? QString::number(startPointUs / 1000)
                            : QStringLiteral("-")));
        const std::int64_t stopPointUs = framesKnown
            ? mediaOffsetUs + row.file.artrec.lastFrameTimestampUs
            : (row.hasEntry
                   ? row.entry.stopPointUs
                   : startPointUs + static_cast<std::int64_t>(row.file.artrec.durationUs));
        table_->setItem(index, 5, new QTableWidgetItem(
            stopPointUs > 0 ? QString::number(stopPointUs / 1000) : QStringLiteral("-")));

        const int frameRateX100 = row.hasEntry
            ? row.entry.artrecFrameRateX100
            : static_cast<int>(row.file.artrec.frameRateX100);
        table_->setItem(index, 6, new QTableWidgetItem(
            frameRateX100 > 0 ? QString::number(frameRateX100 / 100.0, 'f', 2)
                              : QStringLiteral("-")));

        table_->setItem(index, 7, new QTableWidgetItem(
            formatUniverses(row.hasEntry ? row.entry.universes : row.file.artrec.universes)));

        const std::uint64_t durationUs = row.hasEntry
            ? row.entry.durationUs
            : row.file.artrec.durationUs;
        table_->setItem(index, 8, new QTableWidgetItem(formatDuration(durationUs)));
        table_->setItem(index, 9, new QTableWidgetItem(formatSize(row.file.sizeBytes)));

        auto* hashItem = new QTableWidgetItem(
            QString::fromStdString(row.file.sha256).left(12));
        hashItem->setToolTip(QString::fromStdString(row.file.sha256));
        table_->setItem(index, 10, hashItem);

        QString status;
        if (!row.file.valid) {
            status = QStringLiteral("文件无效");
        } else if (row.hasEntry) {
            status = QStringLiteral("已关联");
        } else if (pendingOffsetUs > 0) {
            status = QStringLiteral("未关联（待写入起播 %1 s）")
                         .arg(pendingOffsetUs / 1e6, 0, 'f', 3);
        } else {
            status = QStringLiteral("未关联");
        }
        auto* statusItem = new QTableWidgetItem(status);
        if (!row.file.valid) {
            statusItem->setForeground(Qt::red);
            statusItem->setToolTip(QString::fromStdString(row.file.detail));
        }
        table_->setItem(index, 11, statusItem);

        if (!selectFileName.isEmpty() &&
            QString::fromStdString(row.file.fileName) == selectFileName) {
            selectedRowIndex = index;
        }
    }

    summaryLabel_->setText(
        QStringLiteral("灯光库：%1 个文件，%2 条关联 · %3")
            .arg(rows_.size())
            .arg(associationCount)
            .arg(controller_.filesDirectory()));

    if (selectedRowIndex >= 0) {
        table_->selectRow(selectedRowIndex);
    }
    onSelectionChanged();
}

int AssetLibraryPage::selectedRow() const
{
    return table_->currentRow();
}

const AssetLibraryPage::Row* AssetLibraryPage::rowAt(int index) const
{
    if (index < 0 || index >= rows_.size()) {
        return nullptr;
    }
    return &rows_.at(index);
}

void AssetLibraryPage::onSelectionChanged()
{
    // 按钮始终可用；具体操作在槽内校验选中行，避免空选时误触。
}

void AssetLibraryPage::addLightingFile()
{
    const QString source = QFileDialog::getOpenFileName(
        this, QStringLiteral("选择灯光文件"), QString(),
        QStringLiteral("ArtRec 灯光文件 (*.artrec);;所有文件 (*.*)"));
    if (source.isEmpty()) {
        return;
    }
    QString targetName;
    QString detail;
    const QString target = controller_.copyIntoLibrary(source, &targetName, &detail);
    if (target.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("添加灯光文件"), detail);
        return;
    }
    emit statusMessage(QStringLiteral("已加入灯光库：%1").arg(targetName));
    reload(targetName);
}

LightingMaterialOption AssetLibraryPage::chooseMaterial(const QString& currentId,
                                                        bool* accepted)
{
    if (accepted != nullptr) {
        *accepted = false;
    }
    LightingMaterialOption result;
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("关联素材"));
    auto* layout = new QVBoxLayout(&dialog);
    auto* form = new QFormLayout();

    auto* combo = new QComboBox(&dialog);
    combo->setEditable(true);
    const auto& options = controller_.materialOptions();
    for (const LightingMaterialOption& option : options) {
        const QString label = option.displayName.isEmpty()
            ? option.materialId
            : QStringLiteral("%1 (%2)").arg(option.displayName, option.materialId);
        combo->addItem(label, option.materialId);
    }
    if (!currentId.isEmpty()) {
        const int index = combo->findData(currentId);
        if (index >= 0) {
            combo->setCurrentIndex(index);
        } else {
            combo->setEditText(currentId);
        }
    } else if (combo->count() > 0) {
        combo->setCurrentIndex(0);
    }
    form->addRow(QStringLiteral("素材"), combo);
    layout->addLayout(form);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel,
                                         &dialog);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);

    if (dialog.exec() != QDialog::Accepted) {
        return result;
    }

    const QString text = combo->currentText().trimmed();
    const int index = combo->currentIndex();
    if (index >= 0 && index < options.size() &&
        text == combo->itemText(index)) {
        result = options.at(index);
    } else if (!text.isEmpty()) {
        result.materialId = text;
        result.displayName = text;
        result.mediaKind = QStringLiteral("video");
        result.frameRateX100 = 0;
    }
    if (result.materialId.isEmpty()) {
        return result;
    }
    if (accepted != nullptr) {
        *accepted = true;
    }
    return result;
}

bool AssetLibraryPage::editAssociationDialog(const QString& fileName,
                                             const QString& defaultName,
                                             qint64 defaultOffsetMs,
                                             QString* name,
                                             qint64* offsetMs)
{
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("灯光关联 - %1").arg(fileName));
    auto* layout = new QVBoxLayout(&dialog);
    auto* form = new QFormLayout();

    auto* nameEdit = new QLineEdit(defaultName, &dialog);
    auto* offsetSpin = new QSpinBox(&dialog);
    offsetSpin->setRange(0, 24 * 60 * 60 * 1000);
    offsetSpin->setSuffix(QStringLiteral(" ms"));
    offsetSpin->setValue(static_cast<int>(std::clamp<qint64>(defaultOffsetMs, 0,
                                                             24LL * 60 * 60 * 1000)));
    form->addRow(QStringLiteral("名称"), nameEdit);
    form->addRow(QStringLiteral("时间码偏移"), offsetSpin);
    layout->addLayout(form);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel,
                                         &dialog);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);

    if (dialog.exec() != QDialog::Accepted) {
        return false;
    }
    if (name != nullptr) {
        *name = nameEdit->text().trimmed();
    }
    if (offsetMs != nullptr) {
        *offsetMs = offsetSpin->value();
    }
    return true;
}

void AssetLibraryPage::setPendingTimecodeOffset(const QString& fileName, qint64 offsetUs)
{
    if (fileName.isEmpty()) {
        return;
    }
    if (offsetUs <= 0) {
        pendingOffsetsUs_.remove(fileName);
    } else {
        pendingOffsetsUs_.insert(fileName, offsetUs);
    }
}

void AssetLibraryPage::addAssociation()
{
    const Row* row = rowAt(selectedRow());
    if (row == nullptr) {
        QMessageBox::information(this, QStringLiteral("建立关联"),
                                 QStringLiteral("请先选择一个灯光文件。"));
        return;
    }
    if (!row->file.valid) {
        QMessageBox::warning(this, QStringLiteral("建立关联"),
                             QStringLiteral("该文件不是有效的 .artrec。"));
        return;
    }
    if (row->hasEntry) {
        QMessageBox::information(this, QStringLiteral("建立关联"),
                                 QStringLiteral("该文件已有关联，请使用“编辑关联”。"));
        return;
    }

    bool accepted = false;
    const LightingMaterialOption material = chooseMaterial(QString(), &accepted);
    if (!accepted) {
        return;
    }

    const QString fileName = QString::fromStdString(row->file.fileName);
    const qint64 pendingOffsetUs = pendingOffsetsUs_.value(fileName, 0);
    const qint64 defaultOffsetMs =
        pendingOffsetUs > 0 ? (pendingOffsetUs + 500) / 1000 : 0;
    QString name = fileName;
    const int dot = name.lastIndexOf(QLatin1Char('.'));
    if (dot > 0) {
        name = name.left(dot);
    }
    qint64 offsetMs = defaultOffsetMs;
    if (!editAssociationDialog(fileName, name, defaultOffsetMs, &name, &offsetMs)) {
        return;
    }

    // 未改动时间码偏移时，保留录制时的微秒级起播点。
    qint64 offsetUs = offsetMs * 1000;
    if (pendingOffsetUs > 0 && offsetMs == defaultOffsetMs) {
        offsetUs = pendingOffsetUs;
    }

    const lighting::LightingEntryResult result = controller_.associateFile(
        fileName, name, material, offsetUs);
    if (!result.ok) {
        QMessageBox::warning(this, QStringLiteral("建立关联"), conflictMessage(result));
        return;
    }
    pendingOffsetsUs_.remove(fileName);
    emit statusMessage(QStringLiteral("已建立关联：%1").arg(QString::fromStdString(result.entry.entryId)));
    reload(fileName);
}

void AssetLibraryPage::editAssociation()
{
    const Row* row = rowAt(selectedRow());
    if (row == nullptr || !row->hasEntry) {
        QMessageBox::information(this, QStringLiteral("编辑关联"),
                                 QStringLiteral("请选择一个已关联的灯光文件。"));
        return;
    }
    QString name = QString::fromStdString(row->entry.name);
    qint64 offsetMs = row->entry.timecodeOffsetUs / 1000;
    if (!editAssociationDialog(QString::fromStdString(row->file.fileName),
                               name, offsetMs, &name, &offsetMs)) {
        return;
    }
    QString detail;
    if (!controller_.updateAssociation(QString::fromStdString(row->entry.entryId),
                                       name, offsetMs * 1000, &detail)) {
        QMessageBox::warning(this, QStringLiteral("编辑关联"), detail);
        return;
    }
    reload(QString::fromStdString(row->file.fileName));
}

void AssetLibraryPage::removeAssociation()
{
    const Row* row = rowAt(selectedRow());
    if (row == nullptr || !row->hasEntry) {
        QMessageBox::information(this, QStringLiteral("解除关联"),
                                 QStringLiteral("请选择一个已关联的灯光文件。"));
        return;
    }
    if (QMessageBox::question(this, QStringLiteral("解除关联"),
                              QStringLiteral("解除“%1”与素材“%2”的关联？\n灯光文件会保留。")
                                  .arg(QString::fromStdString(row->entry.name),
                                       QString::fromStdString(row->entry.mediaMaterialId)))
        != QMessageBox::Yes) {
        return;
    }
    QString detail;
    if (!controller_.removeAssociation(QString::fromStdString(row->entry.entryId), &detail)) {
        QMessageBox::warning(this, QStringLiteral("解除关联"), detail);
        return;
    }
    reload(QString::fromStdString(row->file.fileName));
}

void AssetLibraryPage::deleteLightingFile()
{
    const Row* row = rowAt(selectedRow());
    if (row == nullptr) {
        QMessageBox::information(this, QStringLiteral("删除文件"),
                                 QStringLiteral("请先选择一个灯光文件。"));
        return;
    }
    if (QMessageBox::question(this, QStringLiteral("删除文件"),
                              QStringLiteral("从灯光库删除“%1”？\n关联记录会一并删除，此操作不可撤销。")
                                  .arg(QString::fromStdString(row->file.fileName)))
        != QMessageBox::Yes) {
        return;
    }
    QString detail;
    if (!controller_.deleteFile(QString::fromStdString(row->file.fileName), &detail)) {
        QMessageBox::warning(this, QStringLiteral("删除文件"), detail);
        return;
    }
    reload();
}

void AssetLibraryPage::replayLighting()
{
    const Row* row = rowAt(selectedRow());
    if (row == nullptr) {
        QMessageBox::information(this, QStringLiteral("试演"),
                                 QStringLiteral("请先选择一个灯光文件。"));
        return;
    }
    emit replayRequested(QString::fromStdString(row->file.filePath));
}

} // namespace syncplayer::lighting_ui
