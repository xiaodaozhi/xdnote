#include "UpdateTaskGate.h"
#include "SingleFileWindow.h"
#include <QStandardPaths>
#include "DocumentSearch.h"
#include "Shortcuts.h"
#include "DocumentBreadcrumb.h"
#include <algorithm>
#include <QCryptographicHash>
#include <QCursor>
#include <QUrl>
#include "MarkdownReferences.h"
#include "MarkdownHeadings.h"
#include "MarkdownBridge.h"
#include "DocumentOutline.h"
#include "DocumentExport.h"
#include "Appearance.h"
#include "SharedWidgets.h"
#include "SourceEditor.h"
#include "MarkdownPreview.h"
#include "ScrollSyncController.h"
#include "WorkspaceResourceReader.h"
#include "WorkspacePath.h"
#include "ImageImport.h"
#include "FileService.h"
#include "VisualTokens.h"
#include "InputModality.h"
#include "Utf8Text.h"
#include "WindowGeometry.h"
#include "UiFonts.h"
#include <QActionGroup>
#include <QApplication>
#include <QButtonGroup>
#include <QCloseEvent>
#include <QDialog>
#include <QDir>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFutureWatcher>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QMimeData>
#include <QPainter>
#include <QScreen>
#include <QScrollArea>
#include <QStackedWidget>
#include <QSvgRenderer>
#include <QVBoxLayout>
#include <QKeyEvent>
#include <QtConcurrentRun>
#include <QWindow>
#include <QShowEvent>
#include <QProgressBar>
#include <QSplitter>
#include <QTextLayout>
#include <QGlyphRun>
#include <QRawFont>
#include <QtConcurrentRun>
#include <cmath>
#ifdef Q_OS_WIN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#endif

namespace xdnote {
namespace {
int token(const char *section, const char *key) { return visualTokens().value(section).toObject().value(key).toInt(); }
QJsonObject geometryTokens() { return visualTokens().value("windows").toObject().value("standalone").toObject(); }
struct LinkTargetResult {
    bool success = false; QString url, message, identity;
    DocumentSnapshot snapshot; QByteArray disk;
};
LinkTargetResult prepareWorkspaceLink(const std::shared_ptr<WorkspaceResourceReader> &root,
    const QString &documentPath, const QString &documentIdentity, const QString &targetPath, const QSet<QString> &openIdentities) {
    if (!root || !root->active()) return {false, {}, QStringLiteral("工作区授权已失效。")};
    const auto url = relativeWorkspaceUrl(documentPath, targetPath);
    if (!url.success) return {false, {}, QStringLiteral("所选文档不在当前工作区内。")};
    const auto source = root->inspect(documentPath);
    if (!source.ok() || source.identity != documentIdentity) return {false, {}, QStringLiteral("无法核验当前文档的位置或身份。")};
    const auto targetIdentity = root->inspect(targetPath);
    if (!targetIdentity.ok()) return {false, {}, QStringLiteral("无法核验所选文档的位置或身份。")};
    if (openIdentities.contains(targetIdentity.identity)) return {true, url.path, {}, targetIdentity.identity};
    const auto target = root->read(targetPath, FileService::DiskByteLimit);
    if (!target.ok()) return {false, {}, QStringLiteral("无法读取或核验所选文档，请检查位置、权限和大小。")};
    const bool bom = target.bytes.startsWith(QByteArray::fromHex("efbbbf"));
    const auto utf8 = bom ? target.bytes.mid(3) : target.bytes;
    bool valid = false; decodeUtf8Literal(utf8, &valid);
    if (!valid || utf8.contains('\0') || utf8.size() > FileService::SourceLimit)
        return {false, {}, QStringLiteral("所选文档不是受支持的 UTF-8 Markdown 文件。")};
    const auto sourceAgain = root->inspect(documentPath);
    const auto targetAgain = root->read(targetPath, FileService::DiskByteLimit);
    if (!root->active() || !sourceAgain.ok() || sourceAgain.identity != documentIdentity
        || !targetAgain.ok() || targetAgain.identity != target.identity || targetAgain.bytes != target.bytes)
        return {false, {}, QStringLiteral("工作区或所选文档已变化，请重新选择。")};
    return {true, url.path, {}, target.identity, {EditResult::Applied, utf8, 0, QUuid::createUuid()}, target.bytes};
}
QWidget *separator(QBoxLayout *layout, Appearance *appearance, QWidget *owner) {
    auto *line = new QWidget(owner); line->setFixedWidth(1); line->setFixedHeight(20);
    const auto refresh = [line, appearance] { line->setStyleSheet("background:" + appearance->color("border").name()); };
    QObject::connect(appearance, &Appearance::changed, line, refresh); refresh(); layout->addWidget(line); return line;
}
int ask(SingleFileWindow *owner, const QString &name, const QString &title, const QString &text,
        const QList<QPair<QString, int>> &actions, const QString &widthToken = "unsavedConfirmation") {
    auto *appearance = owner->appearance();
    const QPointer<QWidget> caller(owner->focusWidget());
    const auto size = visualTokens().value("windows").toObject().value(widthToken).toObject();
    const int width = qMin(size.value("preferredWidth").toInt(), qMax(200, owner->screen()->availableGeometry().width() - 32));
    SharedDialog dialog(appearance, owner->window(), width); dialog.setObjectName(name); dialog.setWindowTitle(title);
    auto *layout = new QVBoxLayout(dialog.surface()); layout->setContentsMargins(24, 20, 24, 24); layout->setSpacing(16);
    auto *top = new QHBoxLayout;
    if (name == "operationCloseConfirmation") { auto *spinner = new SharedSpinner(appearance, &dialog); spinner->setRunning(true); top->addWidget(spinner); }
    else { auto *symbol = new QLabel(&dialog); symbol->setPixmap(themedIcon(name == "conflictDialog" || name == "reloadConfirmation" ? "warning-filled" : "document", appearance->semantic("warning")).pixmap(QSize(24, 24), dialog.devicePixelRatioF())); top->addWidget(symbol); }
    top->addStretch(); auto *close = new SharedButton({}, "dialogClose", appearance, &dialog); close->setFixedWidth(32); close->setSymbol("close"); close->setAccessibleName(QStringLiteral("关闭对话框")); top->addWidget(close); QObject::connect(close, &QPushButton::clicked, &dialog, &QDialog::reject); layout->addLayout(top);
    auto *heading = new QLabel(title, &dialog); heading->setTextFormat(Qt::PlainText); heading->setWordWrap(true);
    auto font = heading->font(); font.setWeight(QFont::DemiBold); font.setPixelSize(visualTokens().value("typography").toObject().value("headings").toObject().value("dialog").toInt()); heading->setFont(font); layout->addWidget(heading);
    auto *body = new QLabel(text, &dialog); body->setTextFormat(Qt::PlainText); body->setWordWrap(true);
    body->setMinimumWidth(0); body->setTextInteractionFlags(Qt::TextSelectableByMouse);
    const int textHeight = QFontMetrics(body->font()).boundingRect(QRect(0, 0, width - 48, 100000), Qt::TextWordWrap, text).height();
    const int cap = qMax(80, owner->screen()->availableGeometry().height() / 3);
    if (textHeight > cap) {
        auto *scroll = new QScrollArea(&dialog); scroll->setFrameShape(QFrame::NoFrame); scroll->setWidgetResizable(true);
        body->setMinimumHeight(textHeight + 8); scroll->setWidget(body); scroll->setFixedHeight(cap); layout->addWidget(scroll);
    } else layout->addWidget(body);
    if (owner->document()) {
        auto *card = new QWidget(&dialog); card->setObjectName("dialogFile");
        auto *row = new QHBoxLayout(card); row->setContentsMargins(12, 10, 12, 10); row->setSpacing(12);
        auto *icon = new QLabel(card); icon->setPixmap(themedIcon("document", appearance->color("text")).pixmap(QSize(20, 20), dialog.devicePixelRatioF())); row->addWidget(icon);
        auto *details = new QVBoxLayout; details->setSpacing(4);
        auto *filename = new ElidedLabel(card); filename->setFullText(QFileInfo(owner->document()->path()).fileName()); details->addWidget(filename);
        auto *path = new ElidedLabel(card); auto pathFont = owner->font(); pathFont.setPixelSize(visualTokens().value("typography").toObject().value("secondary").toObject().value("size").toInt()); path->setFont(pathFont); path->setFullText(QFileInfo(owner->document()->path()).path()); path->setProperty("secondary", true); details->addWidget(path);
        row->addLayout(details, 1);
        if (owner->document()->dirty()) { auto *dirty = new QLabel(card); dirty->setObjectName("dialogDirtyIndicator"); dirty->setAccessibleName(QStringLiteral("有未保存的修改")); dirty->setPixmap(themedIcon("status-dirty", appearance->semantic("warning")).pixmap(QSize(12, 12), dialog.devicePixelRatioF())); row->addWidget(dirty); }
        layout->addWidget(card);
    }
    auto *buttons = new QHBoxLayout; buttons->setSpacing(8);
    auto add = [&](const QPair<QString, int> &entry) {
        auto *button = new SharedButton(entry.first, QStringLiteral("choice%1").arg(entry.second), appearance, &dialog);
        const bool destructive = entry.second == 2 && name == "reloadConfirmation";
        const bool primary = name == "conflictDialog" ? entry.second == 0 : entry.second == 1 || destructive;
        button->setProperty("primary", primary); button->setProperty("danger", destructive);
        button->setOutlined(!primary); buttons->addWidget(button);
        if (entry.second == 0) { button->setDefault(true); button->setFocus(Qt::OtherFocusReason); }
        QObject::connect(button, &QPushButton::clicked, &dialog, [&dialog, value = entry.second] { dialog.done(value); });
    };
    if (name == "unsavedConfirmation") {
        for (const auto &entry : actions) if (entry.second == 2) add(entry);
        buttons->addStretch();
        for (const int id : {0, 1}) for (const auto &entry : actions) if (entry.second == id) add(entry);
    } else {
        buttons->addStretch();
        for (const auto &entry : actions) if (entry.second == 0) add(entry);
        for (const auto &entry : actions) if (entry.second != 0) add(entry);
    }
    layout->addSpacing(4); layout->addLayout(buttons); dialog.adjustSize();
    const int result = dialog.exec(); InputModality::forApplication()->clear();
    if (caller && caller->isVisible() && caller->isEnabled()) caller->setFocus(Qt::PopupFocusReason);
    // Dialog teardown can perform another focus transition. Restore the target
    // after teardown too, without forcing activation over another application.
    QTimer::singleShot(0, owner, [caller] { if (caller && caller->isVisible() && caller->isEnabled()) caller->setFocus(Qt::PopupFocusReason); });
    return result;
}
}

class DocumentBody final : public QStackedWidget {
public:
    DocumentBody(Appearance *appearance, QWidget *parent) : QStackedWidget(parent), m_appearance(appearance) {
        setObjectName("documentBody");
        connect(appearance, &Appearance::changed, this, qOverload<>(&QWidget::update));
    }
    void setFormatRuleVisible(bool visible) { m_formatRuleVisible = visible; update(); }
protected:
    void paintEvent(QPaintEvent *event) override {
        QStackedWidget::paintEvent(event);
        const int margin = contentsMargins().right();
        if (!m_formatRuleVisible || margin <= 0) return;
        const int height = visualTokens().value("windows").toObject().value("main").toObject().value("sourceToolbarHeight").toInt();
        const int border = token("controls", "borderWidth");
        QPainter painter(this); painter.fillRect(QRect(width() - margin, height - border, margin, border), m_appearance->color("border"));
    }
private:
    Appearance *m_appearance;
    bool m_formatRuleVisible = false;
};

class SourceFormatBar final : public QWidget {
public:
    using QWidget::QWidget;
    void setCaption(QWidget *caption, QWidget *divider) {
        m_caption = caption;
        m_divider = divider;
        m_fullWidth = layout()->sizeHint().width();
        updateCaption();
    }
protected:
    void resizeEvent(QResizeEvent *event) override {
        QWidget::resizeEvent(event);
        if (m_caption) updateCaption();
    }
private:
    void updateCaption() {
        const bool showCaption = width() >= m_fullWidth;
        m_caption->setVisible(showCaption);
        m_divider->setVisible(showCaption);
    }
    QWidget *m_caption = nullptr;
    QWidget *m_divider = nullptr;
    int m_fullWidth = 0;
};

SingleFileWindow::SingleFileWindow(FileManager *manager, Appearance *appearance, WindowGeometryStore *geometryStore)
    : ApplicationWindow(appearance), m_manager(manager), m_appearance(windowAppearance()) {
    setObjectName("standaloneWindow"); setAttribute(Qt::WA_DeleteOnClose); setAcceptDrops(true);
#ifdef Q_OS_WIN
    // Qt must also know this window has no system caption. Otherwise QWidget's
    // client-size constraints can add the removed caption height back at minimum.
    setWindowFlag(Qt::FramelessWindowHint);
#endif
    const auto size = geometryTokens(); resize(size.value("defaultWidth").toInt(), size.value("defaultHeight").toInt());
    setMinimumSize(size.value("minWidth").toInt(), size.value("minHeight").toInt());
    QFont ui = uiFont();
    ui.setPixelSize(visualTokens().value("typography").toObject().value("ui").toObject().value("size").toInt()); setFont(ui);
    auto *layout = new QVBoxLayout(this); layout->setContentsMargins(0, 0, 0, 0); layout->setSpacing(0);
    m_header = new WindowTitleBar(m_appearance, this); setTitleBar(m_header); layout->addWidget(m_header);
    auto *toolbar = m_toolbar = new QWidget(this); toolbar->setObjectName("documentToolbar"); toolbar->setFixedHeight(size.value("toolbarHeight").toInt());
    auto *bar = new QGridLayout(toolbar); bar->setContentsMargins(16, 0, 16, 0); bar->setHorizontalSpacing(16); bar->setColumnStretch(0, 1); bar->setColumnStretch(2, 1);
    auto *location = new QWidget(toolbar); auto *pathRow = new QHBoxLayout(location); pathRow->setContentsMargins(0, 0, 0, 0); pathRow->setSpacing(8);
    m_pathButton = new SharedButton({}, "fileLocation", m_appearance, location); m_pathButton->setSymbol("folder-open"); m_pathButton->setOutlined(true);
    m_pathButton->setAccessibleName(QStringLiteral("在工作区打开")); m_pathButton->setToolTip(QStringLiteral("在工作区继续处理此文档")); m_pathButton->setSymbol("workspace"); connect(m_pathButton, &QPushButton::clicked, this, [this] { if (m_embedded) emit sidebarRequested(); else emit workspaceRequested(); }); m_pathButton->setFixedWidth(token("controls", "iconButtonHit")); pathRow->addWidget(m_pathButton);
    auto *pathMenu = new SharedMenu(m_appearance, m_pathButton); pathMenu->setObjectName("pathMenu"); pathMenu->setTitle(QStringLiteral("文件位置"));
    auto *copyPath = pathMenu->addAction(QStringLiteral("复制完整路径")); copyPath->setObjectName("copyPath");
    auto *reveal = pathMenu->addAction(QStringLiteral("打开所在文件夹")); reveal->setObjectName("revealFolder");
    connect(copyPath, &QAction::triggered, this, [this] { if (m_document) emit copyPathRequested(m_document->path()); });
    connect(reveal, &QAction::triggered, this, [this] { if (m_document) emit revealRequested(QFileInfo(m_document->path()).path()); });
    m_path = new ElidedLabel(location); auto pathFont = ui; pathFont.setPixelSize(visualTokens().value("typography").toObject().value("secondary").toObject().value("size").toInt()); m_path->setFont(pathFont); m_path->setObjectName("documentPath"); m_path->setProperty("secondary", true); pathRow->addWidget(m_path, 1); bar->addWidget(location, 0, 0);
    m_breadcrumb = new DocumentBreadcrumb(m_appearance, location); m_breadcrumb->setFont(pathFont); m_breadcrumb->hide(); pathRow->addWidget(m_breadcrumb, 1); location->setMinimumWidth(0);
    auto *modeBox = new SharedSegment(m_appearance, toolbar); modeBox->setObjectName("modeSwitch");
    auto *modes = new QButtonGroup(modeBox);
    const auto addMode = [&](const QString &text, const QString &name, ViewMode mode) {
        auto *button = new SharedButton(text, name, m_appearance, modeBox);
        button->setCheckable(true);
        modes->addButton(button, int(mode));
        modeBox->addButton(button);
        return button;
    };
    m_edit = addMode(QStringLiteral("编辑"), "editMode", ViewMode::Source);
    m_split = addMode(QStringLiteral("双栏"), "splitMode", ViewMode::Split);
    m_read = addMode(QStringLiteral("阅读"), "readMode", ViewMode::Reading);
    bar->addWidget(modeBox, 0, 1);
    auto *actions = new QWidget(toolbar); auto *right = new QHBoxLayout(actions); right->setContentsMargins(0, 0, 0, 0); right->setSpacing(8); right->addStretch();
    m_save = new SharedButton(QStringLiteral("保存"), "saveButton", m_appearance, actions); m_save->setProperty("primary", true); m_save->setMinimumWidth(m_save->sizeHint().width()); right->addWidget(m_save);
    auto*focus=new SharedButton({},"focusMode",m_appearance,actions);focus->setSymbol("focus");focus->setFixedWidth(32);focus->setToolTip(QStringLiteral("专注模式（F11）"));focus->setAccessibleName(QStringLiteral("切换专注模式"));right->addWidget(focus);
    m_exportButton=new SharedButton(QStringLiteral("导出"),"exportDocument",m_appearance,actions);m_exportButton->setOutlined(true);auto*exportMenu=new SharedMenu(m_appearance,m_exportButton);exportMenu->setObjectName("exportMenu");exportMenu->addAction(QStringLiteral("导出 HTML…"),this,[this]{chooseExport(false);});exportMenu->addAction(QStringLiteral("导出 PDF…"),this,[this]{chooseExport(true);});m_exportButton->setMenu(exportMenu);m_exportButton->setMinimumWidth(m_exportButton->sizeHint().width());right->addWidget(m_exportButton);
    auto *more = new SharedButton({}, "moreActions", m_appearance, actions); more->setSymbol("more"); more->setAccessibleName(QStringLiteral("文档操作")); more->setToolTip(QStringLiteral("文档操作")); more->setFixedWidth(token("controls", "iconButtonHit")); right->addWidget(more); bar->addWidget(actions, 0, 2);
    m_menu = new SharedMenu(m_appearance, more); m_menu->setObjectName("documentMenu"); m_menu->setTitle(QStringLiteral("文档操作"));
    auto action = [this](const QString &text, const QString &name, QKeySequence shortcut, auto callback) {
        auto *item = m_menu->addAction(text); item->setObjectName(name); if (!shortcut.isEmpty()) item->setShortcut(shortcut);
        bindShortcut(item,m_appearance->preferences(),name);item->setShortcutContext(Qt::WindowShortcut); addAction(item); connect(item, &QAction::triggered, InputModality::forApplication(), &InputModality::clear);
        connect(item, &QAction::triggered, this, callback); return item;
    };
    pathMenu->setParent(m_menu, pathMenu->windowFlags()); m_menu->addMenu(pathMenu);
    action(QStringLiteral("打开工作区…"), "openWorkspaceAction", {}, [this] { emit openDirectoryRequested(); });
    action(QStringLiteral("在工作区打开"), "transferWorkspaceAction", {}, [this] { emit workspaceRequested(); });
    action(QStringLiteral("打开…"), "openAction", QKeySequence::Open, [this] { chooseOpen(); });
    m_saveAction = action(QStringLiteral("保存"), "saveAction", QKeySequence::Save, [this] { if(m_document&&m_document->untitled()){chooseSaveAs();return;} if (m_document && !m_document->save() && m_document->conflict()) resolveConflict(); });
    m_saveAsAction = action(QStringLiteral("另存为…"), "saveAsAction", QKeySequence::SaveAs, [this] { chooseSaveAs(); });
    m_reloadAction = action(QStringLiteral("重新载入磁盘版本…"), "reloadAction", {}, [this] { reloadDisk(); });
    action(QStringLiteral("查找…"), "findAction", QKeySequence::Find, [this] { if(m_document)m_find->open(); });
    action(QStringLiteral("替换…"), "replaceAction", QKeySequence::Replace, [this] { if(m_document)m_find->open(true); });
    m_menu->addSeparator();
    m_undoAction = action(QStringLiteral("撤销"), "undoAction", QKeySequence::Undo, [this] { if (m_document) m_document->session()->undo(); });
    m_redoAction = action(QStringLiteral("重做"), "redoAction", QKeySequence::Redo, [this] { if (m_document) m_document->session()->redo(); });
    m_optimizeAction = action(QStringLiteral("优化 Markdown 格式"), "optimizeMarkdownAction", {}, [this] { optimizeMarkdown(); });
    m_imageImportAction = action(QStringLiteral("插入图片…"), "insertImageAction", {}, [this] { chooseImage(); });
    m_linkInsertAction = action(QStringLiteral("插入工作区文档链接…"), "insertWorkspaceLinkAction", {}, [this] { chooseWorkspaceDocumentLink(); });
    m_openLinkAction = action(QStringLiteral("打开光标处的文档链接"), "openDocumentLinkAction", QKeySequence(Qt::CTRL | Qt::Key_Return), [this] {
        if (!m_document || !m_editor) return;
        const auto snapshot = m_document->session()->snapshot();
        const auto analysis = analyzeMarkdownReferences(snapshot);
        if (!analysis.success || !analysis.complete) { reportHostMessage(QStringLiteral("当前文档暂时无法完整分析，请稍后重试。")); return; }
        const auto position = m_editor->send(SCI_GETCURRENTPOS);
        for (const auto &reference : analysis.references) if (reference.kind == MarkdownReference::Kind::Link && position >= reference.usage.start && position <= reference.usage.end) {
            activateDocumentLink(reference.target, snapshot.revision); return;
        }
        reportHostMessage(QStringLiteral("光标处没有可打开的文档链接。"));
    });
    m_referencesMenu = new SharedMenu(m_appearance, m_menu); m_referencesMenu->setTitle(QStringLiteral("工作区引用检查")); m_referencesMenu->setObjectName("workspaceReferencesMenu"); m_menu->addMenu(m_referencesMenu);
    connect(m_referencesMenu, &QMenu::aboutToShow, this, [this] { emit referencesRequested(m_referencesMenu); });
    m_menu->addSeparator();
    m_menu->addMenu(createAppearanceMenu(m_appearance, m_menu));
    action(QStringLiteral("设置…"), "settingsAction", {}, [this] { emit settingsRequested(); });
    m_outlineAction=action(QStringLiteral("文档大纲"),"outlineAction",{},[this]{toggleOutline();});m_outlineAction->setIcon(themedIcon("outline",m_appearance->color("text")));
    m_focusAction=action(QStringLiteral("专注模式"),"focusAction",QKeySequence(Qt::Key_F11),[this]{setFocusMode(!m_focusMode);});m_focusAction->setCheckable(true);connect(focus,&QPushButton::clicked,m_focusAction,&QAction::trigger);
    m_menu->addSeparator(); action(QStringLiteral("关闭文档"), "closeAction", QKeySequence::Close, [this] { close(); });
    action(QStringLiteral("退出 xdnote"), "quitAction", QKeySequence::Quit, [this] { emit quitRequested(); }); more->setMenu(m_menu);
    connect(modes, &QButtonGroup::idClicked, this, [this](int mode) { setViewMode(ViewMode(mode)); }); connect(m_save, &QPushButton::clicked, m_saveAction, &QAction::trigger); layout->addWidget(toolbar);
    m_focusBar=new QWidget(this);m_focusBar->setObjectName("focusControls");m_focusBar->setFixedHeight(40);auto*focusRow=new QHBoxLayout(m_focusBar);focusRow->setContentsMargins(16,4,16,4);focusRow->addStretch();auto*exitFocus=new SharedButton(QStringLiteral("退出专注"),"exitFocus",m_appearance,m_focusBar);exitFocus->setSymbol("focus-exit");exitFocus->setOutlined(true);focusRow->addWidget(exitFocus);connect(exitFocus,&QPushButton::clicked,this,[this]{setFocusMode(false);});m_focusBar->hide();layout->addWidget(m_focusBar);
    m_banner = new QWidget(this); m_banner->setObjectName("documentBanner"); auto *banner = new QHBoxLayout(m_banner); banner->setContentsMargins(16, 8, 16, 8); banner->setSpacing(8);
    m_noticeSymbol = new QLabel(m_banner); m_noticeSymbol->setFixedSize(20, 20); banner->addWidget(m_noticeSymbol);
    m_notice = new QLabel(m_banner); m_notice->setObjectName("documentNotice"); m_notice->setTextFormat(Qt::PlainText); m_notice->setWordWrap(true); m_notice->setMinimumWidth(0); m_notice->setTextInteractionFlags(Qt::TextSelectableByMouse); banner->addWidget(m_notice, 1);
    m_resolve = new SharedButton(QStringLiteral("处理"), "resolveConflict", m_appearance, m_banner); m_retry = new SharedButton(QStringLiteral("重试"), "retrySave", m_appearance, m_banner); m_later = new SharedButton(QStringLiteral("稍后"), "dismissNotice", m_appearance, m_banner);
    banner->addWidget(m_retry); banner->addWidget(m_resolve); banner->addWidget(m_later);
    m_noticeClose = new SharedButton({}, "closeNotice", m_appearance, m_banner); m_noticeClose->setSymbol("close"); m_noticeClose->setFixedWidth(32); m_noticeClose->setAccessibleName(QStringLiteral("关闭提示")); banner->addWidget(m_noticeClose);
    connect(m_noticeClose, &QPushButton::clicked, this, [this] {
        if (!m_navigationMessage.isEmpty() && m_notice->text() == m_navigationMessage) {
            m_navigationMessage.clear(); m_dismissedNotice.clear(); updateState(); return;
        }
        m_dismissedNotice = m_notice->text(); m_banner->hide();
    });
    connect(m_resolve, &QPushButton::clicked, this, [this] { if (m_document && m_document->conflict()) { if (m_document->dirty()) resolveConflict(); else reloadDisk(); } else if (!m_previewError.isEmpty() && m_document && !m_document->hasError()) m_preview->refresh(); else chooseSaveAs(); });
    connect(m_retry, &QPushButton::clicked, m_saveAction, &QAction::trigger);
    connect(m_later, &QPushButton::clicked, this, [this] { m_dismissedNotice = m_notice->text(); m_banner->hide(); }); layout->addWidget(m_banner);
    m_body = new DocumentBody(m_appearance, this);
#ifdef Q_OS_WIN
    // Keep the vertical scrollbar clear of the native right-edge resize hit.
    m_body->setContentsMargins(0, 0, 8, 0);
#endif
    auto *welcome = new QWidget(m_body); auto *welcomeLayout = new QVBoxLayout(welcome); welcomeLayout->setContentsMargins(40, 40, 40, 40);
    welcomeLayout->setSpacing(16); welcomeLayout->addStretch();
    m_openSpinner = new SharedSpinner(m_appearance, welcome); welcomeLayout->addWidget(m_openSpinner, 0, Qt::AlignHCenter);
    m_emptySymbol = new QLabel(welcome); welcomeLayout->addWidget(m_emptySymbol, 0, Qt::AlignHCenter);
    m_emptyTitle = new QLabel(welcome); m_emptyTitle->setObjectName("openStateTitle"); m_emptyTitle->setFont(uiFont(24)); m_emptyTitle->setAlignment(Qt::AlignCenter); welcomeLayout->addWidget(m_emptyTitle);
    m_empty = new QLabel(welcome); m_empty->setObjectName("openStateDetails"); m_empty->setAlignment(Qt::AlignCenter); m_empty->setWordWrap(true); m_empty->setTextFormat(Qt::PlainText); welcomeLayout->addWidget(m_empty);
    m_welcomeOpen = new SharedButton(QStringLiteral("选择文件…"), "welcomeOpen", m_appearance, welcome); m_welcomeOpen->setSymbol("folder-open"); m_welcomeOpen->setProperty("primary", true); connect(m_welcomeOpen, &QPushButton::clicked, this, &SingleFileWindow::chooseOpen);
    m_cancelOpen = new SharedButton(QStringLiteral("取消打开"), "cancelOpen", m_appearance, welcome); m_cancelOpen->setOutlined(true); connect(m_cancelOpen, &QPushButton::clicked, this, [this] { if (!m_intent.isNull()) emit cancelOpenRequested(m_intent); m_intent = {}; m_openPath.clear(); updateState(); });
    auto *workspaceOpen = new SharedButton(QStringLiteral("打开工作区…"), "welcomeWorkspace", m_appearance, welcome); workspaceOpen->setSymbol("workspace"); connect(workspaceOpen, &QPushButton::clicked, this, &SingleFileWindow::openDirectoryRequested); welcomeLayout->addWidget(workspaceOpen, 0, Qt::AlignHCenter);
    welcomeLayout->addWidget(m_welcomeOpen, 0, Qt::AlignHCenter); welcomeLayout->addWidget(m_cancelOpen, 0, Qt::AlignHCenter); welcomeLayout->addStretch(); m_body->addWidget(welcome); m_find=new DocumentSearch(m_appearance,this);layout->addWidget(m_find);connect(m_find,&DocumentSearch::locationRequested,this,[this](int start,int end){if(!m_document||!m_editor)return;auto *focus=QApplication::focusWidget();QPointer<QWidget> preserved=focus&&m_find->isAncestorOf(focus)?focus:nullptr;const auto snapshot=m_document->session()->snapshot();if(snapshot.result!=EditResult::Applied)return;const auto text=decodeUtf8Literal(snapshot.utf8);setEditing(true);m_editor->send(SCI_SETSEL,uptr_t(text.left(start).toUtf8().size()),sptr_t(text.left(end).toUtf8().size()));m_editor->send(SCI_SCROLLCARET);if(preserved)preserved->setFocus(Qt::OtherFocusReason);});connect(m_find,&DocumentSearch::dismissed,this,[this]{if(m_editor)m_editor->setFocus(Qt::OtherFocusReason);});layout->addWidget(m_body, 1);
    auto *footer = m_footer = new QWidget(this); footer->setObjectName("documentFooter"); footer->setFixedHeight(size.value("statusbarHeight").toInt());
    QFont secondary = ui; secondary.setPixelSize(visualTokens().value("typography").toObject().value("secondary").toObject().value("size").toInt()); footer->setFont(secondary);
    auto *foot = new QHBoxLayout(footer); foot->setContentsMargins(16, 0, 16, 0); foot->setSpacing(8);
    const int footerControlHeight = footer->height() - 2 * visualTokens()["controls"].toObject()["footerControlInset"].toInt();
    const auto addFooterText = [foot, footerControlHeight](QWidget *widget, int stretch = 0) {
        // Use the same text box for native labels and the custom zoom button.
        widget->setAttribute(Qt::WA_LayoutUsesWidgetRect);
        widget->setFixedHeight(footerControlHeight);
        foot->addWidget(widget, stretch, Qt::AlignVCenter);
    };
    m_statusIcon = new QLabel(footer); m_statusIcon->setFixedSize(16, 16);
    m_statusIcon->setAttribute(Qt::WA_LayoutUsesWidgetRect);
    foot->addWidget(m_statusIcon, 0, Qt::AlignVCenter);
    m_statusIcon->setObjectName("documentStatusIcon");
    m_saveSpinner = new SharedSpinner(m_appearance, footer); m_saveSpinner->setFixedSize(16, 16); foot->addWidget(m_saveSpinner, 0, Qt::AlignVCenter);
    m_status = new ElidedLabel(footer); m_status->setObjectName("documentStatus"); addFooterText(m_status, 1);
    m_cursor = new QLabel(footer); m_cursor->setObjectName("cursorPosition"); addFooterText(m_cursor); separator(foot, m_appearance, footer);
    m_encoding = new QLabel(footer); addFooterText(m_encoding); separator(foot, m_appearance, footer);
    auto *fileFormat = new QLabel("Markdown", footer); fileFormat->setObjectName("documentFormat"); addFooterText(fileFormat); separator(foot, m_appearance, footer);
    m_zoomButton = new SharedButton("100%", "contentZoom", m_appearance, footer); m_zoomButton->setProperty("footerControl", true); m_zoomButton->setAccessibleName(QStringLiteral("正文缩放，100%"));
    auto *zoomMenu = new SharedMenu(m_appearance, m_zoomButton); zoomMenu->setTitle(QStringLiteral("正文缩放")); auto *zoomGroup = new QActionGroup(zoomMenu);
    for (const int percent : {50, 75, 100, 125, 150, 200}) {
        auto *item = zoomMenu->addAction(QString::number(percent) + '%'); item->setCheckable(true); item->setChecked(percent == 100); zoomGroup->addAction(item);
        connect(item, &QAction::triggered, this, [this, percent] { setContentZoom(percent); });
    }
    m_zoomButton->setMenu(zoomMenu); addFooterText(m_zoomButton); layout->addWidget(footer);
    connect(m_appearance, &Appearance::changed, this, [this] { m_appearanceError.clear(); applyAppearance(); updateState(); });
    connect(m_appearance, &Appearance::preferenceFailed, this, [this](const QString &message) { m_appearanceError = message; updateState(); });
    m_appearanceError = m_appearance->error(); setWindowTitle(QStringLiteral("xdnote")); qApp->installEventFilter(this); applyAppearance(); updateState();
    m_geometry = new WindowGeometry(this, geometryStore, QStringLiteral("standalone"));
    connect(m_geometry, &WindowGeometry::geometryWarning, this, [this](const QString &message) { m_geometryError = message; updateState(); });
}

void SingleFileWindow::applyAppearance() {
    auto palette = this->palette(); palette.setColor(QPalette::Window, m_appearance->color("background")); palette.setColor(QPalette::Base, m_appearance->color("surface"));
    palette.setColor(QPalette::Text, m_appearance->color("text")); palette.setColor(QPalette::WindowText, m_appearance->color("text")); palette.setColor(QPalette::ButtonText, m_appearance->color("text"));
    palette.setColor(QPalette::Highlight, m_appearance->accentColor("soft")); palette.setColor(QPalette::HighlightedText, m_appearance->accentColor("softForeground")); setPalette(palette);
    setStyleSheet(QStringLiteral("QWidget#standaloneWindow,QDialog,QScrollArea,QScrollArea>QWidget>QWidget{background:%1;color:%2} QLabel{color:%2;background:transparent} QLabel[secondary=\"true\"]{color:%3} QWidget#documentToolbar,QWidget#formatToolbar,QWidget#previewToolbar,QWidget#documentFooter{background:%1;border-bottom:1px solid %4} QWidget#documentFooter{border-top:1px solid %4;border-bottom:0} QWidget#dialogFile{border:1px solid %4;border-radius:6px;background:%6} QWidget#documentBanner{background:%5;border-bottom:1px solid %4}")
        .arg(m_appearance->color("background").name(), m_appearance->color("text").name(), m_appearance->color("textSecondary").name(), m_appearance->color("border").name(), m_appearance->color("sidebar").name(), m_appearance->color("surface").name()) + QStringLiteral(" QWidget#documentFooter,QWidget#documentFooter QLabel,QWidget#documentFooter QPushButton{font-size:%1px}").arg(visualTokens()["typography"].toObject()["secondary"].toObject()["size"].toInt()) + themedScrollBars(m_appearance));
    const QHash<QString, QString> symbols{{"copyPath","copy"},{"revealFolder","folder-open"},{"openAction","folder-open"},{"saveAction","save"},{"saveAsAction","save-as"},{"reloadAction","refresh"},{"undoAction","undo"},{"redoAction","redo"},{"closeAction","close"},{"quitAction","exit"},{"theme-system","monitor"},{"theme-light","sun"},{"theme-dark","moon"},{"openWorkspaceAction","folder-open"},{"transferWorkspaceAction","workspace"},{"insertImageAction","image"},{"insertWorkspaceLinkAction","link"},{"openDocumentLinkAction","link"},{"settingsAction","settings"},{"outlineAction","outline"},{"focusAction","focus"}};
    for (auto *item : findChildren<QAction *>()) if (symbols.contains(item->objectName())) item->setIcon(themedIcon(symbols.value(item->objectName()), m_appearance->color("text")));
    for (auto *menu : findChildren<QMenu *>()) if (menu->objectName() == "appearanceMenu" || menu->objectName() == "accentMenu") menu->menuAction()->setIcon(themedIcon("palette", m_appearance->color("text")));
    applyNativeAppearance();
    if (m_footer && m_footer->parentWidget() != this) m_footer->setStyleSheet(styleSheet());
    update();
}
void SingleFileWindow::setLoading(const QString &path, const QUuid &intent) { m_intent = intent; m_openPath = path; m_openError.clear(); updateState(); }
void SingleFileWindow::showOpenError(const QString &path, const QString &message) { m_intent = {}; m_openPath = path; m_openError = message; updateState(); }
void SingleFileWindow::setDocument(FileDocument *document) {
    if (m_document) return;
    m_intent = {}; m_document = document;
    m_documentSurface = new QWidget(m_body); auto *documentRow = new QHBoxLayout(m_documentSurface); documentRow->setContentsMargins(0,0,0,0); documentRow->setSpacing(0); m_body->addWidget(m_documentSurface);
    m_outline = new DocumentOutline(m_appearance,m_documentSurface); m_outline->setFixedWidth(224); m_outline->setSession(document->session()); m_outline->hide(); documentRow->addWidget(m_outline);
    m_outlineDivider = new SharedSeparator(Qt::Vertical,m_appearance,m_documentSurface); m_outlineDivider->hide(); documentRow->addWidget(m_outlineDivider);
    connect(m_outline,&DocumentOutline::closeRequested,this,[this]{m_outlineWanted=false;m_outline->hide();m_outlineDivider->hide();});
    connect(m_outline,&DocumentOutline::headingActivated,this,[this](const QString&id,const QUuid&doc,quint64 revision){if(!m_document)return;const auto snapshot=m_document->session()->snapshot();if(snapshot.documentId==doc&&snapshot.revision==revision)navigateToHeading(id);});
    m_splitter = new DocumentSplitter(m_appearance, m_documentSurface); m_splitter->setObjectName("documentSplit"); documentRow->addWidget(m_splitter,1);
    m_previewPane = new QWidget(m_splitter); auto *previewLayout = new QVBoxLayout(m_previewPane); previewLayout->setContentsMargins(0, 0, 0, 0); previewLayout->setSpacing(0);
    m_previewHeading = new QWidget(m_previewPane); m_previewHeading->setObjectName("previewToolbar"); m_previewHeading->setFixedHeight(visualTokens().value("windows").toObject().value("main").toObject().value("sourceToolbarHeight").toInt()); auto *headingLayout = new QHBoxLayout(m_previewHeading); headingLayout->setContentsMargins(16, 0, 16, 0); headingLayout->addWidget(new QLabel(QStringLiteral("预览"), m_previewHeading));headingLayout->addStretch();auto*outline=new SharedButton({},"previewOutline",m_appearance,m_previewHeading);outline->setSymbol("outline");outline->setFixedWidth(32);outline->setAccessibleName(QStringLiteral("显示文档大纲"));outline->setToolTip(QStringLiteral("文档大纲"));headingLayout->addWidget(outline);connect(outline,&QPushButton::clicked,this,&SingleFileWindow::toggleOutline); previewLayout->addWidget(m_previewHeading);
    m_previewStack = new QStackedWidget(m_previewPane); previewLayout->addWidget(m_previewStack,1);
    m_preview = new MarkdownPreview(document->session(), m_previewStack, geometryTokens().value("readerPadding").toInt(), m_appearance); m_previewStack->addWidget(m_preview);
    connect(m_preview, &MarkdownPreview::copyTextRequested, this, &SingleFileWindow::copyTextRequested);
    m_previewFailure = new QWidget(m_previewStack); m_previewFailure->setObjectName("previewFailure"); auto *failure = new QVBoxLayout(m_previewFailure); failure->setContentsMargins(40, 40, 40, 40); failure->setSpacing(16); failure->addStretch();
    auto *failureIcon = new QLabel(m_previewFailure); failureIcon->setPixmap(themedIcon("error", m_appearance->semantic("error")).pixmap(40, 40)); failure->addWidget(failureIcon, 0, Qt::AlignHCenter);
    auto *failureTitle = new QLabel(QStringLiteral("无法显示预览"), m_previewFailure); failureTitle->setFont(uiFont(24)); failure->addWidget(failureTitle, 0, Qt::AlignHCenter);
    m_previewFailureText = new QLabel(m_previewFailure); m_previewFailureText->setTextFormat(Qt::PlainText); m_previewFailureText->setWordWrap(true); m_previewFailureText->setAlignment(Qt::AlignCenter); failure->addWidget(m_previewFailureText);
    auto *retryPreview = new SharedButton(QStringLiteral("重新生成预览"), "retryPreview", m_appearance, m_previewFailure); retryPreview->setSymbol("refresh"); retryPreview->setProperty("primary", true); failure->addWidget(retryPreview, 0, Qt::AlignHCenter); connect(retryPreview, &QPushButton::clicked, m_preview, &MarkdownPreview::refresh);
    auto *viewSource = new SharedButton(QStringLiteral("查看源文"), "viewSource", m_appearance, m_previewFailure); viewSource->setSymbol("code"); viewSource->setOutlined(true); failure->addWidget(viewSource, 0, Qt::AlignHCenter); connect(viewSource, &QPushButton::clicked, this, [this] { setViewMode(ViewMode::Source); }); failure->addStretch(); m_previewStack->addWidget(m_previewFailure);
    m_editorPage = new QWidget(m_splitter); auto *layout = new QVBoxLayout(m_editorPage); layout->setContentsMargins(0, 0, 0, 0); layout->setSpacing(0);
    auto *format = new SourceFormatBar(m_editorPage); format->setObjectName("formatToolbar"); format->setFixedHeight(visualTokens().value("windows").toObject().value("main").toObject().value("sourceToolbarHeight").toInt());
    auto *tools = new QHBoxLayout(format); tools->setContentsMargins(16, 0, 16, 0); tools->setSpacing(4);
    auto *labelSection = new QWidget(format); auto *labelLayout = new QHBoxLayout(labelSection);
    labelLayout->setContentsMargins(0, 0, token("controls", "formatLabelDividerGap") - tools->spacing(), 0); labelLayout->setSpacing(0);
    auto *formatLabel = new QLabel("Markdown", labelSection); formatLabel->setObjectName("formatLabel");
    formatLabel->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    labelLayout->addWidget(formatLabel); tools->addWidget(labelSection);
    auto *formatDivider = separator(tools, m_appearance, format);
    formatDivider->setObjectName("formatDivider");
    const QList<QPair<QString, QPair<QString, QString>>> formats{{"bold", {"**", "**"}}, {"italic", {"*", "*"}}, {"heading", {"## ", ""}}, {"link", {"[", "](url)"}}, {"checklist", {"- [ ] ", ""}}, {"code", {"`", "`"}}};
    const QStringList names{QStringLiteral("加粗"), QStringLiteral("斜体"), QStringLiteral("二级标题"), QStringLiteral("插入链接"), QStringLiteral("任务列表"), QStringLiteral("行内代码")};
    int index = 0;
    for (const auto &entry : formats) {
        auto *button = new SharedButton({}, QStringLiteral("format%1").arg(index), m_appearance, format); button->setSymbol(entry.first); button->setFixedWidth(token("controls", "iconButtonHit"));
        button->setAccessibleName(names[index]); button->setToolTip(names[index++]); m_formats.append(button);
        if (entry.first == "heading") {
            button->setProperty("showMenuIndicator", true); button->setFixedWidth(token("controls", "iconMenuButtonWidth"));
            button->setAccessibleName(QStringLiteral("标题级别")); button->setToolTip(QStringLiteral("选择一级至六级标题"));
            auto *headings = new SharedMenu(m_appearance, button); headings->setObjectName("headingMenu");
            for (int level = 1; level <= 6; ++level) { auto *item = headings->addAction(QStringLiteral("%1 级标题").arg(level)); item->setData(level); item->setIcon(themedIcon("heading", m_appearance->color("text"))); connect(item, &QAction::triggered, this, [this, level] {
                if (!m_document || !m_editing || !m_editor) return;
                const auto snapshot = m_document->session()->snapshot(); if (snapshot.result != EditResult::Applied) return;
                const auto lineNumber = m_editor->send(SCI_LINEFROMPOSITION, m_editor->send(SCI_GETCURRENTPOS));
                const auto start = m_editor->send(SCI_POSITIONFROMLINE, lineNumber);
                const auto end = m_editor->send(SCI_GETLINEENDPOSITION, lineNumber);
                const auto line = QByteArrayView(snapshot.utf8).sliced(start, end - start);
                int prefix = 0; while (prefix < qMin(6, int(line.size())) && line[prefix] == '#') ++prefix;
                if (!prefix || prefix >= line.size() || line[prefix] != ' ') prefix = 0; else ++prefix;
                const auto first = decodeUtf8Literal(snapshot.utf8.left(start)).size();
                m_document->session()->replace(int(first), int(first + prefix), QString(level, '#') + ' ', snapshot.revision); m_editor->setFocus(Qt::OtherFocusReason);
            }); } button->setMenu(headings);
        } else connect(button, &QPushButton::clicked, this, [this, wrap = entry.second] { wrapSelection(wrap.first, wrap.second); }); tools->addWidget(button);
    }
    tools->addStretch(); layout->addWidget(format);
    format->setCaption(labelSection, formatDivider);
    m_editor = new SourceEditor(document->session(), m_editorPage, m_appearance); m_editor->setObjectName("sourceEditor");m_find->setSession(document->session());
    connect(m_editor, &SourceEditor::imagePasteRequested, this, [this](const QImage &image) { importClipboardImage(image); });
    m_editor->send(SCI_SETMARGINWIDTHN, 0, m_appearance->preferences()->value("editor", "lineNumbers").toBool() ? token("controls", "lineNumberWidth") : 0); m_editor->send(SCI_SETMARGINTYPEN, 0, SC_MARGIN_NUMBER);
    const auto bytes = document->session()->snapshot().utf8; const int lf = int(bytes.indexOf('\n')), cr = int(bytes.indexOf('\r'));
    m_editor->send(SCI_SETEOLMODE, cr >= 0 && (lf < 0 || cr < lf) ? (lf == cr + 1 ? SC_EOL_CRLF : SC_EOL_CR) : SC_EOL_LF);
    connect(m_editor, &ScintillaEditBase::updateUi, this, [this] { updateCaret(); });
    layout->addWidget(m_editor, 1); m_splitter->insertWidget(0, m_editorPage); m_splitter->addWidget(m_previewPane); m_splitter->setSizes({500, 500});
    m_scrollSync = new ScrollSyncController(m_editor, m_preview, this);
    connect(document, &FileDocument::stateChanged, this, &SingleFileWindow::updateState); connect(document, &QObject::destroyed, this, &SingleFileWindow::updateState);
    connect(document, &FileDocument::operationFinished, this, [this](bool success) {
        const bool saving = m_observedSave; m_observedSave = false;
        if (saving && !success && m_document && m_document->hasError() && !m_document->automaticSave()) QTimer::singleShot(0, this, &SingleFileWindow::showSaveError);
        if (!m_closeAfterOperation) return; m_closeAfterOperation = false; if (success) QTimer::singleShot(0, this, [this] { close(); }); else emit closeCancelled();
    });
    connect(m_preview, &MarkdownPreview::previewError, this, [this](const QString &message) { m_previewError = message; updateState(); });
    connect(m_preview, &MarkdownPreview::previewPrepared, this, [this] { m_previewError.clear(); updateState(); });
    connect(m_preview, &MarkdownPreview::previewReady, this, [this] { m_previewError.clear(); updateState(); });
    connect(m_preview, &MarkdownPreview::documentLinkRequested, this, &SingleFileWindow::activateDocumentLink);
    connect(m_preview, &MarkdownPreview::fragmentNavigationMessage, this, [this](const QString &message) {
        m_navigationMessage = message; if (!message.isEmpty()) m_dismissedNotice.clear(); updateState();
    });
    const auto initialMode = m_embedded ? QString() : m_appearance->preferences()->value("desktop", "standaloneDefaultMode").toString();
    m_documentUiReady = true;
    setViewMode(initialMode == "split" ? ViewMode::Split : initialMode == "source" ? ViewMode::Source : ViewMode::Reading);
}
SingleFileWindow::~SingleFileWindow() {
    if(m_exportCancel)m_exportCancel->store(true);
    delete m_scrollSync; m_scrollSync = nullptr;
    for (const auto &image : m_importedImages) if (image.root) image.root->revoke();
    // QWidget's native close can deliver Hide from its base destructor. Stop
    // the controller while our UI members are still alive, before it can emit
    // geometryWarning back into an already destroyed derived object.
    if (m_localResourceRoot) m_localResourceRoot->revoke();
    if (m_geometry) { m_geometry->flush(); delete m_geometry; m_geometry = nullptr; }
    qApp->removeEventFilter(this);
    disconnect(m_appearance, nullptr, this, nullptr);
    if (m_document) disconnect(m_document, nullptr, this, nullptr);
    if (m_editor) disconnect(m_editor, nullptr, this, nullptr);
    if (m_preview) disconnect(m_preview, nullptr, this, nullptr);
    if (m_footer && m_footer->parentWidget() != this) delete m_footer;
}
QString SingleFileWindow::displayPath() const { return m_document ? m_document->untitled() ? m_document->recoveredDraft() ? QStringLiteral("恢复文档.md") : QStringLiteral("未命名.md") : m_document->path() : m_openPath; }
bool SingleFileWindow::canTransfer() const { return !m_imageImportPending && !m_prompting && !m_saveErrorDialog && m_document && !m_document->closed() && !m_document->saving() && !m_document->loading() && !m_document->session()->isBusy() && !m_document->session()->isComposing() && (!m_editor || !m_editor->dispatching()); }
bool SingleFileWindow::embedIn(QWidget *parent) {
    if (!parent || m_embedded || (m_document && !canTransfer())) return false;
    if (m_localResourceRoot) m_localResourceRoot->revoke();
    m_localResourceRoot.reset(); m_localResourcePath.clear();
    // Keep the view objects themselves: Scintilla selection/undo and the native
    // reader position are not reconstructed from a second text buffer.
    if (m_geometry) { m_geometry->flush(); delete m_geometry; m_geometry = nullptr; }
    const auto selectionStart = m_editor ? m_editor->send(SCI_GETANCHOR) : 0, selectionEnd = m_editor ? m_editor->send(SCI_GETCURRENTPOS) : 0;
    const auto firstLine = m_editor ? m_editor->send(SCI_GETFIRSTVISIBLELINE) : 0, xOffset = m_editor ? m_editor->send(SCI_GETXOFFSET) : 0;
    const auto reading = m_preview ? m_preview->readingPosition() : QPointF();
    hide(); m_header->hide(); setMinimumSize(0, 0); setParent(parent, Qt::Widget); resetNativeFrame(); m_embedded = true;
    m_focusAction->setShortcut({});m_focusAction->setProperty("displayShortcut","F11");m_outlineWanted=false;if(m_outline)m_outline->hide();if(m_outlineDivider)m_outlineDivider->hide();
    m_pathButton->setSymbol("document"); m_pathButton->setOutlined(false); m_pathButton->setAccessibleName(QStringLiteral("切换工作区侧栏")); m_pathButton->setToolTip(QStringLiteral("显示或收起文件导航")); m_path->hide(); m_breadcrumb->show();
    if (auto *action = findChild<QAction *>("transferWorkspaceAction")) action->setVisible(false);
    if (m_editor) { m_editor->send(SCI_SETSEL, uptr_t(selectionStart), sptr_t(selectionEnd)); m_editor->send(SCI_SETFIRSTVISIBLELINE, uptr_t(firstLine)); m_editor->send(SCI_SETXOFFSET, uptr_t(xOffset)); }
    if (m_preview) m_preview->restoreReadingPosition(reading);
    updateState(); return true;
}

void SingleFileWindow::setWorkspaceResourceRoot(std::shared_ptr<WorkspaceResourceReader> root, const QString &path) {
    m_workspaceResourceRoot = std::move(root); m_workspaceResourcePath = path;
    syncPreviewResources();
    updateState();
}

QString SingleFileWindow::resourceDocumentPath() const {
    if (!m_document) return {};
    const auto base = m_embedded ? m_workspaceResourcePath : m_localResourcePath;
    return base.isEmpty() ? QString() : QDir(base).relativeFilePath(m_document->path());
}
void SingleFileWindow::activateDocumentLink(const QString &target, quint64 revision) {
    if (!m_document || m_document->closed()) return;
    const auto snapshot = m_document->session()->snapshot();
    if (snapshot.result != EditResult::Applied || snapshot.revision != revision) {
        reportHostMessage(QStringLiteral("文档已变化或正在输入，请重新打开链接。")); return;
    }
    m_navigationMessage.clear(); m_hostMessage.clear();
    if (target.startsWith('#')) {
        const auto resolved = resolveWorkspaceTarget(QStringLiteral("document.md"), target);
        if (resolved.success && resolved.hasFragment && !resolved.fragment.isEmpty()) navigateToHeading(resolved.fragment);
        else reportHostMessage(QStringLiteral("链接中的标题标识无效。"));
    } else emit documentLinkRequested(target, revision);
}
void SingleFileWindow::navigateToReference(const QString &identity, const QByteArray &sha256, qsizetype start, qsizetype end) {
    if (!m_document || m_document->closed()) return;
    const auto snapshot = m_document->session()->snapshot();
    if (snapshot.result != EditResult::Applied || m_document->identity() != identity
        || QCryptographicHash::hash(snapshot.utf8, QCryptographicHash::Sha256) != sha256 || start < 0 || end < start || end > snapshot.utf8.size()) {
        reportHostMessage(QStringLiteral("来源内容已变化，已打开文档；请重新检查引用后定位。")); return;
    }
    setEditing(true); if (m_editor) { m_editor->send(SCI_SETSEL, uptr_t(start), sptr_t(end)); m_editor->send(SCI_SCROLLCARET); m_editor->setFocus(Qt::OtherFocusReason); }
}
void SingleFileWindow::navigateToHeading(const QString &fragment) {
    if (!m_document || m_document->closed()) return;
    const auto snapshot = m_document->session()->snapshot(); const auto headings = analyzeMarkdownHeadings(snapshot);
    if (!headings.success) { reportHostMessage(QStringLiteral("当前输入或文档状态暂不支持标题定位，请稍后重试。")); return; }
    auto found = std::find_if(headings.headings.cbegin(), headings.headings.cend(), [&](const MarkdownHeading &heading) { return heading.id == fragment; });
    if (found == headings.headings.cend()) { m_navigationMessage = QStringLiteral("未找到标题：%1").arg(fragment.left(120)); m_dismissedNotice.clear(); updateState(); return; }
    m_hostMessage.clear(); m_navigationMessage.clear();
    if (m_editor) { m_editor->send(SCI_GOTOPOS, uptr_t(found->range.start)); m_editor->send(SCI_SCROLLCARET); }
    if (m_preview && m_mode != ViewMode::Source) m_preview->navigateToHeading(fragment, snapshot.revision);
    updateState();
}
void SingleFileWindow::syncPreviewResources() {
    if (!m_preview || !m_document || m_document->closed()) return;
    if (m_importedImageDocument != m_document->path()) {
        for (const auto &image : m_importedImages) if (image.root) image.root->revoke();
        m_importedImages.clear(); m_importedImageDocument = m_document->path();
    }
    QString base;
    std::shared_ptr<WorkspaceResourceReader> root;
    if (m_embedded) { base = m_workspaceResourcePath; root = m_workspaceResourceRoot; }
    else {
        base = QFileInfo(m_document->path()).absolutePath();
        if (base != m_localResourcePath) {
            if (m_localResourceRoot) m_localResourceRoot->revoke();
            m_localResourcePath = base;
            m_localResourceRoot = WorkspaceResourceReader::open(base).reader;
        }
        root = m_localResourceRoot;
    }
    const auto relative = base.isEmpty() ? QString() : QDir(base).relativeFilePath(m_document->path());
    m_preview->setResourceContext(std::move(root), relative, m_document->identity(), m_importedImages);
}
void SingleFileWindow::activateDocument() { if (m_document) { m_dismissedNotice.clear(); m_document->checkExternal(); } if (m_editing && m_editor) m_editor->setFocus(Qt::OtherFocusReason); }
void SingleFileWindow::setWorkspaceRoot(const QString &root) { m_workspaceRoot = root; m_breadcrumb->setDocumentPath(displayPath(), root); }
void SingleFileWindow::clearHostMessage(const QString &expected){if(m_hostMessage==expected)reportHostMessage({});}
void SingleFileWindow::reportHostMessage(const QString &message) { m_hostMessage = message; m_dismissedNotice.clear(); updateState(); }
void SingleFileWindow::setEditing(bool editing) { setViewMode(editing ? ViewMode::Source : ViewMode::Reading); }
void SingleFileWindow::setViewMode(ViewMode mode) {
    if (!m_document) { updateState(); return; }
    const bool fromReading = m_mode == ViewMode::Reading;
    m_mode = mode; m_editing = mode != ViewMode::Reading;
    if (m_scrollSync) m_scrollSync->setEnabled(mode == ViewMode::Split, fromReading);
    m_body->setCurrentWidget(m_documentSurface); m_editorPage->setVisible(mode != ViewMode::Reading); m_previewPane->setVisible(mode != ViewMode::Source); m_previewHeading->setVisible(mode == ViewMode::Split&&!m_focusMode); m_body->setFormatRuleVisible(mode != ViewMode::Reading&&!m_focusMode);if(auto*format=findChild<QWidget*>("formatToolbar"))format->setVisible(!m_focusMode);
    if (m_editing) m_editor->setFocus(Qt::OtherFocusReason); updateState();
}
void SingleFileWindow::setFocusMode(bool enabled){if(enabled&&(!m_document||m_document->closed()))return;if(m_focusMode==enabled)return;m_focusMode=enabled;m_toolbar->setVisible(!enabled);m_focusBar->setVisible(enabled);m_focusAction->setChecked(enabled);if(m_outline)m_outline->setVisible(!enabled&&!m_embedded&&m_outlineWanted);if(m_outlineDivider)m_outlineDivider->setVisible(!enabled&&!m_embedded&&m_outlineWanted);if(auto*format=findChild<QWidget*>("formatToolbar"))format->setVisible(!enabled);if(m_previewHeading)m_previewHeading->setVisible(!enabled&&m_mode==ViewMode::Split);if(m_document&&m_body)m_body->setFormatRuleVisible(!enabled&&m_mode!=ViewMode::Reading);emit focusModeChanged(enabled);}
void SingleFileWindow::keyPressEvent(QKeyEvent*e){if(e->key()==Qt::Key_Escape&&m_focusMode&&m_document&&!m_document->session()->isComposing()){setFocusMode(false);InputModality::forApplication()->clear();e->accept();return;}ApplicationWindow::keyPressEvent(e);}
void SingleFileWindow::toggleOutline(){if(!m_document)return;if(m_embedded){emit outlineRequested();return;}if(!m_outline)return;if(m_focusMode)setFocusMode(false);m_outlineWanted=!m_outlineWanted;m_outline->setVisible(m_outlineWanted);m_outlineDivider->setVisible(m_outlineWanted);}
void SingleFileWindow::chooseExport(bool pdf){
    if(!m_document||m_exporting)return;const auto snapshot=m_document->session()->snapshot();if(snapshot.result!=EditResult::Applied){reportHostMessage(QStringLiteral("当前文档正在处理，请稍后导出。"));return;}
    const QPointer<SingleFileWindow> alive(this);
    const QPointer<FileDocument> originalDocument = m_document;
    const QFileInfo sourceInfo(m_document->path());
    auto directory = sourceInfo.absolutePath();
    if (m_document->untitled()) {
        directory = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
        if (!QDir(directory).exists() || directory.isEmpty()) directory = QDir::homePath();
    }
    auto destination=QFileDialog::getSaveFileName(window(),pdf?QStringLiteral("导出 PDF"):QStringLiteral("导出 HTML"),QDir(directory).filePath(sourceInfo.completeBaseName())+(pdf?".pdf":".html"),pdf?QStringLiteral("PDF 文档 (*.pdf)"):QStringLiteral("HTML 文档 (*.html)"));
    if (!alive || !originalDocument || m_document != originalDocument || m_document->closed()) return;
    InputModality::forApplication()->clear();if(destination.isEmpty())return;if(QFileInfo(destination).suffix().isEmpty())destination+=pdf?".pdf":".html";
    if (m_manager->ownsDraftPath(destination)) { reportHostMessage(QStringLiteral("请选择临时草稿目录以外的位置导出。")); return; }
    const auto root=resourceRoot();const auto resourcePath=resourceDocumentPath();const auto identity=m_document->identity(),source=m_document->path(),title=QFileInfo(source).fileName();const auto authorized=m_importedImages;const auto reader=m_appearance->preferences()->section("reader");m_exportCancel=std::make_shared<std::atomic_bool>(false);const auto cancel=m_exportCancel;m_exporting=true;m_exportButton->setBusy(true);m_exportButton->setEnabled(false);auto *watcher = new QFutureWatcher<StagedExport>(this);
    connect(watcher, &QFutureWatcher<StagedExport>::finished, this, [this, watcher, destination, identity, cancel] {
        const auto staged = watcher->result();
        watcher->deleteLater();
        QString error = staged.error;
        if (cancel->load()) error = QStringLiteral("导出已取消");
        if (m_manager->ownsDraftPath(destination)) error = QStringLiteral("不能导出到临时草稿目录");
        if (error.isEmpty() && QFileInfo::exists(destination)) {
            const auto target = FileService::probe(destination);
            if (!target.file) error = target.problem.description();
            else {
                if (target.file->identity() == identity) error = QStringLiteral("导出不能覆盖原文");
                for (const auto *doc : m_manager->documents())
                    if (doc->identity() == target.file->identity()) error = QStringLiteral("导出不能覆盖正在编辑的文档，请选择其他位置。");
            }
        }
        if (error.isEmpty() && !staged.file->commit()) error = staged.file->errorString();
        m_exporting = false; m_exportButton->setBusy(false);
        m_exportButton->setEnabled(m_document && !m_document->closed());
        reportHostMessage(error.isEmpty() ? QStringLiteral("已导出至 %1").arg(QDir::toNativeSeparators(destination))
                                          : QStringLiteral("导出失败：%1").arg(error));
    });
    const auto font = uiFont(16);
    auto *commitThread = thread();
    watcher->setFuture(QtConcurrent::run([=] {
        const auto data = prepareDocumentExport(snapshot,title,root,resourcePath,identity,authorized,reader,cancel);
        return stageDocumentExport(data, destination, pdf, source, identity, font, commitThread, cancel);
    }));
}
void SingleFileWindow::setContentZoom(int percent) {
    m_zoom = qBound(50, percent, 200); m_zoomButton->setText(QString::number(m_zoom) + '%');
    m_zoomButton->setAccessibleName(QStringLiteral("正文缩放，%1%").arg(m_zoom));
    if (m_preview) m_preview->view()->setZoomFactor(m_zoom / 100.0); if (m_editor) m_editor->setTextZoom(m_zoom);
    for (auto *action : m_zoomButton->menu()->actions()) action->setChecked(action->text() == m_zoomButton->text());
}
void SingleFileWindow::updateCaret() {
    m_cursor->setVisible(m_editing && m_editor);
    if (!m_editor || !m_editing) return;
    const auto position = m_editor->send(SCI_GETCURRENTPOS);
    m_cursor->setText(QStringLiteral("行 %1，列 %2").arg(m_editor->send(SCI_LINEFROMPOSITION, uptr_t(position)) + 1).arg(m_editor->send(SCI_GETCOLUMN, uptr_t(position)) + 1));
}
void SingleFileWindow::updateState() {
    // Native events may synchronously notify the window while setDocument is
    // still constructing controls. The final call in setDocument applies the
    // accumulated state after all document widgets exist.
    if (m_document && !m_documentUiReady) return;
    syncPreviewResources();
    if (m_embedded) m_breadcrumb->setDocumentPath(displayPath(), m_workspaceRoot);
    emit viewStateChanged();
    const bool ready = m_document && !m_document->closed(); const bool busy = ready && (m_document->saving() || m_document->loading() || m_document->maintainingResources());
    m_exportButton->setEnabled(ready&&!m_exporting);m_focusAction->setEnabled(ready);m_outlineAction->setEnabled(ready);
    if (ready && m_document->saving()) m_observedSave = true;
    m_read->setEnabled(ready); m_edit->setEnabled(ready && !m_document->readOnly()); m_read->setChecked(m_mode == ViewMode::Reading); m_edit->setChecked(m_mode == ViewMode::Source); m_split->setEnabled(ready); m_split->setChecked(m_mode == ViewMode::Split);
    m_pathButton->setEnabled(ready); m_zoomButton->setEnabled(ready); m_save->setEnabled(ready && !busy && (m_document->dirty() || m_document->conflict() || m_document->untitled()) && (!m_document->readOnly() || m_document->conflict()));
    m_save->setProperty("primary", m_editing && ready && m_document->dirty()); m_save->setText(busy ? QStringLiteral("处理中…") : QStringLiteral("保存")); static_cast<SharedButton *>(m_save)->setBusy(busy); m_save->update();
    m_saveSpinner->setVisible(busy); m_saveSpinner->setRunning(busy); m_statusIcon->setVisible(!busy);
    m_saveAction->setEnabled(m_save->isEnabled()); m_saveAsAction->setEnabled(ready && !busy); m_reloadAction->setEnabled(ready && !busy && !m_document->untitled());
    m_imageImportAction->setEnabled(ready && m_editing && (m_document->untitled() || resourceRoot()) && !m_document->readOnly() && !busy && !m_imageImportPending);
    m_linkInsertAction->setEnabled(ready && m_editing && m_embedded && m_workspaceResourceRoot && !m_document->readOnly() && !busy && !m_linkInsertPending);
    m_openLinkAction->setEnabled(ready && m_editing && !busy);
    m_referencesMenu->menuAction()->setVisible(m_embedded);
    m_undoAction->setEnabled(ready && m_editing && !m_document->readOnly() && m_editor && m_editor->send(SCI_CANUNDO)); m_redoAction->setEnabled(ready && m_editing && !m_document->readOnly() && m_editor && m_editor->send(SCI_CANREDO));
    m_optimizeAction->setEnabled(ready && m_editing && !busy && !m_document->session()->isReadOnly()
        && !m_document->session()->isComposing());
    for (auto *button : m_formats) button->setEnabled(ready && !m_document->readOnly()); updateCaret();
    if (!ready) {
        const bool loading = !m_intent.isNull(), error = !m_openError.isEmpty();
        m_openSpinner->setVisible(loading); m_openSpinner->setRunning(loading); m_emptySymbol->setVisible(!loading);
        m_emptySymbol->setPixmap(themedIcon(error ? "error" : "folder-open", error ? m_appearance->semantic("error") : m_appearance->color("textSecondary")).pixmap(QSize(40, 40), devicePixelRatioF()));
        m_emptyTitle->setText(loading ? QStringLiteral("正在打开文档") : error ? QStringLiteral("无法打开文件") : QStringLiteral("打开 Markdown 文档"));
        m_welcomeOpen->setVisible(!loading); m_cancelOpen->setVisible(loading);
        m_header->setTitle(m_openPath.isEmpty() ? QStringLiteral("打开 Markdown 文档") : QFileInfo(m_openPath).fileName(), false); m_path->setFullText(m_openPath.isEmpty() ? QString() : QFileInfo(m_openPath).path());
        m_empty->setText(loading ? QFileInfo(m_openPath).fileName() : error ? m_openError + "\n\n" + m_openPath : QStringLiteral("从阅读开始，随时切换编辑。"));
        m_status->setFullText(loading ? QStringLiteral("正在打开…") : error ? QStringLiteral("打开失败") : QStringLiteral("请选择文档")); m_statusIcon->clear(); m_encoding->clear();
        const auto notice = m_appearanceError.isEmpty() ? m_geometryError : m_appearanceError;
        m_notice->setText(notice); m_banner->setVisible(!notice.isEmpty()); m_resolve->hide(); m_retry->hide(); m_later->hide(); return;
    }
    m_header->setTitle(QFileInfo(displayPath()).fileName(), m_document->dirty()); setWindowTitle(QFileInfo(displayPath()).fileName() + QStringLiteral("[*] — xdnote")); setWindowModified(m_document->dirty());
    m_path->setFullText(m_document->untitled() ? m_document->recoveredDraft() ? QStringLiteral("恢复副本 · 请另存为") : QStringLiteral("尚未保存 · 首次保存时选择位置") : QFileInfo(m_document->path()).path()); m_status->setFullText(m_document->statusText()); m_encoding->setText(m_document->bom() ? "UTF-8 BOM" : "UTF-8");
    const bool warning = m_document->dirty() || m_document->conflict(); const bool error = m_document->hasError();
    const auto statusColor = busy || (m_document->readOnly() && !error && !warning) ? m_appearance->color("textSecondary") : m_appearance->semantic(error ? "error" : warning ? "warning" : "success");
    m_statusIcon->setProperty("semanticColor", statusColor.name());
    m_statusIcon->setPixmap(themedIcon(busy ? "clock" : error ? "error-message" : warning ? "status-dirty" : m_document->readOnly() ? "lock" : "check-circle", statusColor).pixmap(QSize(16, 16), devicePixelRatioF()));
    auto message = m_document->message(); if (message.isEmpty()) message = m_document->session()->rejection();
    if (message.isEmpty()) message = m_appearanceError;
    if (message.isEmpty()) message = m_geometryError;
    if (message.isEmpty()) message = m_navigationMessage;
    if (message.isEmpty()) message = m_hostMessage;
    if (message.isEmpty() && m_document->readOnly()) message = QStringLiteral("此文件为只读，阅读不受影响。");
    m_notice->setText(message); const bool previewOnly = !m_previewError.isEmpty() && message == m_previewError;
    const bool appearanceOnly = !message.isEmpty() && (message == m_appearanceError || message == m_geometryError);
    m_banner->setVisible(!message.isEmpty() && message != m_dismissedNotice);
    const auto semantic = m_appearance->semantic(error ? "error" : m_document->conflict() || m_document->readOnly() ? "warning" : "error");
    auto tint = m_appearance->color("background"); tint.setRed((tint.red() * 9 + semantic.red()) / 10); tint.setGreen((tint.green() * 9 + semantic.green()) / 10); tint.setBlue((tint.blue() * 9 + semantic.blue()) / 10);
    m_banner->setStyleSheet(QStringLiteral("QWidget#documentBanner{background:%1;border-bottom:1px solid %2}").arg(tint.name(), m_appearance->color("border").name()));
    m_noticeSymbol->setPixmap(themedIcon(m_document->readOnly() ? "lock" : error ? "error-message" : "warning", semantic).pixmap(QSize(20, 20), devicePixelRatioF()));
    m_previewFailureText->setText(m_previewError); m_previewStack->setCurrentWidget(m_previewError.isEmpty() ? static_cast<QWidget *>(m_preview) : m_previewFailure);
    m_resolve->setText(m_document->conflict() ? (m_document->dirty() ? QStringLiteral("处理冲突") : QStringLiteral("重新载入")) : previewOnly ? QStringLiteral("重试预览") : QStringLiteral("另存为…"));
    m_resolve->setVisible(!appearanceOnly && (previewOnly || error || m_document->conflict() || m_document->readOnly())); m_resolve->setEnabled(!busy);
    m_retry->setVisible(error && !m_document->conflict() && !m_document->readOnly() && m_document->lastSave().problem.code != FileError::HardLinks && m_document->lastSave().status != SaveStatus::Uncertain); m_retry->setEnabled(!busy);
    m_later->setVisible(m_document->conflict() && !m_document->dirty());
    static_cast<SharedButton *>(m_edit)->setSymbol(m_document->readOnly() ? "lock" : QString()); m_edit->setToolTip(m_document->readOnly() ? QStringLiteral("文件只读，可另存为副本后编辑") : QStringLiteral("编辑 Markdown 源文"));
}
void SingleFileWindow::chooseOpen() {
    const auto path = QFileDialog::getOpenFileName(window(), QStringLiteral("打开 Markdown 文件"), {}, QStringLiteral("Markdown 文档 (*.md *.markdown);;所有文件 (*)"));
    InputModality::forApplication()->clear(); if (!path.isEmpty()) emit standaloneOpenRequested(path);
}
void SingleFileWindow::chooseSaveAs() {
    if (!m_document || m_document->saving() || m_document->loading()) return;
    const auto path = QFileDialog::getSaveFileName(window(), QStringLiteral("另存为"), m_document->untitled()?QDir::home().filePath(displayPath()):m_document->path(), QStringLiteral("Markdown 文档 (*.md *.markdown);;所有文件 (*)"));
    InputModality::forApplication()->clear(); if (!path.isEmpty()) m_document->saveAs(path);
}
void SingleFileWindow::showSaveError() {
    if (!m_document || m_document->closed() || !m_document->hasError() || m_saveErrorDialog) return;
    const auto result = m_document->lastSave();
    const bool uncertain = result.status == SaveStatus::Uncertain;
    const bool diskFull = result.problem.description().contains(QStringLiteral("空间不足"));
    const auto title = uncertain ? QStringLiteral("需要核对保存结果") : diskFull ? QStringLiteral("存储空间不足") : result.problem.code == FileError::Denied ? QStringLiteral("没有写入权限") : result.problem.code == FileError::InUse ? QStringLiteral("文件正在被占用") : result.problem.code == FileError::HardLinks ? QStringLiteral("请另存为独立文件") : QStringLiteral("未能保存文档");
    auto *dialog = new SharedDialog(m_appearance, window(), 480); m_saveErrorDialog = dialog; dialog->setObjectName("saveErrorDialog"); dialog->setWindowTitle(title); dialog->setAttribute(Qt::WA_DeleteOnClose);
    auto *layout = new QVBoxLayout(dialog->surface()); layout->setContentsMargins(24, 20, 24, 24); layout->setSpacing(16);
    auto *top = new QHBoxLayout; auto *symbol = new QLabel(dialog); symbol->setPixmap(themedIcon(uncertain ? "warning" : "error-message", m_appearance->semantic(uncertain ? "warning" : "error")).pixmap(24, 24)); top->addWidget(symbol); top->addStretch();
    auto *close = new SharedButton({}, "dialogClose", m_appearance, dialog); close->setSymbol("close"); close->setAccessibleName(QStringLiteral("关闭对话框")); top->addWidget(close); connect(close, &QPushButton::clicked, dialog, &QDialog::reject); layout->addLayout(top);
    auto *heading = new QLabel(title, dialog); auto headingFont=uiFont(18);headingFont.setWeight(QFont::DemiBold);heading->setFont(headingFont); heading->setTextFormat(Qt::PlainText); layout->addWidget(heading);
    auto *body = new QLabel(m_document->message(), dialog); body->setTextFormat(Qt::PlainText); body->setWordWrap(true); body->setTextInteractionFlags(Qt::TextSelectableByMouse);
    const int textHeight = QFontMetrics(body->font()).boundingRect(QRect(0, 0, 432, 100000), Qt::TextWordWrap, body->text()).height(), cap = qMax(80, screen()->availableGeometry().height() / 3);
    if (textHeight > cap) { auto *scroll = new QScrollArea(dialog); scroll->setFrameShape(QFrame::NoFrame); scroll->setWidgetResizable(true); body->setMinimumHeight(textHeight + 8); scroll->setWidget(body); scroll->setFixedHeight(cap); layout->addWidget(scroll); } else layout->addWidget(body);
    auto *file = new ElidedLabel(dialog); file->setObjectName("saveErrorFile"); file->setFullText(m_document->path()); layout->addWidget(file);
    if (uncertain) { auto *note = new QLabel(QStringLiteral("编辑内容仍保留在当前窗口。请先核对磁盘文件和恢复副本，再决定后续操作。"), dialog); note->setWordWrap(true); layout->addWidget(note); }
    auto *actions = new QHBoxLayout; actions->addStretch();
    if (!uncertain && result.problem.code != FileError::HardLinks && result.problem.code != FileError::Denied) {
        auto *retry = new SharedButton(QStringLiteral("重试"), "errorRetry", m_appearance, dialog); retry->setOutlined(true); actions->addWidget(retry);
        connect(retry, &QPushButton::clicked, this, [this, dialog] { dialog->accept(); QTimer::singleShot(0, this, [this] { if (m_document) m_document->save(); }); });
    }
    auto *saveAs = new SharedButton(QStringLiteral("另存为…"), "errorSaveAs", m_appearance, dialog); saveAs->setOutlined(true); actions->addWidget(saveAs); connect(saveAs, &QPushButton::clicked, this, [this, dialog] { dialog->accept(); QTimer::singleShot(0, this, &SingleFileWindow::chooseSaveAs); });
    auto *keep = new SharedButton(QStringLiteral("继续编辑"), "errorKeepEditing", m_appearance, dialog); keep->setProperty("primary", true); keep->setDefault(true); actions->addWidget(keep); connect(keep, &QPushButton::clicked, dialog, &QDialog::accept); layout->addLayout(actions);
    dialog->adjustSize(); dialog->open(); keep->setFocus(Qt::OtherFocusReason);
}
void SingleFileWindow::reloadDisk() {
    if (!m_document || m_document->saving() || m_document->loading()) return;
    if (m_document->dirty() && ask(this, "reloadConfirmation", QStringLiteral("使用磁盘上的版本？"), QStringLiteral("当前未保存的修改将被放弃。"), {{QStringLiteral("重新载入"), 2}, {QStringLiteral("取消"), 0}}, "externalConflict") != 2) return;
    m_document->reload();
}
void SingleFileWindow::resolveConflict() {
    if (!m_document || m_document->saving() || m_document->loading()) return;
    const int choice = ask(this, "conflictDialog", QStringLiteral("文件已被其他程序修改"), m_document->message(), {{QStringLiteral("保留当前编辑"), 0}, {QStringLiteral("重新载入"), 2}, {QStringLiteral("另存为…"), 1}}, "externalConflict");
    if (choice == 2) reloadDisk(); else if (choice == 1) chooseSaveAs();
}
void SingleFileWindow::wrapSelection(const QString &before, const QString &after) {
    if (!m_document || !m_editing || !m_editor) return;
    const auto snapshot = m_document->session()->snapshot(); if (snapshot.result != EditResult::Applied) return;
    const auto start = qsizetype(m_editor->send(SCI_GETSELECTIONSTART)), end = qsizetype(m_editor->send(SCI_GETSELECTIONEND));
    const auto first = decodeUtf8Literal(snapshot.utf8.left(start)), selected = decodeUtf8Literal(snapshot.utf8.mid(start, end - start));
    if (m_document->session()->replace(int(first.size()), int(first.size() + selected.size()), before + selected + after, snapshot.revision) == EditResult::Applied) {
        m_editor->send(SCI_SETSEL, uptr_t(start + before.toUtf8().size()), sptr_t(end + before.toUtf8().size())); m_editor->setFocus(Qt::OtherFocusReason);
    }
}

void SingleFileWindow::optimizeMarkdown() {
    if (!m_optimizeAction->isEnabled() || !m_editor) return;
    auto *session = m_document->session();
    const auto snapshot = session->snapshot();
    if (snapshot.result != EditResult::Applied) {
        session->reportRejection(snapshot.result);
        return;
    }

    std::size_t positions[2]{std::size_t(m_editor->send(SCI_GETANCHOR)), std::size_t(m_editor->send(SCI_GETCURRENTPOS))};
    auto buffer = xdnote_markdown_optimize(reinterpret_cast<const unsigned char *>(snapshot.utf8.constData()),
        std::size_t(snapshot.utf8.size()), &positions);
    const auto status = buffer.status;
    const QByteArray optimized(reinterpret_cast<const char *>(buffer.data), qsizetype(buffer.length));
    xdnote_markdown_free(&buffer);
    if (status != 0) {
        reportHostMessage(QStringLiteral("无法在当前文档大小或语法限制内完成格式优化。"));
        return;
    }

    const auto result = session->replace(0, int(decodeUtf8Literal(snapshot.utf8).size()),
        decodeUtf8Literal(optimized), snapshot.revision);
    if (result == EditResult::Applied) {
        m_editor->send(SCI_SETSEL, uptr_t(positions[0]), sptr_t(positions[1]));
        m_editor->setFocus(Qt::OtherFocusReason);
        reportHostMessage(QStringLiteral("已优化 Markdown 格式，可撤销。"));
    } else if (result == EditResult::Unchanged) {
        reportHostMessage(QStringLiteral("没有可安全优化的 Markdown 格式。"));
    }
}

void SingleFileWindow::chooseWorkspaceDocumentLink() {
    const auto path = QFileDialog::getOpenFileName(this, QStringLiteral("选择工作区文档"), m_workspaceResourcePath,
        QStringLiteral("Markdown 文档 (*.md *.markdown)"));
    if (!path.isEmpty()) insertWorkspaceDocumentLink(path, {}, true);
}

void SingleFileWindow::insertWorkspaceDocumentLink(const QString &targetPath, const QString &heading, bool chooseHeading) {
    auto reject = [this](const QString &message) { reportHostMessage(message); emit workspaceLinkFinished(false, message); };
    if (m_linkInsertPending) { reject(QStringLiteral("正在检查所选文档，请稍候。")); return; }
    if (!m_document || !m_editor || !m_editing || !m_embedded || !m_workspaceResourceRoot || m_workspaceResourcePath.isEmpty()) {
        reject(QStringLiteral("请先在工作区打开文档并切换到编辑模式。")); return;
    }
    const auto suffix = QFileInfo(targetPath).suffix().toLower();
    if (!QDir::isAbsolutePath(targetPath) || (suffix != "md" && suffix != "markdown")) {
        reject(QStringLiteral("请选择工作区内的 Markdown 文档。")); return;
    }
    QPointer<FileDocument> document = m_document; QPointer<DocumentSession> session = document->session();
    if (!session || document->closed() || document->saving() || document->loading() || session->isReadOnly()
        || session->isBusy() || session->isComposing() || session->isClosing()) {
        reject(QStringLiteral("文档当前无法编辑，请完成正在进行的操作后重试。")); return;
    }
    const auto snapshot = session->snapshot();
    if (!document || !session || snapshot.result != EditResult::Applied || document != m_document) {
        reject(QStringLiteral("无法取得当前文档的编辑位置。")); return;
    }
    const auto anchor = qsizetype(m_editor->send(SCI_GETANCHOR)), caret = qsizetype(m_editor->send(SCI_GETCURRENTPOS));
    const auto start = qMin(anchor, caret), end = qMax(anchor, caret);
    if (start < 0 || end > snapshot.utf8.size()) { reject(QStringLiteral("当前编辑位置无效。")); return; }
    const auto before = snapshot.utf8.left(start), selected = snapshot.utf8.mid(start, end - start);
    const auto beforeText = decodeUtf8Literal(before), selectedText = decodeUtf8Literal(selected);
    if (beforeText.toUtf8() != before || selectedText.toUtf8() != selected) { reject(QStringLiteral("当前编辑位置无效。")); return; }
    auto label = selectedText.isEmpty() ? QFileInfo(targetPath).fileName() : selectedText;
    if (label.contains('\n') || label.contains('\r') || label.contains(QChar(0x2028)) || label.contains(QChar(0x2029))) {
        reject(QStringLiteral("请选择单行文字作为链接名称。")); return;
    }
    label.replace("\\", "\\\\").replace("[", "\\[").replace("]", "\\]");
    const auto root = m_workspaceResourceRoot; const auto rootPath = m_workspaceResourcePath;
    const auto relativeDocument = QDir(rootPath).relativeFilePath(document->path());
    const auto relativeTarget = QDir(rootPath).relativeFilePath(QDir::cleanPath(targetPath));
    const auto identity = document->identity(); const int first = int(beforeText.size()), last = int(beforeText.size() + selectedText.size());
    const auto targetScope = document->scope();
    QSet<QString> openIdentities; for (auto *opened : m_manager->documents()) if (opened->scope() == targetScope) openIdentities.insert(opened->identity());
    m_linkInsertPending = true; m_hostMessage.clear(); updateState();
    auto *worker = new QFutureWatcher<LinkTargetResult>(this);
    connect(worker, &QFutureWatcher<LinkTargetResult>::finished, this,
        [this, worker, document, session, snapshot, root, rootPath, identity, relativeDocument, relativeTarget, anchor, caret, first, last, label, heading, chooseHeading, targetScope] {
        auto result = worker->result(); worker->deleteLater();
        if (!result.success) { m_linkInsertPending = false; reportHostMessage(result.message); emit workspaceLinkFinished(false, result.message); return; }
        QPointer<FileDocument> targetDocument;
        for (auto *opened : m_manager->documents()) if (opened->scope() == targetScope && opened->identity() == result.identity) { targetDocument = opened; break; }
        if (targetDocument && !targetDocument->closed() && targetDocument->session()) result.snapshot = targetDocument->session()->snapshot();
        const auto headings = analyzeMarkdownHeadings(result.snapshot);
        QString selected = heading;
        if (!headings.success) { m_linkInsertPending = false; const auto message = QStringLiteral("目标文档正在变化，暂时无法选择标题。"); reportHostMessage(message); emit workspaceLinkFinished(false, message); return; }
        if (chooseHeading) {
            SharedMenu menu(m_appearance, this); menu.setObjectName("workspaceLinkHeadingMenu");
            menu.addAction(QStringLiteral("链接到整个文档"))->setData(QString()); menu.addSeparator(); int count = 0;
            for (const auto &item : headings.headings) {
                if (++count > 512) { auto *more = menu.addAction(QStringLiteral("仅显示前 512 个标题，其余可手动填写片段")); more->setEnabled(false); break; }
                auto text = QStringLiteral("H%1  %2").arg(item.level).arg(item.title.left(90)); text.replace('&', "&&");
                menu.addAction(text)->setData(item.id);
            }
            if (!count) { auto *empty = menu.addAction(QStringLiteral("目标文档没有可用标题")); empty->setEnabled(false); }
            m_prompting = true; auto *choice = menu.exec(m_pathButton->mapToGlobal(QPoint(0, m_pathButton->height()))); m_prompting = false;
            if (!choice) { m_linkInsertPending = false; const auto message = QStringLiteral("已取消插入文档链接。"); reportHostMessage(message); emit workspaceLinkFinished(false, message); return; }
            selected = choice->data().toString();
        }
        if (!selected.isEmpty() && std::none_of(headings.headings.cbegin(), headings.headings.cend(), [&](const MarkdownHeading &item) { return item.id == selected; })) {
            m_linkInsertPending = false; const auto message = QStringLiteral("所选标题已不存在，请重新选择。"); reportHostMessage(message); emit workspaceLinkFinished(false, message); return;
        }
        if (!selected.isEmpty()) result.url += '#' + QString::fromLatin1(QUrl::toPercentEncoding(selected));
        auto *validation = new QFutureWatcher<bool>(this);
        connect(validation, &QFutureWatcher<bool>::finished, this,
            [this, validation, result, targetDocument, wasLive = bool(targetDocument), document, session, snapshot, root, rootPath, identity, anchor, caret, first, last, label, targetScope] {
        const bool validated = validation->result(); validation->deleteLater(); m_linkInsertPending = false;
        auto message = result.message; bool inserted = false;
        bool targetCurrent = validated && (!wasLive || (targetDocument && !targetDocument->closed() && targetDocument->session()));
        if (targetCurrent && targetDocument) {
            const auto targetSnapshot = targetDocument->session()->snapshot();
            targetCurrent = targetCurrent && !targetDocument->closed() && targetDocument->identity() == result.identity
                && targetSnapshot.result == EditResult::Applied && targetSnapshot.documentId == result.snapshot.documentId && targetSnapshot.revision == result.snapshot.revision;
        } else for (auto *opened : m_manager->documents()) if (opened->scope() == targetScope && opened->identity() == result.identity) {
            const auto targetSnapshot = opened->session()->snapshot(); targetCurrent = targetCurrent && targetSnapshot.result == EditResult::Applied && targetSnapshot.utf8 == result.snapshot.utf8;
        }
        if (targetCurrent) {
            bool current = !m_prompting && !m_saveErrorDialog && document && session && document == m_document && m_editor && m_editing
                && !document->closed() && !document->saving() && !document->loading() && document->identity() == identity
                && m_workspaceResourceRoot == root && m_workspaceResourcePath == rootPath && root->active()
                && !session->isReadOnly() && !session->isBusy() && !session->isComposing() && !session->isClosing();
            if (current) {
                const auto latest = session->snapshot();
                current = document && session && document == m_document && m_editor && m_editing && !document->closed()
                    && !document->saving() && !document->loading() && document->identity() == identity
                    && m_workspaceResourceRoot == root && m_workspaceResourcePath == rootPath && root->active()
                    && !session->isReadOnly() && !session->isBusy() && !session->isComposing() && !session->isClosing()
                    && latest.result == EditResult::Applied && latest.documentId == snapshot.documentId && latest.revision == snapshot.revision
                    && qsizetype(m_editor->send(SCI_GETANCHOR)) == anchor && qsizetype(m_editor->send(SCI_GETCURRENTPOS)) == caret;
            }
            if (current) {
                const auto edit = session->replace(first, last, QStringLiteral("[%1](%2)").arg(label, result.url), snapshot.revision);
                inserted = edit == EditResult::Applied;
                message = inserted ? QStringLiteral("文档链接已插入，文档修改尚未保存。")
                                   : QStringLiteral("无法插入文档链接：%1。").arg(resultDescription(edit));
            } else message = QStringLiteral("文档或插入位置已变化，未插入链接。请重新选择。");
        } else message = QStringLiteral("目标文档、标题或授权已变化，未插入链接。请重新选择。");
        if (message.isEmpty()) message = QStringLiteral("无法插入文档链接。");
        reportHostMessage(message); emit workspaceLinkFinished(inserted, message);
        });
        validation->setFuture(QtConcurrent::run([root, relativeDocument, relativeTarget, identity, result, live = bool(targetDocument)] {
            const auto source = root->inspect(relativeDocument), target = root->inspect(relativeTarget);
            if (!root->active() || !source.ok() || source.identity != identity || !target.ok() || target.identity != result.identity) return false;
            if (live) return true;
            const auto disk = root->read(relativeTarget, FileService::DiskByteLimit); return disk.ok() && disk.identity == result.identity && disk.bytes == result.disk;
        }));
    });
    worker->setFuture(QtConcurrent::run([root, relativeDocument, identity, relativeTarget, openIdentities] {
        return prepareWorkspaceLink(root, relativeDocument, identity, relativeTarget, openIdentities);
    }));
}

void SingleFileWindow::chooseImage() {
    const auto path = QFileDialog::getOpenFileName(this, QStringLiteral("选择图片"), {},
        QStringLiteral("图片 (*.png *.jpg *.jpeg *.gif *.bmp *.webp);;所有文件 (*)"));
    if (!path.isEmpty()) importImageFile(path);
}
void SingleFileWindow::importImageFile(const QString &path, const QString &destinationDirectory) { if (!path.isEmpty()) beginImageImport(path, {}, destinationDirectory); }
void SingleFileWindow::importClipboardImage(const QImage &image, const QString &destinationDirectory) { beginImageImport({}, image, destinationDirectory); }

void SingleFileWindow::beginImageImport(const QString &sourcePath, const QImage &bitmap, const QString &destinationDirectory) {
    auto reject = [this](const QString &message) { reportHostMessage(message); emit imageImportFinished(false, message); };
    if (m_imageImportPending) { reject(QStringLiteral("图片正在导入，请等待完成。")); return; }
    if (m_document && m_document->untitled() && m_editor && m_editing) {
        const auto prompt = m_document->recoveredDraft() ? QStringLiteral("另存恢复副本后插入图片") : QStringLiteral("保存文档后插入图片");
        const auto revision = m_document->session()->revision();
        const auto anchor = m_editor->send(SCI_GETANCHOR), cursor = m_editor->send(SCI_GETCURRENTPOS);
        QPointer<SingleFileWindow> alive(this);
        const QPointer<FileDocument> originalDocument = m_document;
        const auto path = QFileDialog::getSaveFileName(window(), prompt, QDir::home().filePath(displayPath()), QStringLiteral("Markdown 文档 (*.md *.markdown)"));
        if (!alive) return;
        InputModality::forApplication()->clear();
        if (path.isEmpty()) { reject(QStringLiteral("已取消插入图片。")); return; }
        if (!originalDocument || m_document != originalDocument || originalDocument->closed() || !originalDocument->saveAs(path)) { reject(QStringLiteral("未能保存文档，图片尚未插入。")); return; }
        m_imageImportPending = true;
        connect(m_document, &FileDocument::operationFinished, this, [this, reject, revision, anchor, cursor, sourcePath, bitmap, destinationDirectory](bool success) {
            m_imageImportPending = false;
            updateState();
            if (!success || !m_document || m_document->untitled() || !m_editor || m_document->session()->revision() != revision ||
                m_editor->send(SCI_GETANCHOR) != anchor || m_editor->send(SCI_GETCURRENTPOS) != cursor) {
                reject(QStringLiteral("文档未保存或插入位置已变化，请重新插入图片。")); return;
            }
            beginImageImport(sourcePath, bitmap, destinationDirectory);
        }, Qt::SingleShotConnection);
        return;
    }
    if (!m_document || !m_editor || !m_editing || !resourceRoot()) {
        reject(QStringLiteral("请先保存并打开文档，切换到编辑模式，再插入图片。")); return;
    }
    QPointer<FileDocument> document = m_document;
    QPointer<DocumentSession> session = document->session();
    if (!session || document->closed() || document->saving() || document->loading() || session->isReadOnly()
        || session->isBusy() || session->isComposing() || session->isClosing()) {
        reject(QStringLiteral("文档当前无法编辑，请完成正在进行的操作后重试。")); return;
    }
    const bool embedded = m_embedded;
    const auto documentRoot = resourceRoot(); const auto documentPath = document->path();
    auto root = documentRoot; QString rootPath = root->rootPath();
    if (!embedded) {
        const auto directory = destinationDirectory.isEmpty() ? QFileDialog::getExistingDirectory(this, QStringLiteral("选择图片保存目录"), QFileInfo(documentPath).absolutePath()) : destinationDirectory;
        if (directory.isEmpty()) { reject(QStringLiteral("已取消图片导入。")); return; }
        if (!QDir::isAbsolutePath(directory) || QDir::isAbsolutePath(QDir(QFileInfo(documentPath).absolutePath()).relativeFilePath(directory))) {
            reject(QStringLiteral("请选择可相对当前文档引用的同卷目录。")); return;
        }
        root = WorkspaceResourceReader::open(directory).reader;
        if (!root) { reject(QStringLiteral("无法核验所选图片目录。")); return; }
        rootPath = root->rootPath();
    }
    if (!document || !session || document != m_document || document->path() != documentPath || m_embedded != embedded
        || resourceRoot() != documentRoot || !documentRoot->active()) { reject(QStringLiteral("文档位置已变化，请重新导入图片。")); return; }
    const auto snapshot = session->snapshot();
    if (!document || !session || snapshot.result != EditResult::Applied || document != m_document) {
        reject(QStringLiteral("无法取得当前文档的编辑位置。")); return;
    }
    const auto anchor = qsizetype(m_editor->send(SCI_GETANCHOR));
    const auto caret = qsizetype(m_editor->send(SCI_GETCURRENTPOS));
    const auto start = qMin(anchor, caret), end = qMax(anchor, caret);
    if (start < 0 || end > snapshot.utf8.size()) { reject(QStringLiteral("当前编辑位置无效。")); return; }
    const auto before = snapshot.utf8.left(start), selected = snapshot.utf8.mid(start, end - start);
    const auto beforeText = decodeUtf8Literal(before), selectedText = decodeUtf8Literal(selected);
    if (beforeText.toUtf8() != before || selectedText.toUtf8() != selected) { reject(QStringLiteral("当前编辑位置无效。")); return; }
    const auto relativeDocument = QDir(documentRoot->rootPath()).relativeFilePath(document->path());
    const auto identity = document->identity();
    const int first = int(beforeText.size()), last = int(beforeText.size() + selectedText.size());
    m_imageImportPending = true; m_hostMessage.clear(); updateState();
    auto *worker = new QFutureWatcher<ImageImportResult>(this);
    connect(worker, &QFutureWatcher<ImageImportResult>::finished, this,
        [this, worker, document, session, snapshot, root, rootPath, documentRoot, documentPath, embedded, relativeDocument, identity, anchor, caret, first, last] {
        auto result = worker->future().takeResult(); worker->deleteLater();
        m_imageImportPending = false;
        auto &publication = result.publication;
        const auto actualPath = publication.path.isEmpty() ? QString() : QDir(rootPath).filePath(publication.path);
        const auto recoveryPath = publication.recoveryPath.isEmpty() ? QString() : QDir(rootPath).filePath(publication.recoveryPath);
        QString message = result.message;
        bool inserted = false;
        if (publication.status == WorkspaceWriteStatus::Committed || publication.status == WorkspaceWriteStatus::Reused) {
            WorkspacePathResult target;
            if (embedded) target = relativeWorkspaceUrl(relativeDocument, publication.path);
            else {
                const auto relative = QDir(QFileInfo(documentPath).absolutePath()).relativeFilePath(actualPath);
                QStringList parts; for (const auto &part : relative.split('/')) parts.append(part == ".." ? part : QString::fromLatin1(QUrl::toPercentEncoding(part)));
                target.success = !QDir::isAbsolutePath(relative); target.path = parts.join('/');
            }
            bool current = document && session && document == m_document && m_editor && m_editing
                && !document->closed() && !document->saving() && !document->loading()
                && document->identity() == identity && document->path() == documentPath && m_embedded == embedded && resourceRoot() == documentRoot
                && root->active() && !session->isReadOnly() && !session->isBusy() && !session->isComposing() && !session->isClosing();
            if (current) {
                const auto latest = session->snapshot();
                current = document && session && document == m_document && m_editor && m_editing && !document->closed()
                    && !document->saving() && !document->loading() && document->identity() == identity
                    && !session->isReadOnly() && !session->isBusy() && !session->isComposing() && !session->isClosing()
                    && root->active() && documentRoot->active() && m_embedded == embedded && resourceRoot() == documentRoot && document->path() == documentPath && latest.result == EditResult::Applied
                    && latest.documentId == snapshot.documentId && latest.revision == snapshot.revision
                    && qsizetype(m_editor->send(SCI_GETANCHOR)) == anchor && qsizetype(m_editor->send(SCI_GETCURRENTPOS)) == caret;
            }
            if (current && target.success) {
                const auto edit = session->replace(first, last, QStringLiteral("![图片](%1)").arg(target.path), snapshot.revision);
                inserted = edit == EditResult::Applied;
                publication.lease.reset();
                if (inserted && !embedded) {
                    m_importedImages.insert(target.path, {root, publication.path, result.imageIdentity, result.imageDigest}); m_importedImageDocument = documentPath;
                    syncPreviewResources();
                }
                if (inserted && embedded && m_preview) m_preview->refresh();
            }
            message = inserted
                ? QStringLiteral("图片已%1：%2。文档修改尚未保存。").arg(publication.status == WorkspaceWriteStatus::Reused ? QStringLiteral("复用") : QStringLiteral("导入"), actualPath)
                : QStringLiteral("图片位于 %1；文档或插入位置已变化，未插入引用。请检查后重试。").arg(actualPath);
        } else if (publication.status == WorkspaceWriteStatus::PublishedButUnverified) {
            message = QStringLiteral("图片写入结果无法确认，未插入引用。请检查：%1").arg(actualPath);
        }
        if (!recoveryPath.isEmpty()) message += QStringLiteral("\n请检查临时文件：%1").arg(recoveryPath);
        if (message.isEmpty()) message = QStringLiteral("图片导入失败，未插入引用。");
        publication.lease.reset();
        reportHostMessage(message); emit imageImportFinished(inserted, message);
    });
    worker->setFuture(QtConcurrent::run([root, documentRoot, relativeDocument, identity, sourcePath, bitmap, embedded] {
        return importWorkspaceImage(root, relativeDocument, identity, sourcePath, bitmap, embedded ? QStringLiteral("assets/images") : QString(), documentRoot);
    }));
}

bool SingleFileWindow::discardPreparedForUpdate() const {
    return m_updateDiscard && m_document && !m_document->closed() &&
        m_updateDiscardRevision == m_document->session()->revision();
}
bool SingleFileWindow::updatePreparationCurrent() const {
    if (m_prompting || m_saveErrorDialog || m_imageImportPending || m_linkInsertPending || m_exporting || !m_intent.isNull()) return false;
    if (!m_document || m_document->closed()) return true;
    if (m_updateSaving || m_document->saving() || m_document->loading() || m_document->maintainingResources() ||
        m_document->session()->isBusy() || m_document->session()->isComposing() || (m_editor && m_editor->dispatching())) return false;
    return !m_document->dirty() || discardPreparedForUpdate();
}
int SingleFileWindow::prepareUpdate() {
    if (m_prompting || m_saveErrorDialog || m_imageImportPending || m_linkInsertPending || m_exporting || !m_intent.isNull()) return 2;
    if (!m_document || m_document->closed()) return 1;
    if (m_updateSaving) {
        if (m_document->saving() || m_document->loading()) return 2;
        m_updateSaving = false;
        if (m_document->dirty() || m_document->hasError() || m_document->conflict()) return 0;
    }
    if (m_document->saving() || m_document->loading() || m_document->maintainingResources() || m_document->session()->isBusy() || m_document->session()->isComposing() || (m_editor && m_editor->dispatching())) return 2;
    if (!m_document->dirty()) return 1;
    const auto revision = m_document->session()->revision();
    if (m_updateDiscard && m_updateDiscardRevision == revision) return 1;
    const auto epoch = m_updatePreparationEpoch;
    m_prompting = true;
    const int choice = ask(this, "unsavedConfirmation", QStringLiteral("保存对文档的修改？"), QStringLiteral("未保存的修改会在关闭后丢失。"), {{QStringLiteral("保存"), 1}, {QStringLiteral("不保存"), 2}, {QStringLiteral("取消"), 0}});
    m_prompting = false;
    if (epoch != m_updatePreparationEpoch || !choice || !m_document) return 0;
    if (choice == 2) { if (m_document->session()->revision() != revision) return 0; m_updateDiscard = true; m_updateDiscardRevision = revision; return 1; }
    if (m_document->untitled()) { chooseSaveAs(); if (!m_document->saving()) return 0; }
    else if (!m_document->save()) { if (m_document->conflict()) resolveConflict(); return 0; }
    m_updateSaving = true;
    return 2;
}
void SingleFileWindow::closeEvent(QCloseEvent *event) {
    if (updateTasksBlocked()) { event->ignore(); return; }
    if (m_document && m_document->maintainingResources()) { reportHostMessage(QStringLiteral("正在维护工作区资源，请等待完成后关闭。")); event->ignore(); emit closeCancelled(); return; }
    if (m_imageImportPending) { reportHostMessage(QStringLiteral("图片正在导入，请等待完成后再关闭文档。")); event->ignore(); emit closeCancelled(); return; }
    if (m_prompting) { event->ignore(); return; }
    if (!m_document) { if (!m_intent.isNull()) emit cancelOpenRequested(m_intent); event->accept(); return; }
    if (m_document->closed()) { event->accept(); return; }
    if (m_document->session()->isComposing()) { m_document->session()->reportRejection(EditResult::Composing); event->ignore(); emit closeCancelled(); return; }
    if (m_document->saving() || m_document->loading()) {
        m_prompting = true;
        const int choice = ask(this, "operationCloseConfirmation", QStringLiteral("文件操作尚未结束"), QStringLiteral("可以等待操作结束后关闭，或取消本次关闭。"), {{QStringLiteral("等待后关闭"), 1}, {QStringLiteral("取消关闭"), 0}});
        m_prompting = false; m_closeAfterOperation = choice == 1;
        if (!m_closeAfterOperation) emit closeCancelled();
        else if (!m_document->saving() && !m_document->loading()) { m_closeAfterOperation = false; QTimer::singleShot(0, this, [this] { close(); }); }
        event->ignore(); return;
    }
    if (m_document->dirty()) {
        const auto revision = m_document->session()->revision(); m_prompting = true;
        const int choice = ask(this, "unsavedConfirmation", QStringLiteral("保存对文档的修改？"), QStringLiteral("未保存的修改会在关闭后丢失。"), {{QStringLiteral("保存"), 1}, {QStringLiteral("不保存"), 2}, {QStringLiteral("取消"), 0}});
        m_prompting = false;
        if (choice == 0 || !m_document || (choice == 2 && m_document->session()->revision() != revision)) { emit closeCancelled(); event->ignore(); return; }
        if (choice == 1) {
            m_closeAfterOperation = true; if(m_document->untitled()){chooseSaveAs();if(!m_document->saving()){m_closeAfterOperation=false;emit closeCancelled();}} else if (!m_document->save()) { m_closeAfterOperation = false; emit closeCancelled(); if (m_document->conflict()) resolveConflict(); }
            event->ignore(); return;
        }
    }
    if (m_manager->closeDocument(m_document)) event->accept(); else { event->ignore(); emit closeCancelled(); }
}
bool SingleFileWindow::eventFilter(QObject *target, QEvent *event) {
    auto *widget = qobject_cast<QWidget *>(target); if (!widget || (widget != this && !isAncestorOf(widget))) return QWidget::eventFilter(target, event);
    const bool sourceTarget = m_editor && (widget == m_editor || m_editor->isAncestorOf(widget));
    if (event->type() == QEvent::DragEnter || (sourceTarget && event->type() == QEvent::DragMove)) {
        auto *drag = static_cast<QDragMoveEvent *>(event);
        if (drag->mimeData()->hasUrls()) drag->acceptProposedAction(); else drag->ignore();
        if (sourceTarget || drag->mimeData()->hasUrls()) return true;
    }
    if (event->type() == QEvent::Drop) {
        auto *drop = static_cast<QDropEvent *>(event); const auto urls = drop->mimeData()->urls();
        if (sourceTarget && urls.size() == 1 && urls.first().isLocalFile()) {
            const auto path = urls.first().toLocalFile();
            static const QStringList suffixes{"png", "jpg", "jpeg", "gif", "bmp", "webp"};
            if (suffixes.contains(QFileInfo(path).suffix().toLower())) {
                const auto point = widget->mapTo(m_editor, drop->position().toPoint());
                const auto position = m_editor->send(SCI_POSITIONFROMPOINTCLOSE, uptr_t(point.x()), sptr_t(point.y()));
                if (position >= 0) m_editor->send(SCI_SETSEL, uptr_t(position), position);
                importImageFile(path); drop->acceptProposedAction(); return true;
            }
        }
        if (!urls.isEmpty() && urls.size() <= 16) { for (const auto &url : urls) if (url.isLocalFile()) emit openRequested(url.toLocalFile()); drop->acceptProposedAction(); return true; }
        if (sourceTarget) { drop->ignore(); return true; }
    }
    if (widget == this && event->type() == QEvent::WindowActivate && m_document) { m_dismissedNotice.clear(); m_document->checkExternal(); }
    if (widget == this && event->type() == QEvent::WindowStateChange) { m_header->updateWindowState(); QTimer::singleShot(0, this, &SingleFileWindow::applyNativeAppearance); }
    if (widget == this && (event->type() == QEvent::Resize || event->type() == QEvent::ScreenChangeInternal)) QTimer::singleShot(0, this, &SingleFileWindow::updateState);
    return QWidget::eventFilter(target, event);
}
}
