#include "AdminConsoleWindow.h"

#include "AccessConsoleTab.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QBrush>
#include <QColor>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialog>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSettings>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QStyle>
#include <QStyleFactory>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTabWidget>
#include <QUuid>
#include <QVariant>
#include <QVBoxLayout>

namespace {

const char* kStyleSheet = R"QSS(
QMainWindow, QDialog { background: #f1f5f9; }
QDialog#FormDialog { background: #ffffff; }
QWidget#Root { background: #f1f5f9; }
QWidget#HeaderBar { background: #0f172a; }
QLabel#AppTitle { color: #ffffff; font-size: 20px; font-weight: 700; }
QLabel#AppSubtitle { color: #94a3b8; font-size: 12px; }
QLabel#ConnectionBadge { color: #cbd5e1; background: #334155; border-radius: 12px; padding: 5px 14px; font-weight: 600; }
QLabel#ConnectionBadge[connected="true"] { color: #bbf7d0; background: #14532d; }
QFrame#Card { background: #ffffff; border: 1px solid #e2e8f0; border-radius: 12px; }
QFrame#Footer { background: #ffffff; border-top: 1px solid #e2e8f0; }
QLabel#FieldLabel { color: #64748b; font-size: 12px; font-weight: 600; }
QLabel#HintLabel { color: #64748b; font-size: 12px; }
QLabel#HintLabel[warning="true"] { color: #b45309; font-weight: 600; }
QLabel#NoteLabel { color: #64748b; font-size: 12px; }
QLabel#StatusLabel { color: #64748b; }
QLabel#EmptyState { background: #ffffff; border: 1px dashed #cbd5e1; border-radius: 10px; color: #94a3b8; font-size: 14px; }
QLabel#ErrorLabel { color: #dc2626; background: #fef2f2; border: 1px solid #fecaca; border-radius: 7px; padding: 7px 10px; }
QLabel#InfoValue { color: #1d4ed8; background: #eff6ff; border: 1px solid #bfdbfe; border-radius: 7px; padding: 7px 10px; }
QLineEdit, QComboBox, QPlainTextEdit { background: #ffffff; border: 1px solid #cbd5e1; border-radius: 7px; padding: 7px 10px; color: #0f172a; selection-background-color: #2563eb; selection-color: #ffffff; }
QLineEdit:focus, QComboBox:focus, QPlainTextEdit:focus { border: 1px solid #2563eb; }
QLineEdit:disabled, QComboBox:disabled { background: #f1f5f9; color: #94a3b8; }
QComboBox QAbstractItemView { background: #ffffff; border: 1px solid #cbd5e1; selection-background-color: #dbeafe; selection-color: #0f172a; outline: 0; padding: 4px; }
QPushButton { background: #ffffff; border: 1px solid #cbd5e1; border-radius: 7px; padding: 7px 14px; color: #334155; font-weight: 600; }
QPushButton:hover { background: #f8fafc; border-color: #94a3b8; }
QPushButton:pressed { background: #e2e8f0; }
QPushButton:disabled { background: #f1f5f9; border-color: #e2e8f0; color: #94a3b8; }
QPushButton#PrimaryButton { background: #2563eb; border: 1px solid #2563eb; color: #ffffff; padding: 8px 16px; }
QPushButton#PrimaryButton:hover { background: #1d4ed8; border-color: #1d4ed8; }
QPushButton#PrimaryButton:pressed { background: #1e40af; }
QPushButton#PrimaryButton:disabled { background: #93c5fd; border-color: #93c5fd; color: #eff6ff; }
QPushButton#DangerButton { background: #fff5f5; border: 1px solid #fecaca; color: #b91c1c; }
QPushButton#DangerButton:hover { background: #fee2e2; border-color: #fca5a5; }
QPushButton#DangerButton:disabled { background: #f8fafc; border-color: #e2e8f0; color: #cbd5e1; }
QTabWidget::pane { border: none; background: transparent; top: -1px; }
QTabBar::tab { background: transparent; color: #64748b; padding: 9px 20px; margin-right: 4px; border-bottom: 2px solid transparent; font-size: 14px; font-weight: 600; }
QTabBar::tab:selected { color: #2563eb; border-bottom: 2px solid #2563eb; }
QTabBar::tab:hover:!selected { color: #334155; }
QTableWidget#DataTable { background: #ffffff; border: 1px solid #e2e8f0; border-radius: 10px; gridline-color: transparent; alternate-background-color: #f8fafc; selection-background-color: #eff6ff; selection-color: #0f172a; outline: 0; }
QTableWidget#DataTable::item { padding: 4px 8px; border-bottom: 1px solid #f1f5f9; }
QTableWidget#DataTable::item:selected { background: #dbeafe; color: #0f172a; }
QHeaderView::section { background: #f8fafc; color: #64748b; border: none; border-bottom: 1px solid #e2e8f0; padding: 8px 10px; font-size: 12px; font-weight: 600; }
QTableCornerButton::section { background: #f8fafc; border: none; border-bottom: 1px solid #e2e8f0; }
QMessageBox { background: #ffffff; }
)QSS";

QString formatProgramTypeId(std::uint32_t id) {
    return QString::number(id).rightJustified(4, QLatin1Char('0'));
}

QLabel* makeFieldLabel(const QString& text) {
    auto* label = new QLabel(text);
    label->setObjectName(QStringLiteral("FieldLabel"));
    return label;
}

QLabel* makeNoteLabel(const QString& text) {
    auto* label = new QLabel(text);
    label->setObjectName(QStringLiteral("NoteLabel"));
    label->setWordWrap(true);
    return label;
}

QLabel* makeErrorLabel() {
    auto* label = new QLabel();
    label->setObjectName(QStringLiteral("ErrorLabel"));
    label->setWordWrap(true);
    label->hide();
    return label;
}

void setErrorText(QLabel* label, const QString& text) {
    if (!label) {
        return;
    }
    label->setText(text);
    label->setVisible(!text.isEmpty());
}

QPushButton* makeButton(const QString& text, const char* objectName,
                        Qt::CursorShape cursor = Qt::ArrowCursor) {
    auto* button = new QPushButton(text);
    if (objectName && *objectName) {
        button->setObjectName(QString::fromLatin1(objectName));
    }
    button->setCursor(cursor);
    return button;
}

QPushButton* makePrimaryButton(const QString& text) {
    return makeButton(text, "PrimaryButton", Qt::PointingHandCursor);
}

QPushButton* makeSecondaryButton(const QString& text) {
    return makeButton(text, "", Qt::PointingHandCursor);
}

QPushButton* makeDangerButton(const QString& text) {
    return makeButton(text, "DangerButton", Qt::PointingHandCursor);
}

void polishWidget(QWidget* widget) {
    if (!widget) {
        return;
    }
    widget->style()->unpolish(widget);
    widget->style()->polish(widget);
    widget->update();
}

void configureTable(QTableWidget* table, int stretchColumn) {
    table->setObjectName(QStringLiteral("DataTable"));
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setFocusPolicy(Qt::StrongFocus);
    table->setShowGrid(false);
    table->setAlternatingRowColors(true);
    table->setWordWrap(false);
    table->setTextElideMode(Qt::ElideRight);
    table->verticalHeader()->setVisible(false);
    table->verticalHeader()->setDefaultSectionSize(42);
    table->horizontalHeader()->setFixedHeight(40);
    table->horizontalHeader()->setHighlightSections(false);
    table->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    if (stretchColumn >= 0) {
        table->horizontalHeader()->setSectionResizeMode(stretchColumn, QHeaderView::Stretch);
    }
}

QString jsonValueText(const QJsonValue& value) {
    if (value.isString()) {
        return value.toString();
    }
    if (value.isDouble()) {
        return QString::number(value.toDouble());
    }
    if (value.isBool()) {
        return value.toBool() ? QStringLiteral("true") : QStringLiteral("false");
    }
    if (value.isNull() || value.isUndefined()) {
        return {};
    }
    return QString::fromUtf8(
        QJsonDocument(QJsonArray{value}).toJson(QJsonDocument::Compact));
}

QString formatAttributes(const QString& raw) {
    if (raw.trimmed().isEmpty()) {
        return {};
    }
    const QJsonDocument document = QJsonDocument::fromJson(raw.toUtf8());
    if (document.isObject()) {
        QStringList parts;
        const QJsonObject object = document.object();
        for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
            parts << it.key() + QStringLiteral("=") + jsonValueText(it.value());
        }
        if (!parts.isEmpty()) {
            return parts.join(QStringLiteral("; "));
        }
    }
    return raw;
}

bool parseAttributeLines(const QString& text, QString* outJson, QString* error) {
    QJsonObject object;
    const QStringList lines = text.split(QLatin1Char('\n'));
    for (QString line : lines) {
        line = line.trimmed();
        if (line.isEmpty()) {
            continue;
        }
        const int equals = line.indexOf(QLatin1Char('='));
        if (equals <= 0) {
            *error = QStringLiteral("属性格式应为 键=值（每行一条）：") + line;
            return false;
        }
        const QString key = line.left(equals).trimmed();
        const QString value = line.mid(equals + 1).trimmed();
        if (key.isEmpty()) {
            *error = QStringLiteral("属性键不能为空：") + line;
            return false;
        }
        object.insert(key, value);
    }
    *outJson = QString::fromUtf8(
        QJsonDocument(object).toJson(QJsonDocument::Compact));
    return true;
}

QHBoxLayout* makeDialogButtonRow(QDialog* dialog, QPushButton* primary,
                                 QPushButton* cancel) {
    auto* row = new QHBoxLayout();
    row->setSpacing(10);
    row->addStretch(1);
    cancel->setAutoDefault(false);
    primary->setDefault(true);
    row->addWidget(cancel);
    row->addWidget(primary);
    QObject::connect(cancel, &QPushButton::clicked, dialog, &QDialog::reject);
    return row;
}

} // namespace

AdminConsoleWindow::AdminConsoleWindow(QWidget* parent, const QUrl& consoleUrl)
    : QMainWindow(parent) {
    if (qApp) {
        if (QStyle* fusion = QStyleFactory::create(QStringLiteral("Fusion"))) {
            qApp->setStyle(fusion);
        }
        QFont font(QStringLiteral("Microsoft YaHei UI"));
        font.setPointSize(10);
        qApp->setFont(font);
        qApp->setStyleSheet(QString::fromUtf8(kStyleSheet));
    }
    buildUi();
    if (consoleUrl.isValid()) {
        accessConsoleTab_->setEndpoint(consoleUrl);
    }
}

AdminConsoleWindow::~AdminConsoleWindow() = default;

QString AdminConsoleWindow::statusText() const {
    return accessConsoleTab_ ? accessConsoleTab_->statusText() : QString();
}

void AdminConsoleWindow::buildUi() {
    setWindowTitle(QStringLiteral("SharePanel 接入服务器 · 超级管理员控制台"));
    resize(1160, 800);
    setMinimumSize(980, 640);

    auto* central = new QWidget(this);
    central->setObjectName(QStringLiteral("Root"));
    auto* root = new QVBoxLayout(central);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    root->addWidget(buildHeader());

    auto* body = new QWidget(central);
    auto* bodyLayout = new QVBoxLayout(body);
    bodyLayout->setContentsMargins(22, 16, 22, 14);
    bodyLayout->setSpacing(12);
    bodyLayout->addWidget(buildConnectionCard());

    accessConsoleTab_ = new AccessConsoleTab(this);
    tabs_ = new QTabWidget();
    tabs_->setDocumentMode(true);
    tabs_->addTab(accessConsoleTab_, QStringLiteral("聚合监控"));
    tabs_->addTab(buildProgramTypeTab(), QStringLiteral("程序类型"));
    tabs_->addTab(buildGroupTab(), QStringLiteral("分组管理"));
    tabs_->addTab(buildAccountTab(), QStringLiteral("客户端账号"));
    bodyLayout->addWidget(tabs_, 1);
    root->addWidget(body, 1);

    auto* footer = new QFrame(central);
    footer->setObjectName(QStringLiteral("Footer"));
    auto* footerLayout = new QHBoxLayout(footer);
    footerLayout->setContentsMargins(24, 8, 24, 8);
    statusLabel_ = new QLabel(QStringLiteral("请选择数据库并点击“连接数据库”开始"));
    statusLabel_->setObjectName(QStringLiteral("StatusLabel"));
    footerLayout->addWidget(statusLabel_, 1);
    root->addWidget(footer);

    setCentralWidget(central);

    closeDatabase();
    updateConnectionBadge();
    updateActionStates();
}

QWidget* AdminConsoleWindow::buildHeader() {
    auto* header = new QWidget(this);
    header->setObjectName(QStringLiteral("HeaderBar"));
    header->setFixedHeight(72);
    auto* layout = new QHBoxLayout(header);
    layout->setContentsMargins(24, 12, 24, 12);
    layout->setSpacing(12);

    auto* titleCol = new QVBoxLayout();
    titleCol->setSpacing(2);
    auto* title = new QLabel(QStringLiteral("SharePanel 接入服务器 · 超级管理员控制台"));
    title->setObjectName(QStringLiteral("AppTitle"));
    auto* subtitle = new QLabel(QStringLiteral("聚合监控 · 程序类型 · 分组 · 客户端账号"));
    subtitle->setObjectName(QStringLiteral("AppSubtitle"));
    titleCol->addWidget(title);
    titleCol->addWidget(subtitle);

    connectionBadge_ = new QLabel();
    connectionBadge_->setObjectName(QStringLiteral("ConnectionBadge"));
    connectionBadge_->setAlignment(Qt::AlignCenter);
    connectionBadge_->setMinimumWidth(96);

    layout->addLayout(titleCol);
    layout->addStretch(1);
    layout->addWidget(connectionBadge_, 0, Qt::AlignVCenter);
    return header;
}

QWidget* AdminConsoleWindow::buildConnectionCard() {
    auto* card = new QFrame(this);
    card->setObjectName(QStringLiteral("Card"));
    auto* cardLayout = new QVBoxLayout(card);
    cardLayout->setContentsMargins(16, 12, 16, 12);
    cardLayout->setSpacing(10);

    const QSettings settings;

    auto* topRow = new QHBoxLayout();
    topRow->setSpacing(12);
    driverCombo_ = new QComboBox();
    driverCombo_->addItem(QStringLiteral("SQLite"), QStringLiteral("sqlite"));
    driverCombo_->addItem(QStringLiteral("PostgreSQL"), QStringLiteral("postgres"));
    driverCombo_->setFixedWidth(130);
    const int savedDriver =
        driverCombo_->findData(settings.value(QStringLiteral("dbDriver"),
                                              QStringLiteral("sqlite")));
    driverCombo_->setCurrentIndex(savedDriver >= 0 ? savedDriver : 0);
    auto* driverCol = new QVBoxLayout();
    driverCol->setSpacing(4);
    driverCol->addWidget(makeFieldLabel(QStringLiteral("数据库类型")));
    driverCol->addWidget(driverCombo_);
    topRow->addLayout(driverCol);

    auto* dbStack = new QStackedWidget();

    // SQLite page.
    auto* sqlitePage = new QWidget();
    auto* sqliteCol = new QVBoxLayout(sqlitePage);
    sqliteCol->setContentsMargins(0, 0, 0, 0);
    sqliteCol->setSpacing(4);
    sqliteCol->addWidget(makeFieldLabel(QStringLiteral("SQLite 数据库文件")));
    dbPathEdit_ = new QLineEdit();
    dbPathEdit_->setText(defaultDatabasePath());
    dbPathEdit_->setPlaceholderText(QStringLiteral("选择 sharepanel SQLite 数据库文件"));
    auto* browseButton = makeSecondaryButton(QStringLiteral("浏览..."));
    auto* sqliteRow = new QHBoxLayout();
    sqliteRow->setSpacing(6);
    sqliteRow->addWidget(dbPathEdit_, 1);
    sqliteRow->addWidget(browseButton);
    sqliteCol->addLayout(sqliteRow);
    dbStack->addWidget(sqlitePage);

    // PostgreSQL page. Password is intentionally not restored from QSettings.
    auto* pgPage = new QWidget();
    auto* pgCol = new QVBoxLayout(pgPage);
    pgCol->setContentsMargins(0, 0, 0, 0);
    pgCol->setSpacing(4);
    pgCol->addWidget(makeFieldLabel(QStringLiteral("PostgreSQL 连接")));
    auto* pgRow = new QHBoxLayout();
    pgRow->setSpacing(8);
    auto addPgField = [pgRow](const QString& label, QWidget* field) {
        auto* col = new QVBoxLayout();
        col->setSpacing(2);
        col->addWidget(makeFieldLabel(label));
        col->addWidget(field);
        pgRow->addLayout(col);
    };
    pgHostEdit_ = new QLineEdit(
        settings.value(QStringLiteral("pgHost"), QStringLiteral("127.0.0.1")).toString());
    pgHostEdit_->setPlaceholderText(QStringLiteral("主机"));
    pgHostEdit_->setFixedWidth(115);
    addPgField(QStringLiteral("主机"), pgHostEdit_);
    pgPortEdit_ = new QLineEdit(
        settings.value(QStringLiteral("pgPort"), QStringLiteral("5432")).toString());
    pgPortEdit_->setPlaceholderText(QStringLiteral("5432"));
    pgPortEdit_->setFixedWidth(62);
    addPgField(QStringLiteral("端口"), pgPortEdit_);
    pgDbEdit_ = new QLineEdit(
        settings.value(QStringLiteral("pgDb"), QStringLiteral("sharepanel")).toString());
    pgDbEdit_->setPlaceholderText(QStringLiteral("数据库名"));
    pgDbEdit_->setMinimumWidth(110);
    addPgField(QStringLiteral("数据库"), pgDbEdit_);
    pgUserEdit_ = new QLineEdit(
        settings.value(QStringLiteral("pgUser"), QStringLiteral("postgres")).toString());
    pgUserEdit_->setPlaceholderText(QStringLiteral("用户"));
    pgUserEdit_->setFixedWidth(92);
    addPgField(QStringLiteral("用户"), pgUserEdit_);
    pgSslModeCombo_ = new QComboBox();
    for (const char* mode : {"prefer", "disable", "allow", "require", "verify-ca",
                             "verify-full"}) {
        pgSslModeCombo_->addItem(QString::fromLatin1(mode), QString::fromLatin1(mode));
    }
    const int savedSsl = pgSslModeCombo_->findData(
        settings.value(QStringLiteral("pgSslMode"), QStringLiteral("prefer")));
    pgSslModeCombo_->setCurrentIndex(savedSsl >= 0 ? savedSsl : 0);
    pgSslModeCombo_->setFixedWidth(104);
    addPgField(QStringLiteral("SSL 模式"), pgSslModeCombo_);
    pgPasswordEdit_ = new QLineEdit();
    pgPasswordEdit_->setPlaceholderText(QStringLiteral("留空读环境变量"));
    pgPasswordEdit_->setEchoMode(QLineEdit::Password);
    pgPasswordEdit_->setMinimumWidth(110);
    addPgField(QStringLiteral("数据库密码"), pgPasswordEdit_);
    pgCol->addLayout(pgRow);
    dbStack->addWidget(pgPage);

    const bool initialPostgres =
        driverCombo_->currentData().toString() == QLatin1String("postgres");
    dbStack->setCurrentIndex(initialPostgres ? 1 : 0);
    topRow->addWidget(dbStack, 1);
    cardLayout->addLayout(topRow);

    auto* authRow = new QHBoxLayout();
    authRow->setSpacing(12);
    accountEdit_ = new QLineEdit(QStringLiteral("admin"));
    accountEdit_->setPlaceholderText(QStringLiteral("admin"));
    accountEdit_->setFixedWidth(140);
    auto* accountCol = new QVBoxLayout();
    accountCol->setSpacing(4);
    accountCol->addWidget(makeFieldLabel(QStringLiteral("超级管理员账号")));
    accountCol->addWidget(accountEdit_);
    authRow->addLayout(accountCol);

    passwordEdit_ = new QLineEdit(QStringLiteral("admin"));
    passwordEdit_->setPlaceholderText(QStringLiteral("密码"));
    passwordEdit_->setEchoMode(QLineEdit::Password);
    passwordEdit_->setFixedWidth(140);
    auto* passwordCol = new QVBoxLayout();
    passwordCol->setSpacing(4);
    passwordCol->addWidget(makeFieldLabel(QStringLiteral("密码")));
    passwordCol->addWidget(passwordEdit_);
    authRow->addLayout(passwordCol);
    authRow->addStretch(1);

    connectButton_ = makePrimaryButton(QStringLiteral("连接数据库"));
    connectButton_->setMinimumWidth(120);
    authRow->addWidget(connectButton_, 0, Qt::AlignBottom);
    cardLayout->addLayout(authRow);

    connect(driverCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [driverCombo = driverCombo_, dbStack](int) {
                dbStack->setCurrentIndex(
                    driverCombo->currentData().toString() == QLatin1String("postgres")
                        ? 1
                        : 0);
            });
    connect(browseButton, &QPushButton::clicked, this, [this]() {
        QString initialDir = QFileInfo(dbPathEdit_->text().trimmed()).absolutePath();
        if (initialDir.isEmpty() || !QDir(initialDir).exists()) {
            initialDir = QDir::currentPath();
        }
        const QString path = QFileDialog::getOpenFileName(
            this, QStringLiteral("选择 SharePanel 数据库"), initialDir,
            QStringLiteral("SQLite 数据库 (*.sqlite3 *.db *.sqlite);;所有文件 (*)"));
        if (!path.isEmpty()) {
            dbPathEdit_->setText(QDir::toNativeSeparators(path));
        }
    });
    connect(connectButton_, &QPushButton::clicked, this,
            [this]() { connectDatabase(); });
    connect(passwordEdit_, &QLineEdit::returnPressed, this,
            [this]() { connectDatabase(); });
    connect(dbPathEdit_, &QLineEdit::returnPressed, this,
            [this]() { connectDatabase(); });
    for (QLineEdit* edit : {pgHostEdit_, pgPortEdit_, pgDbEdit_, pgUserEdit_,
                            pgPasswordEdit_}) {
        connect(edit, &QLineEdit::returnPressed, this,
                [this]() { connectDatabase(); });
    }
    return card;
}

QTableWidget* AdminConsoleWindow::createTable(const QStringList& headers,
                                              int stretchColumn) {
    auto* table = new QTableWidget();
    table->setColumnCount(headers.size());
    configureTable(table, stretchColumn);
    table->setHorizontalHeaderLabels(headers);
    return table;
}

QWidget* AdminConsoleWindow::buildProgramTypeTab() {
    auto* tab = new QWidget();
    auto* layout = new QVBoxLayout(tab);
    layout->setContentsMargins(4, 12, 4, 4);
    layout->setSpacing(10);

    auto* toolbar = new QHBoxLayout();
    toolbar->setSpacing(8);
    auto* hint = new QLabel(QStringLiteral(
        "按 ID、名称、属性管理程序类型；ID 留空自动从 2001 开始分配"));
    hint->setObjectName(QStringLiteral("HintLabel"));
    toolbar->addWidget(hint);
    toolbar->addStretch(1);
    ptRefreshButton_ = makeSecondaryButton(QStringLiteral("刷新"));
    ptCreateButton_ = makePrimaryButton(QStringLiteral("新建程序类型"));
    ptDeleteButton_ = makeDangerButton(QStringLiteral("删除选中"));
    toolbar->addWidget(ptRefreshButton_);
    toolbar->addWidget(ptCreateButton_);
    toolbar->addWidget(ptDeleteButton_);
    layout->addLayout(toolbar);

    programTypeTable_ = createTable(
        {QStringLiteral("程序类型 ID"), QStringLiteral("程序类型名称"),
         QStringLiteral("属性")},
        2);
    layout->addWidget(programTypeTable_, 1);

    programTypeEmptyLabel_ = new QLabel(QStringLiteral(
        "暂无程序类型\n点击右上角“新建程序类型”开始配置"));
    programTypeEmptyLabel_->setObjectName(QStringLiteral("EmptyState"));
    programTypeEmptyLabel_->setAlignment(Qt::AlignCenter);
    programTypeEmptyLabel_->setWordWrap(true);
    layout->addWidget(programTypeEmptyLabel_, 1);
    programTypeEmptyLabel_->hide();

    connect(ptRefreshButton_, &QPushButton::clicked, this, [this]() {
        if (!ensureReady()) {
            return;
        }
        refreshAll();
        setStatus(QStringLiteral("数据已刷新"));
    });
    connect(ptCreateButton_, &QPushButton::clicked, this,
            [this]() { createProgramType(); });
    connect(ptDeleteButton_, &QPushButton::clicked, this,
            [this]() { deleteSelectedProgramType(); });
    connect(programTypeTable_, &QTableWidget::itemSelectionChanged, this,
            [this]() { updateActionStates(); });
    return tab;
}

QWidget* AdminConsoleWindow::buildGroupTab() {
    auto* tab = new QWidget();
    auto* layout = new QVBoxLayout(tab);
    layout->setContentsMargins(4, 12, 4, 4);
    layout->setSpacing(10);

    auto* toolbar = new QHBoxLayout();
    toolbar->setSpacing(8);
    groupHintLabel_ = new QLabel(QStringLiteral(
        "每个分组对应一个程序类型；双击分组可快速查看其客户端账号"));
    groupHintLabel_->setObjectName(QStringLiteral("HintLabel"));
    toolbar->addWidget(groupHintLabel_, 1);
    groupRefreshButton_ = makeSecondaryButton(QStringLiteral("刷新"));
    groupCreateButton_ = makePrimaryButton(QStringLiteral("新建分组"));
    groupModifyTypeButton_ = makeSecondaryButton(QStringLiteral("修改程序类型"));
    groupDeleteButton_ = makeDangerButton(QStringLiteral("删除选中"));
    toolbar->addWidget(groupRefreshButton_);
    toolbar->addWidget(groupCreateButton_);
    toolbar->addWidget(groupModifyTypeButton_);
    toolbar->addWidget(groupDeleteButton_);
    layout->addLayout(toolbar);

    groupTable_ = createTable(
        {QStringLiteral("分组 ID"), QStringLiteral("显示名"),
         QStringLiteral("程序类型")},
        1);
    layout->addWidget(groupTable_, 1);

    groupEmptyLabel_ = new QLabel(QStringLiteral(
        "暂无分组\n请先创建程序类型，再新建分组并指定程序类型"));
    groupEmptyLabel_->setObjectName(QStringLiteral("EmptyState"));
    groupEmptyLabel_->setAlignment(Qt::AlignCenter);
    groupEmptyLabel_->setWordWrap(true);
    layout->addWidget(groupEmptyLabel_, 1);
    groupEmptyLabel_->hide();

    connect(groupRefreshButton_, &QPushButton::clicked, this, [this]() {
        if (!ensureReady()) {
            return;
        }
        refreshAll();
        setStatus(QStringLiteral("数据已刷新"));
    });
    connect(groupCreateButton_, &QPushButton::clicked, this,
            [this]() { createGroup(); });
    connect(groupModifyTypeButton_, &QPushButton::clicked, this,
            [this]() { modifySelectedGroupProgramType(); });
    connect(groupDeleteButton_, &QPushButton::clicked, this,
            [this]() { deleteSelectedGroup(); });
    connect(groupTable_, &QTableWidget::itemSelectionChanged, this,
            [this]() { updateActionStates(); });
    connect(groupTable_, &QTableWidget::cellDoubleClicked, this,
            [this](int, int) {
                const std::uint32_t groupId =
                    selectedText(groupTable_, 0).toUInt();
                if (groupId == 0 || !accountGroupFilter_) {
                    return;
                }
                const int index = accountGroupFilter_->findData(
                    QVariant(static_cast<uint>(groupId)));
                if (index >= 0) {
                    accountGroupFilter_->setCurrentIndex(index);
                    if (tabs_) {
                        tabs_->setCurrentIndex(2);
                    }
                }
            });
    return tab;
}

QWidget* AdminConsoleWindow::buildAccountTab() {
    auto* tab = new QWidget();
    auto* layout = new QVBoxLayout(tab);
    layout->setContentsMargins(4, 12, 4, 4);
    layout->setSpacing(8);

    auto* toolbar = new QHBoxLayout();
    toolbar->setSpacing(8);
    toolbar->addWidget(makeFieldLabel(QStringLiteral("所属分组")));
    accountGroupFilter_ = new QComboBox();
    accountGroupFilter_->setMinimumWidth(260);
    accountGroupFilter_->addItem(QStringLiteral("（暂无分组）"),
                                 QVariant(static_cast<uint>(0)));
    toolbar->addWidget(accountGroupFilter_);
    accountRefreshButton_ = makeSecondaryButton(QStringLiteral("刷新"));
    accountCreateButton_ = makePrimaryButton(QStringLiteral("新建客户端账号"));
    accountDeleteButton_ = makeDangerButton(QStringLiteral("删除选中"));
    toolbar->addWidget(accountRefreshButton_);
    toolbar->addStretch(1);
    toolbar->addWidget(accountCreateButton_);
    toolbar->addWidget(accountDeleteButton_);
    layout->addLayout(toolbar);

    accountHintLabel_ = new QLabel(QStringLiteral(
        "所属分组决定客户端账号的程序类型，账号类型随分组自动锁定；每个分组最多一个主账号"));
    accountHintLabel_->setObjectName(QStringLiteral("HintLabel"));
    accountHintLabel_->setWordWrap(true);
    layout->addWidget(accountHintLabel_);

    accountTable_ = createTable(
        {QStringLiteral("账号"), QStringLiteral("显示名"),
         QStringLiteral("程序类型"), QStringLiteral("主/从"),
         QStringLiteral("GUID")},
        4);
    layout->addWidget(accountTable_, 1);

    accountEmptyLabel_ = new QLabel(QStringLiteral(
        "还没有分组\n请先到“分组管理”页签创建分组"));
    accountEmptyLabel_->setObjectName(QStringLiteral("EmptyState"));
    accountEmptyLabel_->setAlignment(Qt::AlignCenter);
    accountEmptyLabel_->setWordWrap(true);
    layout->addWidget(accountEmptyLabel_, 1);
    accountEmptyLabel_->hide();

    connect(accountGroupFilter_,
            QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int) {
                if (connected_) {
                    refreshAccounts();
                }
            });
    connect(accountRefreshButton_, &QPushButton::clicked, this, [this]() {
        if (!ensureReady()) {
            return;
        }
        refreshAll();
        setStatus(QStringLiteral("数据已刷新"));
    });
    connect(accountCreateButton_, &QPushButton::clicked, this,
            [this]() { createClientAccount(); });
    connect(accountDeleteButton_, &QPushButton::clicked, this,
            [this]() { deleteSelectedClientAccount(); });
    connect(accountTable_, &QTableWidget::itemSelectionChanged, this,
            [this]() { updateActionStates(); });
    return tab;
}

QString AdminConsoleWindow::defaultDatabasePath() const {
    const QSettings settings;
    const QString saved = settings.value(QStringLiteral("dbPath")).toString();
    if (!saved.isEmpty() && QFileInfo::exists(saved)) {
        return QDir::toNativeSeparators(saved);
    }
    const QString appDir = QCoreApplication::applicationDirPath();
    const QStringList candidates = {
        QDir::current().filePath(QStringLiteral("sharepanel_web_groups.sqlite3")),
        QDir(appDir).filePath(QStringLiteral("sharepanel_web_groups.sqlite3")),
        QDir(appDir).filePath(QStringLiteral("../sharepanel_web_groups.sqlite3")),
        QDir(appDir).filePath(QStringLiteral("../../sharepanel_web_groups.sqlite3")),
    };
    for (const QString& candidate : candidates) {
        if (QFileInfo::exists(candidate)) {
            return QDir::toNativeSeparators(QDir::cleanPath(candidate));
        }
    }
    if (!saved.isEmpty()) {
        return QDir::toNativeSeparators(saved);
    }
    return QDir::toNativeSeparators(candidates.front());
}

void AdminConsoleWindow::connectDatabase() {
    const QString driver = driverCombo_ ? driverCombo_->currentData().toString()
                                        : QStringLiteral("sqlite");
    const QString path = dbPathEdit_ ? dbPathEdit_->text().trimmed() : QString();
    QString pgHost;
    int pgPort = 0;
    QString pgDatabase;
    QString pgUser;
    QString pgSslMode;
    QString description;

    sc::sdk::GroupServerOptions options;
    options.enabled = true;
    options.autoAssignGroupId = true;
    options.databaseDriver = driver.toStdString();
    options.databasePath = path.toStdString();

    if (driver == QLatin1String("postgres")) {
        pgHost = pgHostEdit_->text().trimmed();
        const QString portText = pgPortEdit_->text().trimmed();
        bool portOk = false;
        pgPort = portText.toInt(&portOk);
        pgDatabase = pgDbEdit_->text().trimmed();
        pgUser = pgUserEdit_->text().trimmed();
        pgSslMode = pgSslModeCombo_->currentData().toString();
        if (pgHost.isEmpty() || !portOk || pgPort < 1 || pgPort > 65535 ||
            pgDatabase.isEmpty() || pgUser.isEmpty()) {
            setStatus(QStringLiteral("请填写完整的 PostgreSQL 主机、端口、数据库名和用户"),
                      true);
            return;
        }
        options.postgres.host = pgHost.toStdString();
        options.postgres.port = static_cast<std::uint16_t>(pgPort);
        options.postgres.databaseName = pgDatabase.toStdString();
        options.postgres.user = pgUser.toStdString();
        options.postgres.sslMode = pgSslMode.toStdString();
        QString pgPassword = pgPasswordEdit_->text();
        if (pgPassword.isEmpty()) {
            pgPassword = qEnvironmentVariable("SHAREPANEL_DB_PASSWORD");
        }
        if (pgPassword.isEmpty()) {
            pgPassword = qEnvironmentVariable("SHAREPANEL_PG_PASSWORD");
        }
        if (pgPassword.isEmpty()) {
            pgPassword = qEnvironmentVariable("PGPASSWORD");
        }
        options.postgres.password = pgPassword.toStdString();
        description = QStringLiteral("PostgreSQL %1:%2/%3")
                          .arg(pgHost)
                          .arg(pgPort)
                          .arg(pgDatabase);
    } else {
        if (path.isEmpty()) {
            setStatus(QStringLiteral("请输入或选择数据库文件"), true);
            return;
        }
        description = QDir::toNativeSeparators(path);
    }

    const QString account = accountEdit_->text().trimmed();
    const QString password = passwordEdit_->text();
    if (account.isEmpty() || password.isEmpty()) {
        setStatus(QStringLiteral("请输入超级管理员账号和密码"), true);
        return;
    }

    setStatus(QStringLiteral("正在连接数据库并验证超级管理员..."));
    QApplication::setOverrideCursor(Qt::WaitCursor);
    const bool opened = openDatabase(options);
    const auto authResult = opened
                                ? admin_.authenticateSuperAdmin(
                                      account.toStdString(),
                                      password.toStdString())
                                : sc::sdk::Result{};
    QApplication::restoreOverrideCursor();

    if (!opened) {
        updateConnectionBadge();
        return;
    }
    if (!authResult.ok()) {
        const QString message = QString::fromStdString(authResult.message);
        closeDatabase();
        updateConnectionBadge();
        setStatus(QStringLiteral("连接失败：%1").arg(message), true);
        QMessageBox::warning(this, QStringLiteral("连接失败"), message);
        return;
    }

    superAccount_ = account;
    superPassword_ = password;
    accessConsoleTab_->setCredentials(account, password);
    connected_ = true;
    connectButton_->setText(QStringLiteral("重新连接"));
    QSettings settings;
    settings.setValue(QStringLiteral("dbDriver"), driver);
    settings.setValue(QStringLiteral("dbPath"), path);
    if (driver == QLatin1String("postgres")) {
        settings.setValue(QStringLiteral("pgHost"), pgHost);
        settings.setValue(QStringLiteral("pgPort"), QString::number(pgPort));
        settings.setValue(QStringLiteral("pgDb"), pgDatabase);
        settings.setValue(QStringLiteral("pgUser"), pgUser);
        settings.setValue(QStringLiteral("pgSslMode"), pgSslMode);
    }
    updateConnectionBadge();
    refreshAll();

    if (tabs_->currentWidget() != accessConsoleTab_) {
        if (programTypes_.empty()) {
            tabs_->setCurrentIndex(1);
        } else if (groups_.empty()) {
            tabs_->setCurrentIndex(2);
        } else {
            tabs_->setCurrentIndex(3);
        }
    }
    accessConsoleTab_->refresh();
    setStatus(QStringLiteral("已连接：%1").arg(description));
}

bool AdminConsoleWindow::openDatabase(const sc::sdk::GroupServerOptions& options) {
    closeDatabase();
    sc::sdk::GroupAdminHandle handle;
    const auto result =
        sc::sdk::SharePanelServerSdk::openGroupDatabase(options, &handle);
    if (!result.ok()) {
        const QString message = QString::fromStdString(result.message);
        setStatus(QStringLiteral("打开数据库失败：%1").arg(message), true);
        QMessageBox::warning(this, QStringLiteral("打开数据库失败"), message);
        return false;
    }
    admin_ = handle;
    return true;
}

void AdminConsoleWindow::closeDatabase() {
    admin_.close();
    connected_ = false;
    superAccount_.clear();
    superPassword_.clear();
    if (accessConsoleTab_) {
        accessConsoleTab_->setCredentials(QString(), QString());
    }
    programTypes_.clear();
    groups_.clear();
    accounts_.clear();

    if (programTypeTable_) {
        programTypeTable_->setRowCount(0);
        programTypeTable_->hide();
    }
    if (programTypeEmptyLabel_) {
        programTypeEmptyLabel_->setText(
            QStringLiteral("尚未连接数据库\n连接后将在这里显示程序类型"));
        programTypeEmptyLabel_->show();
    }
    if (groupTable_) {
        groupTable_->setRowCount(0);
        groupTable_->hide();
    }
    if (groupEmptyLabel_) {
        groupEmptyLabel_->setText(
            QStringLiteral("尚未连接数据库\n连接后将在这里显示分组"));
        groupEmptyLabel_->show();
    }
    if (accountTable_) {
        accountTable_->setRowCount(0);
        accountTable_->hide();
    }
    if (accountEmptyLabel_) {
        accountEmptyLabel_->setText(
            QStringLiteral("尚未连接数据库\n连接后将在这里显示客户端账号"));
        accountEmptyLabel_->show();
    }
    if (accountGroupFilter_) {
        const QSignalBlocker blocker(accountGroupFilter_);
        accountGroupFilter_->clear();
        accountGroupFilter_->addItem(QStringLiteral("（暂无分组）"),
                                     QVariant(static_cast<uint>(0)));
    }
    if (connectButton_) {
        connectButton_->setText(QStringLiteral("连接数据库"));
    }
    if (groupHintLabel_) {
        groupHintLabel_->setText(QStringLiteral(
            "每个分组对应一个程序类型；双击分组可快速查看其客户端账号"));
        groupHintLabel_->setProperty("warning", false);
        polishWidget(groupHintLabel_);
    }
    if (accountHintLabel_) {
        accountHintLabel_->setText(QStringLiteral(
            "所属分组决定客户端账号的程序类型，账号类型随分组自动锁定；每个分组最多一个主账号"));
        accountHintLabel_->setProperty("warning", false);
        polishWidget(accountHintLabel_);
    }
    updateActionStates();
}

bool AdminConsoleWindow::ensureReady() {
    if (!connected_ || superAccount_.isEmpty() || superPassword_.isEmpty()) {
        setStatus(QStringLiteral("请先连接数据库并验证超级管理员"), true);
        return false;
    }
    return true;
}

void AdminConsoleWindow::refreshAll() {
    if (!connected_) {
        return;
    }
    refreshProgramTypes();
    refreshGroups();
    refreshAccounts();
    updateActionStates();
}

void AdminConsoleWindow::refreshProgramTypes() {
    const QString previousId = selectedText(programTypeTable_, 0);
    std::vector<sc::ProgramTypeInfo> types;
    const auto result = admin_.listProgramTypes(
        superAccount_.toStdString(), superPassword_.toStdString(), &types);
    if (!result.ok()) {
        setStatus(QStringLiteral("读取程序类型失败：%1")
                      .arg(QString::fromStdString(result.message)),
                  true);
        return;
    }
    programTypes_ = std::move(types);
    programTypeTable_->setRowCount(
        static_cast<int>(programTypes_.size()));
    for (int row = 0; row < static_cast<int>(programTypes_.size()); ++row) {
        const auto& type = programTypes_[static_cast<std::size_t>(row)];
        auto* idItem =
            new QTableWidgetItem(formatProgramTypeId(type.id));
        idItem->setForeground(QBrush(QColor(QStringLiteral("#475569"))));
        programTypeTable_->setItem(row, 0, idItem);
        programTypeTable_->setItem(
            row, 1, new QTableWidgetItem(QString::fromStdString(type.name)));
        const QString attributes =
            formatAttributes(QString::fromStdString(type.attributes));
        auto* attrItem = new QTableWidgetItem(
            attributes.isEmpty() ? QStringLiteral("—") : attributes);
        if (attributes.isEmpty()) {
            attrItem->setForeground(QBrush(QColor(QStringLiteral("#94a3b8"))));
        }
        programTypeTable_->setItem(row, 2, attrItem);
    }
    const bool empty = programTypes_.empty();
    programTypeTable_->setVisible(!empty);
    programTypeEmptyLabel_->setText(
        QStringLiteral("暂无程序类型\n点击右上角“新建程序类型”开始配置"));
    programTypeEmptyLabel_->setVisible(empty);
    if (!empty) {
        if (!previousId.isEmpty()) {
            selectRowByText(programTypeTable_, 0, previousId);
        }
        if (selectedText(programTypeTable_, 0).isEmpty()) {
            programTypeTable_->selectRow(0);
        }
    }
    updateActionStates();
}

void AdminConsoleWindow::refreshGroups() {
    const QString previousId = selectedText(groupTable_, 0);
    const std::uint32_t previousFilter =
        accountGroupFilter_ ? accountGroupFilter_->currentData().toUInt() : 0;

    std::vector<sc::GroupInfo> groups;
    const auto result = admin_.listGroups(&groups);
    if (!result.ok()) {
        setStatus(QStringLiteral("读取分组失败：%1")
                      .arg(QString::fromStdString(result.message)),
                  true);
        return;
    }
    groups_ = std::move(groups);
    groupTable_->setRowCount(static_cast<int>(groups_.size()));
    for (int row = 0; row < static_cast<int>(groups_.size()); ++row) {
        const auto& group = groups_[static_cast<std::size_t>(row)];
        auto* idItem = new QTableWidgetItem(QString::number(group.groupId));
        idItem->setForeground(QBrush(QColor(QStringLiteral("#475569"))));
        groupTable_->setItem(row, 0, idItem);
        groupTable_->setItem(
            row, 1, new QTableWidgetItem(QString::fromStdString(group.displayName)));
        auto* typeItem =
            new QTableWidgetItem(programTypeLabel(group.programTypeId));
        if (group.programTypeId == 0) {
            typeItem->setForeground(QBrush(QColor(QStringLiteral("#b45309"))));
        }
        groupTable_->setItem(row, 2, typeItem);
    }
    const bool empty = groups_.empty();
    groupTable_->setVisible(!empty);
    groupEmptyLabel_->setText(
        QStringLiteral("暂无分组\n请先创建程序类型，再新建分组并指定程序类型"));
    groupEmptyLabel_->setVisible(empty);
    if (!empty) {
        if (!previousId.isEmpty()) {
            selectRowByText(groupTable_, 0, previousId);
        }
        if (selectedText(groupTable_, 0).isEmpty()) {
            groupTable_->selectRow(0);
        }
    }

    if (accountGroupFilter_) {
        const QSignalBlocker blocker(accountGroupFilter_);
        accountGroupFilter_->clear();
        if (groups_.empty()) {
            accountGroupFilter_->addItem(QStringLiteral("（暂无分组）"),
                                         QVariant(static_cast<uint>(0)));
        } else {
            for (const auto& group : groups_) {
                const QString typeName =
                    group.programTypeId == 0
                        ? QStringLiteral("未设置")
                        : programTypeLabel(group.programTypeId);
                accountGroupFilter_->addItem(
                    QStringLiteral("#%1 %2（%3）")
                        .arg(group.groupId)
                        .arg(QString::fromStdString(group.displayName))
                        .arg(typeName),
                    QVariant(static_cast<uint>(group.groupId)));
            }
            int index = previousFilter != 0
                            ? accountGroupFilter_->findData(
                                  QVariant(static_cast<uint>(previousFilter)))
                            : -1;
            if (index < 0) {
                index = 0;
            }
            accountGroupFilter_->setCurrentIndex(index);
        }
    }

    const bool needType = programTypes_.empty();
    groupHintLabel_->setText(
        needType ? QStringLiteral(
                       "请先在“程序类型”页签新建程序类型，再回来新建分组并指定程序类型")
                 : QStringLiteral(
                       "每个分组对应一个程序类型；双击分组可快速查看其客户端账号；修改程序类型会同步组内全部账号"));
    groupHintLabel_->setProperty("warning", needType);
    polishWidget(groupHintLabel_);
    updateActionStates();
}

void AdminConsoleWindow::refreshAccounts() {
    const QString previousAccount = selectedText(accountTable_, 0);
    accounts_.clear();
    accountTable_->setRowCount(0);

    const std::uint32_t groupId =
        accountGroupFilter_ ? accountGroupFilter_->currentData().toUInt() : 0;
    if (groupId == 0) {
        accountTable_->hide();
        accountEmptyLabel_->setText(
            QStringLiteral("还没有分组\n请先到“分组管理”页签创建分组"));
        accountEmptyLabel_->show();
        accountHintLabel_->setText(
            QStringLiteral("还没有分组：请先到“分组管理”页签创建分组"));
        accountHintLabel_->setProperty("warning", true);
        polishWidget(accountHintLabel_);
        updateActionStates();
        return;
    }

    std::vector<sc::ClientAccountInfo> accounts;
    const auto result = admin_.listClientAccounts(
        superAccount_.toStdString(), superPassword_.toStdString(), groupId,
        &accounts);
    if (!result.ok()) {
        const QString message = QString::fromStdString(result.message);
        setStatus(QStringLiteral("读取客户端账号失败：%1").arg(message), true);
        accountTable_->hide();
        accountEmptyLabel_->setText(QStringLiteral("读取客户端账号失败"));
        accountEmptyLabel_->show();
        updateActionStates();
        return;
    }
    accounts_ = std::move(accounts);
    accountTable_->setRowCount(static_cast<int>(accounts_.size()));
    for (int row = 0; row < static_cast<int>(accounts_.size()); ++row) {
        const auto& account = accounts_[static_cast<std::size_t>(row)];
        accountTable_->setItem(
            row, 0, new QTableWidgetItem(QString::fromStdString(account.account)));
        const QString displayName = account.displayName.empty()
                                        ? QString::fromStdString(account.account)
                                        : QString::fromStdString(account.displayName);
        accountTable_->setItem(row, 1, new QTableWidgetItem(displayName));
        accountTable_->setItem(
            row, 2,
            new QTableWidgetItem(programTypeLabel(account.programTypeId)));
        auto* roleItem = new QTableWidgetItem(
            account.primary ? QStringLiteral("主") : QStringLiteral("从"));
        if (account.primary) {
            roleItem->setForeground(QBrush(QColor(QStringLiteral("#2563eb"))));
            QFont roleFont = roleItem->font();
            roleFont.setBold(true);
            roleItem->setFont(roleFont);
        } else {
            roleItem->setForeground(QBrush(QColor(QStringLiteral("#64748b"))));
        }
        accountTable_->setItem(row, 3, roleItem);
        auto* guidItem =
            new QTableWidgetItem(QString::fromStdString(account.guid));
        guidItem->setForeground(QBrush(QColor(QStringLiteral("#64748b"))));
        accountTable_->setItem(row, 4, guidItem);
    }

    const bool empty = accounts_.empty();
    accountTable_->setVisible(!empty);
    accountEmptyLabel_->setText(QStringLiteral(
        "该分组暂无客户端账号\n点击右上角“新建客户端账号”添加"));
    accountEmptyLabel_->setVisible(empty);
    if (!empty) {
        if (!previousAccount.isEmpty()) {
            selectRowByText(accountTable_, 0, previousAccount);
        }
        if (selectedText(accountTable_, 0).isEmpty()) {
            accountTable_->selectRow(0);
        }
    }

    accountHintLabel_->setText(QStringLiteral(
        "所属分组决定客户端账号的程序类型，账号类型随分组自动锁定；每个分组最多一个主账号"));
    accountHintLabel_->setProperty("warning", false);
    polishWidget(accountHintLabel_);
    updateActionStates();
}

void AdminConsoleWindow::updateActionStates() {
    const bool ready =
        connected_ && !superAccount_.isEmpty() && !superPassword_.isEmpty();
    const bool ptSelected = ready && !selectedText(programTypeTable_, 0).isEmpty();
    const bool groupSelected = ready && !selectedText(groupTable_, 0).isEmpty();
    const std::uint32_t filterGroupId =
        accountGroupFilter_ ? accountGroupFilter_->currentData().toUInt() : 0;
    const bool accountSelected =
        ready && filterGroupId != 0 && !selectedText(accountTable_, 0).isEmpty();

    if (ptRefreshButton_) {
        ptRefreshButton_->setEnabled(ready);
    }
    if (ptCreateButton_) {
        ptCreateButton_->setEnabled(ready);
    }
    if (ptDeleteButton_) {
        ptDeleteButton_->setEnabled(ptSelected);
    }
    if (groupRefreshButton_) {
        groupRefreshButton_->setEnabled(ready);
    }
    if (groupCreateButton_) {
        const bool canCreate = ready && !programTypes_.empty();
        groupCreateButton_->setEnabled(canCreate);
        groupCreateButton_->setToolTip(
            canCreate ? QString()
                      : QStringLiteral("请先在“程序类型”页签新建程序类型"));
    }
    if (groupModifyTypeButton_) {
        const bool canModify = groupSelected && !programTypes_.empty();
        groupModifyTypeButton_->setEnabled(canModify);
        groupModifyTypeButton_->setToolTip(
            canModify ? QString()
                      : (programTypes_.empty()
                             ? QStringLiteral("请先在“程序类型”页签新建程序类型")
                             : QStringLiteral("请先在列表中选择分组")));
    }
    if (groupDeleteButton_) {
        groupDeleteButton_->setEnabled(groupSelected);
    }
    if (accountRefreshButton_) {
        accountRefreshButton_->setEnabled(ready);
    }
    if (accountCreateButton_) {
        const bool canCreate = ready && !groups_.empty() && filterGroupId != 0;
        accountCreateButton_->setEnabled(canCreate);
        accountCreateButton_->setToolTip(
            canCreate ? QString()
                      : QStringLiteral("请先在“分组管理”页签新建分组"));
    }
    if (accountDeleteButton_) {
        accountDeleteButton_->setEnabled(accountSelected);
    }
}

void AdminConsoleWindow::updateConnectionBadge() {
    if (!connectionBadge_) {
        return;
    }
    connectionBadge_->setText(connected_ ? QStringLiteral("● 已连接")
                                         : QStringLiteral("● 未连接"));
    connectionBadge_->setProperty("connected", connected_);
    polishWidget(connectionBadge_);
}

QString AdminConsoleWindow::programTypeLabel(std::uint32_t programTypeId) const {
    if (programTypeId == 0) {
        return QStringLiteral("未设置");
    }
    for (const auto& type : programTypes_) {
        if (type.id == programTypeId) {
            return QString::fromStdString(type.name);
        }
    }
    return QStringLiteral("类型 #%1").arg(formatProgramTypeId(programTypeId));
}

const sc::GroupInfo* AdminConsoleWindow::findGroup(std::uint32_t groupId) const {
    for (const auto& group : groups_) {
        if (group.groupId == groupId) {
            return &group;
        }
    }
    return nullptr;
}

const sc::ProgramTypeInfo* AdminConsoleWindow::findProgramType(
    std::uint32_t programTypeId) const {
    for (const auto& type : programTypes_) {
        if (type.id == programTypeId) {
            return &type;
        }
    }
    return nullptr;
}

void AdminConsoleWindow::fillProgramTypeCombo(QComboBox* combo,
                                              bool includePlaceholder,
                                              const QString& placeholder) {
    if (!combo) {
        return;
    }
    combo->clear();
    if (includePlaceholder) {
        combo->addItem(placeholder, QVariant(static_cast<uint>(0)));
    }
    for (const auto& type : programTypes_) {
        combo->addItem(
            QStringLiteral("%1（ID %2）")
                .arg(QString::fromStdString(type.name),
                     formatProgramTypeId(type.id)),
            QVariant(static_cast<uint>(type.id)));
    }
}

QString AdminConsoleWindow::selectedText(QTableWidget* table, int column) const {
    if (!table || !table->selectionModel()) {
        return {};
    }
    const int row = table->currentRow();
    if (row < 0) {
        return {};
    }
    const QTableWidgetItem* item = table->item(row, column);
    return item ? item->text() : QString();
}

void AdminConsoleWindow::selectRowByText(QTableWidget* table, int column,
                                         const QString& text) {
    if (!table || text.isEmpty()) {
        return;
    }
    for (int row = 0; row < table->rowCount(); ++row) {
        const QTableWidgetItem* item = table->item(row, column);
        if (item && item->text() == text) {
            table->selectRow(row);
            if (const QTableWidgetItem* anchor = table->item(row, column)) {
                table->scrollToItem(anchor);
            }
            return;
        }
    }
}

void AdminConsoleWindow::setStatus(const QString& text, bool error) {
    if (!statusLabel_) {
        return;
    }
    statusLabel_->setText(text);
    statusLabel_->setStyleSheet(
        error ? QStringLiteral("color:#dc2626;font-weight:600;")
              : QStringLiteral("color:#64748b;"));
}

void AdminConsoleWindow::createProgramType() {
    if (!ensureReady()) {
        return;
    }

    QDialog dialog(this);
    dialog.setObjectName(QStringLiteral("FormDialog"));
    dialog.setWindowTitle(QStringLiteral("新建程序类型"));
    dialog.setModal(true);
    dialog.setMinimumWidth(820);

    auto* root = new QVBoxLayout(&dialog);
    root->setContentsMargins(22, 20, 22, 18);
    root->setSpacing(14);

    auto* fields = new QHBoxLayout();
    fields->setSpacing(14);

    auto* idCol = new QVBoxLayout();
    idCol->setSpacing(5);
    idCol->addWidget(makeFieldLabel(QStringLiteral("程序类型 ID（4位数字）")));
    auto* idEdit = new QLineEdit();
    idEdit->setPlaceholderText(QStringLiteral("留空自动，如 2001"));
    idCol->addWidget(idEdit);

    auto* nameCol = new QVBoxLayout();
    nameCol->setSpacing(5);
    nameCol->addWidget(makeFieldLabel(QStringLiteral("程序类型名称 *")));
    auto* nameEdit = new QLineEdit();
    nameEdit->setPlaceholderText(QStringLiteral("例如：Android 客户端"));
    nameCol->addWidget(nameEdit);

    auto* attrCol = new QVBoxLayout();
    attrCol->setSpacing(5);
    attrCol->addWidget(makeFieldLabel(QStringLiteral("属性（每行 键=值）")));
    auto* attrEdit = new QPlainTextEdit();
    attrEdit->setPlaceholderText(
        QStringLiteral("平台=Android\n版本=1.2"));
    attrEdit->setFixedHeight(92);
    attrCol->addWidget(attrEdit);

    fields->addLayout(idCol, 1);
    fields->addLayout(nameCol, 2);
    fields->addLayout(attrCol, 3);
    root->addLayout(fields);
    root->addWidget(makeNoteLabel(QStringLiteral(
        "ID 留空将自动从 2001 开始按顺序分配；属性按“键=值”每行一条填写。")));

    auto* errorLabel = makeErrorLabel();
    root->addWidget(errorLabel);

    auto* primary = makePrimaryButton(QStringLiteral("新建程序类型"));
    auto* cancel = makeSecondaryButton(QStringLiteral("取消"));
    root->addLayout(makeDialogButtonRow(&dialog, primary, cancel));

    std::uint32_t createdId = 0;
    QString createdName;
    connect(primary, &QPushButton::clicked, &dialog, [&]() {
        QString errorText;
        const QString idText = idEdit->text().trimmed();
        std::uint32_t requestedId = 0;
        if (!idText.isEmpty()) {
            bool ok = false;
            const std::uint32_t id = idText.toUInt(&ok);
            if (!ok || id < 1000 || id > 9999) {
                errorText = QStringLiteral(
                    "程序类型 ID 必须为 4 位数字（如 2001），留空自动分配");
            } else {
                requestedId = id;
            }
        }
        const QString name = nameEdit->text().trimmed();
        if (errorText.isEmpty() && name.isEmpty()) {
            errorText = QStringLiteral("请输入程序类型名称");
        }
        QString attributes;
        if (errorText.isEmpty()) {
            QString attrError;
            if (!parseAttributeLines(attrEdit->toPlainText(), &attributes,
                                     &attrError)) {
                errorText = attrError;
            }
        }
        if (!errorText.isEmpty()) {
            setErrorText(errorLabel, errorText);
            return;
        }

        sc::ProgramTypeInfo created;
        const auto result = admin_.createProgramType(
            superAccount_.toStdString(), superPassword_.toStdString(),
            name.toStdString(), attributes.toStdString(), requestedId,
            &created);
        if (!result.ok()) {
            setErrorText(errorLabel, QString::fromStdString(result.message));
            return;
        }
        createdId = created.id;
        createdName = QString::fromStdString(created.name);
        setErrorText(errorLabel, {});
        dialog.accept();
    });

    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    refreshAll();
    selectRowByText(programTypeTable_, 0, formatProgramTypeId(createdId));
    updateActionStates();
    setStatus(QStringLiteral("已新建程序类型 %1（ID %2）")
                  .arg(createdName, formatProgramTypeId(createdId)));
}

void AdminConsoleWindow::deleteSelectedProgramType() {
    if (!ensureReady()) {
        return;
    }
    const QString idText = selectedText(programTypeTable_, 0);
    if (idText.isEmpty()) {
        setStatus(QStringLiteral("请先在列表中选择要删除的程序类型"), true);
        return;
    }
    bool ok = false;
    const std::uint32_t id = idText.toUInt(&ok);
    if (!ok || id == 0) {
        return;
    }
    QString name = idText;
    if (const auto* type = findProgramType(id)) {
        name = QString::fromStdString(type->name);
    }
    const auto answer = QMessageBox::question(
        this, QStringLiteral("删除程序类型"),
        QStringLiteral("确定删除程序类型“%1”（ID %2）？\n已被分组或账号使用的程序类型无法删除。")
            .arg(name, formatProgramTypeId(id)),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (answer != QMessageBox::Yes) {
        return;
    }
    const auto result = admin_.deleteProgramType(
        superAccount_.toStdString(), superPassword_.toStdString(), id);
    if (!result.ok()) {
        const QString message = QString::fromStdString(result.message);
        QMessageBox::warning(this, QStringLiteral("删除失败"), message);
        setStatus(QStringLiteral("删除程序类型失败：%1").arg(message), true);
        return;
    }
    refreshAll();
    setStatus(QStringLiteral("已删除程序类型“%1”（ID %2）")
                  .arg(name, formatProgramTypeId(id)));
}

void AdminConsoleWindow::createGroup() {
    if (!ensureReady()) {
        return;
    }
    if (programTypes_.empty()) {
        QMessageBox::information(
            this, QStringLiteral("提示"),
            QStringLiteral("还没有程序类型，请先在“程序类型”页签新建程序类型。"));
        tabs_->setCurrentIndex(0);
        return;
    }

    QDialog dialog(this);
    dialog.setObjectName(QStringLiteral("FormDialog"));
    dialog.setWindowTitle(QStringLiteral("新建分组"));
    dialog.setModal(true);
    dialog.setMinimumWidth(480);

    auto* root = new QVBoxLayout(&dialog);
    root->setContentsMargins(22, 20, 22, 18);
    root->setSpacing(14);

    auto* form = new QFormLayout();
    form->setHorizontalSpacing(16);
    form->setVerticalSpacing(12);
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    auto* displayEdit = new QLineEdit();
    displayEdit->setPlaceholderText(QStringLiteral("例如：演出服务"));
    auto* groupIdEdit = new QLineEdit();
    groupIdEdit->setPlaceholderText(QStringLiteral("留空自动分配，如 1002"));
    auto* typeCombo = new QComboBox();
    fillProgramTypeCombo(typeCombo, false, {});
    if (typeCombo->count() > 0) {
        typeCombo->setCurrentIndex(0);
    }

    form->addRow(makeFieldLabel(QStringLiteral("显示名 *")), displayEdit);
    form->addRow(makeFieldLabel(QStringLiteral("分组 ID")), groupIdEdit);
    form->addRow(makeFieldLabel(QStringLiteral("程序类型 *")), typeCombo);
    root->addLayout(form);
    root->addWidget(makeNoteLabel(QStringLiteral(
        "每个分组对应一个程序类型；创建后可到“客户端账号”页签添加账号。")));

    auto* errorLabel = makeErrorLabel();
    root->addWidget(errorLabel);

    auto* primary = makePrimaryButton(QStringLiteral("新建分组"));
    auto* cancel = makeSecondaryButton(QStringLiteral("取消"));
    root->addLayout(makeDialogButtonRow(&dialog, primary, cancel));

    std::uint32_t createdGroupId = 0;
    connect(primary, &QPushButton::clicked, &dialog, [&]() {
        QString errorText;
        const QString displayName = displayEdit->text().trimmed();
        if (displayName.isEmpty()) {
            errorText = QStringLiteral("请输入分组显示名");
        }
        std::uint32_t requestedGroupId = 0;
        const QString idText = groupIdEdit->text().trimmed();
        if (errorText.isEmpty() && !idText.isEmpty()) {
            bool ok = false;
            const std::uint32_t groupId = idText.toUInt(&ok);
            if (!ok || groupId == 0) {
                errorText = QStringLiteral("分组 ID 必须为正整数，留空自动分配");
            } else {
                requestedGroupId = groupId;
            }
        }
        const std::uint32_t programTypeId =
            typeCombo->currentData().toUInt();
        if (errorText.isEmpty() && programTypeId == 0) {
            errorText = QStringLiteral("请选择程序类型");
        }
        if (!errorText.isEmpty()) {
            setErrorText(errorLabel, errorText);
            return;
        }

        sc::GroupInfo created;
        const auto result = admin_.createGroup(
            superAccount_.toStdString(), superPassword_.toStdString(), {}, {},
            displayName.toStdString(), requestedGroupId, &created,
            programTypeId);
        if (!result.ok()) {
            setErrorText(errorLabel, QString::fromStdString(result.message));
            return;
        }
        createdGroupId = created.groupId;
        setErrorText(errorLabel, {});
        dialog.accept();
    });

    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    refreshAll();
    selectRowByText(groupTable_, 0, QString::number(createdGroupId));
    updateActionStates();
    setStatus(QStringLiteral("已新建分组 #%1，下一步可在“客户端账号”页签添加账号")
                  .arg(createdGroupId));
}

void AdminConsoleWindow::modifySelectedGroupProgramType() {
    if (!ensureReady()) {
        return;
    }
    const std::uint32_t groupId = selectedText(groupTable_, 0).toUInt();
    const sc::GroupInfo* group = findGroup(groupId);
    if (!group) {
        setStatus(QStringLiteral("请先在列表中选择分组"), true);
        return;
    }
    if (programTypes_.empty()) {
        QMessageBox::information(
            this, QStringLiteral("提示"),
            QStringLiteral("还没有程序类型，请先在“程序类型”页签新建程序类型。"));
        tabs_->setCurrentIndex(0);
        return;
    }

    QDialog dialog(this);
    dialog.setObjectName(QStringLiteral("FormDialog"));
    dialog.setWindowTitle(QStringLiteral("修改分组程序类型"));
    dialog.setModal(true);
    dialog.setMinimumWidth(460);

    auto* root = new QVBoxLayout(&dialog);
    root->setContentsMargins(22, 20, 22, 18);
    root->setSpacing(14);

    auto* form = new QFormLayout();
    form->setHorizontalSpacing(16);
    form->setVerticalSpacing(12);
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    auto* groupValue = new QLabel(
        QStringLiteral("#%1  %2")
            .arg(group->groupId)
            .arg(QString::fromStdString(group->displayName)));
    groupValue->setObjectName(QStringLiteral("InfoValue"));
    auto* typeCombo = new QComboBox();
    fillProgramTypeCombo(typeCombo, group->programTypeId == 0,
                         QStringLiteral("请选择程序类型"));
    if (group->programTypeId != 0) {
        const int index = typeCombo->findData(
            QVariant(static_cast<uint>(group->programTypeId)));
        if (index >= 0) {
            typeCombo->setCurrentIndex(index);
        }
    }
    form->addRow(makeFieldLabel(QStringLiteral("分组")), groupValue);
    form->addRow(makeFieldLabel(QStringLiteral("程序类型 *")), typeCombo);
    root->addLayout(form);
    root->addWidget(makeNoteLabel(QStringLiteral(
        "修改后，该分组下的全部客户端账号将同步更新为所选程序类型。")));

    auto* errorLabel = makeErrorLabel();
    root->addWidget(errorLabel);

    auto* primary = makePrimaryButton(QStringLiteral("保存"));
    auto* cancel = makeSecondaryButton(QStringLiteral("取消"));
    root->addLayout(makeDialogButtonRow(&dialog, primary, cancel));

    connect(primary, &QPushButton::clicked, &dialog, [&]() {
        const std::uint32_t programTypeId =
            typeCombo->currentData().toUInt();
        if (programTypeId == 0) {
            setErrorText(errorLabel, QStringLiteral("请选择程序类型"));
            return;
        }
        const auto result = admin_.setGroupProgramType(
            superAccount_.toStdString(), superPassword_.toStdString(), groupId,
            programTypeId);
        if (!result.ok()) {
            setErrorText(errorLabel, QString::fromStdString(result.message));
            return;
        }
        setErrorText(errorLabel, {});
        dialog.accept();
    });

    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    refreshAll();
    selectRowByText(groupTable_, 0, QString::number(groupId));
    updateActionStates();
    setStatus(QStringLiteral("已更新分组 #%1 的程序类型，组内账号已同步").arg(groupId));
}

void AdminConsoleWindow::deleteSelectedGroup() {
    if (!ensureReady()) {
        return;
    }
    const std::uint32_t groupId = selectedText(groupTable_, 0).toUInt();
    const sc::GroupInfo* group = findGroup(groupId);
    if (!group) {
        setStatus(QStringLiteral("请先在列表中选择分组"), true);
        return;
    }
    const auto answer = QMessageBox::question(
        this, QStringLiteral("删除分组"),
        QStringLiteral("确定删除分组 #%1“%2”？\n该分组下的客户端账号也会一并删除，且无法恢复。")
            .arg(groupId)
            .arg(QString::fromStdString(group->displayName)),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (answer != QMessageBox::Yes) {
        return;
    }
    const auto result = admin_.deleteAdministrator(
        superAccount_.toStdString(), superPassword_.toStdString(),
        group->account);
    if (!result.ok()) {
        const QString message = QString::fromStdString(result.message);
        QMessageBox::warning(this, QStringLiteral("删除失败"), message);
        setStatus(QStringLiteral("删除分组失败：%1").arg(message), true);
        return;
    }
    refreshAll();
    setStatus(QStringLiteral("已删除分组 #%1").arg(groupId));
}

void AdminConsoleWindow::createClientAccount() {
    if (!ensureReady()) {
        return;
    }
    if (groups_.empty()) {
        QMessageBox::information(
            this, QStringLiteral("提示"),
            QStringLiteral("还没有分组，请先在“分组管理”页签新建分组。"));
        tabs_->setCurrentIndex(1);
        return;
    }

    QDialog dialog(this);
    dialog.setObjectName(QStringLiteral("FormDialog"));
    dialog.setWindowTitle(QStringLiteral("新建客户端账号"));
    dialog.setModal(true);
    dialog.setMinimumWidth(560);

    auto* root = new QVBoxLayout(&dialog);
    root->setContentsMargins(22, 20, 22, 18);
    root->setSpacing(14);

    auto* form = new QFormLayout();
    form->setHorizontalSpacing(16);
    form->setVerticalSpacing(12);
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    auto* groupCombo = new QComboBox();
    for (const auto& group : groups_) {
        groupCombo->addItem(
            QStringLiteral("#%1  %2")
                .arg(group.groupId)
                .arg(QString::fromStdString(group.displayName)),
            QVariant(static_cast<uint>(group.groupId)));
    }
    if (accountGroupFilter_) {
        const int index = groupCombo->findData(
            accountGroupFilter_->currentData());
        if (index >= 0) {
            groupCombo->setCurrentIndex(index);
        }
    }

    auto* typeLabel = new QLabel();
    typeLabel->setObjectName(QStringLiteral("InfoValue"));
    typeLabel->setWordWrap(true);
    auto updateTypeLabel = [&]() {
        const std::uint32_t groupId = groupCombo->currentData().toUInt();
        const sc::GroupInfo* group = findGroup(groupId);
        const std::uint32_t typeId = group ? group->programTypeId : 0;
        if (typeId != 0) {
            typeLabel->setText(
                QStringLiteral("随分组锁定：%1（ID %2）")
                    .arg(programTypeLabel(typeId), formatProgramTypeId(typeId)));
        } else {
            typeLabel->setText(QStringLiteral(
                "未设置（该分组尚未设置程序类型）"));
        }
    };
    auto* forwardingRoleCombo = new QComboBox();
    auto updateForwardingRoles = [&]() {
        forwardingRoleCombo->clear();
        const std::uint32_t groupId = groupCombo->currentData().toUInt();
        if (groupId == 0) {
            return;
        }
        std::vector<sc::GroupRoleInfo> roles;
        const auto result = admin_.listRoles(
            superAccount_.toStdString(), superPassword_.toStdString(),
            groupId, &roles);
        if (!result.ok()) {
            setStatus(QStringLiteral("读取角色失败：%1")
                          .arg(QString::fromStdString(result.message)),
                      true);
        }
        for (const auto& role : roles) {
            forwardingRoleCombo->addItem(
                QStringLiteral("%1（ID %2）")
                    .arg(QString::fromStdString(role.name))
                    .arg(role.roleId),
                QVariant(role.roleId));
        }
        const int defaultIndex = forwardingRoleCombo->findData(
            QVariant(sc::kDefaultGroupRoleId));
        if (defaultIndex >= 0) {
            forwardingRoleCombo->setCurrentIndex(defaultIndex);
        }
    };
    connect(groupCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
            &dialog, [&](int) {
                updateTypeLabel();
                updateForwardingRoles();
            });
    updateTypeLabel();
    updateForwardingRoles();

    auto* accountEdit = new QLineEdit();
    accountEdit->setPlaceholderText(QStringLiteral("例如：client-001（不支持中文）"));
    auto* displayEdit = new QLineEdit();
    displayEdit->setPlaceholderText(QStringLiteral("可选，留空则与账号相同"));
    auto* guidEdit = new QLineEdit();
    guidEdit->setPlaceholderText(QStringLiteral("客户端唯一标识 GUID"));
    auto* generateGuidButton = makeSecondaryButton(QStringLiteral("随机生成"));

    auto* guidRow = new QHBoxLayout();
    guidRow->setSpacing(8);
    guidRow->addWidget(guidEdit, 1);
    guidRow->addWidget(generateGuidButton);

    auto* passwordEdit = new QLineEdit();
    passwordEdit->setEchoMode(QLineEdit::Password);
    passwordEdit->setPlaceholderText(QStringLiteral("客户端登录密码"));
    auto* roleCombo = new QComboBox();
    roleCombo->addItem(QStringLiteral("从（普通客户端）"), QVariant(0));
    roleCombo->addItem(QStringLiteral("主（管理端，每分组最多一个）"), QVariant(1));

    form->addRow(makeFieldLabel(QStringLiteral("所属分组 *")), groupCombo);
    form->addRow(makeFieldLabel(QStringLiteral("程序类型")), typeLabel);
    form->addRow(makeFieldLabel(QStringLiteral("账号 *")), accountEdit);
    form->addRow(makeFieldLabel(QStringLiteral("显示名称")), displayEdit);
    form->addRow(makeFieldLabel(QStringLiteral("GUID *")), guidRow);
    form->addRow(makeFieldLabel(QStringLiteral("密码 *")), passwordEdit);
    form->addRow(makeFieldLabel(QStringLiteral("主/从角色")), roleCombo);
    form->addRow(makeFieldLabel(QStringLiteral("转发角色")), forwardingRoleCombo);
    root->addLayout(form);
    root->addWidget(makeNoteLabel(QStringLiteral(
        "账号程序类型随所属分组自动锁定；每个分组最多只能有一个“主”账号。")));

    auto* errorLabel = makeErrorLabel();
    root->addWidget(errorLabel);

    auto* primary = makePrimaryButton(QStringLiteral("新建账号"));
    auto* cancel = makeSecondaryButton(QStringLiteral("取消"));
    root->addLayout(makeDialogButtonRow(&dialog, primary, cancel));

    connect(generateGuidButton, &QPushButton::clicked, &dialog, [&]() {
        guidEdit->setText(
            QUuid::createUuid().toString(QUuid::WithoutBraces));
    });

    std::uint32_t createdGroupId = 0;
    QString createdAccount;
    connect(primary, &QPushButton::clicked, &dialog, [&]() {
        QString errorText;
        const std::uint32_t groupId = groupCombo->currentData().toUInt();
        if (groupId == 0) {
            errorText = QStringLiteral("请选择所属分组");
        }
        const QString account = accountEdit->text().trimmed();
        const QString guid = guidEdit->text().trimmed();
        const QString password = passwordEdit->text();
        if (errorText.isEmpty() && account.isEmpty()) {
            errorText = QStringLiteral("请输入客户端账号");
        }
        if (errorText.isEmpty() && guid.isEmpty()) {
            errorText = QStringLiteral("请输入或随机生成 GUID");
        }
        if (errorText.isEmpty() && password.isEmpty()) {
            errorText = QStringLiteral("请输入客户端密码");
        }
        if (!errorText.isEmpty()) {
            setErrorText(errorLabel, errorText);
            return;
        }

        const sc::GroupInfo* group = findGroup(groupId);
        const std::uint32_t programTypeId = group ? group->programTypeId : 0;
        const bool isPrimary = roleCombo->currentData().toInt() == 1;
        const std::uint32_t roleId =
            forwardingRoleCombo->currentData().toUInt();
        sc::ClientAccountInfo created;
        const auto result = admin_.createClientAccount(
            superAccount_.toStdString(), superPassword_.toStdString(),
            account.toStdString(), guid.toStdString(), groupId,
            password.toStdString(), displayEdit->text().toStdString(),
            &created, programTypeId, isPrimary, roleId);
        if (!result.ok()) {
            setErrorText(errorLabel, QString::fromStdString(result.message));
            return;
        }
        createdGroupId = created.groupId;
        createdAccount = QString::fromStdString(created.account);
        setErrorText(errorLabel, {});
        dialog.accept();
    });

    if (dialog.exec() != QDialog::Accepted) {
        return;
    }
    refreshAll();
    if (accountGroupFilter_) {
        const int index = accountGroupFilter_->findData(
            QVariant(static_cast<uint>(createdGroupId)));
        if (index >= 0) {
            const QSignalBlocker blocker(accountGroupFilter_);
            accountGroupFilter_->setCurrentIndex(index);
        }
        refreshAccounts();
    }
    selectRowByText(accountTable_, 0, createdAccount);
    updateActionStates();
    setStatus(QStringLiteral("已新建客户端账号 %1（分组 #%2）")
                  .arg(createdAccount)
                  .arg(createdGroupId));
}

void AdminConsoleWindow::deleteSelectedClientAccount() {
    if (!ensureReady()) {
        return;
    }
    const QString account = selectedText(accountTable_, 0);
    const std::uint32_t groupId =
        accountGroupFilter_ ? accountGroupFilter_->currentData().toUInt() : 0;
    if (account.isEmpty() || groupId == 0) {
        setStatus(QStringLiteral("请先在列表中选择要删除的客户端账号"), true);
        return;
    }
    const auto answer = QMessageBox::question(
        this, QStringLiteral("删除客户端账号"),
        QStringLiteral("确定删除分组 #%1 下的客户端账号“%2”？")
            .arg(groupId)
            .arg(account),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (answer != QMessageBox::Yes) {
        return;
    }
    const auto result = admin_.deleteClientAccount(
        superAccount_.toStdString(), superPassword_.toStdString(), groupId,
        account.toStdString());
    if (!result.ok()) {
        const QString message = QString::fromStdString(result.message);
        QMessageBox::warning(this, QStringLiteral("删除失败"), message);
        setStatus(QStringLiteral("删除客户端账号失败：%1").arg(message), true);
        return;
    }
    refreshAccounts();
    selectRowByText(accountTable_, 0, account);
    updateActionStates();
    setStatus(QStringLiteral("已删除客户端账号 %1").arg(account));
}
