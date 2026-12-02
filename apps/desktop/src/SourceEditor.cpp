#include "SourceEditor.h"
#include <QTimer>
#include "Shortcuts.h"
#include <QWheelEvent>
#include <QMouseEvent>
#include "Utf8Text.h"
#include "DocumentSession.h"
#include "VisualTokens.h"
#include "Appearance.h"
#include "SharedWidgets.h"
#include "UiFonts.h"

#include <QAccessibleWidget>
#include <QColor>
#include <QFontDatabase>
#include <QInputMethodEvent>
#include <QKeyEvent>
#include <QScopedValueRollback>
#include <QThread>
#include <QApplication>
#include <QClipboard>
#include <QContextMenuEvent>
#include <QMimeData>
#include <QSet>

namespace xdnote {
namespace {
QString contents(SourceEditor *editor) {
    if (!editor || QThread::currentThread() != editor->thread() || !editor->session()) return {};
    const auto snapshot = editor->session()->snapshot();
    return snapshot.result == EditResult::Applied ? decodeUtf8Literal(snapshot.utf8) : QString();
}

int byteToUtf16(const QString &text, sptr_t offset) {
    const QByteArray bytes = text.toUtf8();
    if (offset < 0 || offset > bytes.size()) return -1;
    const auto prefix = bytes.left(qsizetype(offset));
    const QString decoded = decodeUtf8Literal(prefix);
    return decoded.toUtf8() == prefix ? int(decoded.size()) : -1;
}

void replaceAccessibleText(SourceEditor *view, int start, int end, const QString &value, bool wholeValue) {
    // revision() can flush pending edits and notify observers. Do not call it
    // before checking the owning thread, or from an invalid snapshot.
    if (!view || QThread::currentThread() != view->thread()) return;
    const QPointer<SourceEditor> guardedView(view);
    const QPointer<DocumentSession> session(view->session());
    if (!session) return;
    const auto snapshot = session->snapshot();
    if (!guardedView || !session || guardedView->session() != session) return;
    if (snapshot.result != EditResult::Applied) {
        session->reportRejection(snapshot.result);
        return;
    }
    if (wholeValue) { start = 0; end = int(decodeUtf8Literal(snapshot.utf8).size()); }
    session->replace(start, end, value, snapshot.revision);
}

class AccessibleSource final : public QAccessibleWidget, public QAccessibleTextInterface,
                               public QAccessibleEditableTextInterface {
public:
    explicit AccessibleSource(SourceEditor *editor) : QAccessibleWidget(editor, QAccessible::EditableText) {}
    SourceEditor *editor() const { return qobject_cast<SourceEditor *>(object()); }
    bool isValid() const override {
        auto *view = editor();
        return QAccessibleWidget::isValid() && view && view->session() && !view->session()->isClosing();
    }
    void *interface_cast(QAccessible::InterfaceType type) override {
        if (type == QAccessible::TextInterface) return static_cast<QAccessibleTextInterface *>(this);
        if (type == QAccessible::EditableTextInterface) return static_cast<QAccessibleEditableTextInterface *>(this);
        return QAccessibleWidget::interface_cast(type);
    }
    QAccessible::State state() const override {
        auto value = QAccessibleWidget::state();
        auto *view = editor();
        value.focusable = true;
        value.multiLine = true;
        value.readOnly = !view || !view->session() || view->session()->isReadOnly() || view->session()->isClosing();
        value.editable = !value.readOnly;
        return value;
    }
    QString text(QAccessible::Text role) const override {
        if (role == QAccessible::Value) return contents(editor());
        if (role == QAccessible::Description && editor() && editor()->session()) return editor()->session()->rejection();
        return QAccessibleWidget::text(role);
    }
    void setText(QAccessible::Text role, const QString &value) override {
        if (role != QAccessible::Value) { QAccessibleWidget::setText(role, value); return; }
        // All accessible writes, including whole-value replacement, are normal
        // undoable session commands. Qt's void setter cannot report native HRESULT.
        replaceAccessibleText(editor(), 0, 0, value, true);
    }
    int characterCount() const override { return contents(editor()).size(); }
    QString text(int start, int end) const override {
        const auto value = contents(editor());
        if (end == -1) end = value.size();
        if (start > end || !DocumentSession::utf16Boundary(value, start) || !DocumentSession::utf16Boundary(value, end)) return {};
        return value.mid(start, end - start);
    }
    void selection(int index, int *start, int *end) const override {
        *start = *end = -1;
        auto *view = editor();
        if (index != 0 || !view) return;
        const auto value = contents(view);
        *start = byteToUtf16(value, view->send(SCI_GETSELECTIONSTART));
        *end = byteToUtf16(value, view->send(SCI_GETSELECTIONEND));
    }
    int selectionCount() const override {
        auto *view = editor();
        return view && !view->send(SCI_GETSELECTIONEMPTY) ? 1 : 0;
    }
    void addSelection(int start, int end) override { setSelection(0, start, end); }
    void removeSelection(int index) override { if (index == 0) setCursorPosition(cursorPosition()); }
    void setSelection(int index, int start, int end) override {
        auto *view = editor();
        const auto value = contents(view);
        if (index != 0 || !view || !DocumentSession::utf16Boundary(value, start) || !DocumentSession::utf16Boundary(value, end)) return;
        view->setAccessibleSelection(uptr_t(value.left(start).toUtf8().size()), sptr_t(value.left(end).toUtf8().size()));
    }
    int cursorPosition() const override {
        auto *view = editor();
        return view ? byteToUtf16(contents(view), view->send(SCI_GETCURRENTPOS)) : -1;
    }
    void setCursorPosition(int position) override { setSelection(0, position, position); }
    QRect characterRect(int offset) const override {
        auto *view = editor();
        const auto value = contents(view);
        if (!view || !DocumentSession::utf16Boundary(value, offset)) return {};
        const auto byte = value.left(offset).toUtf8().size();
        const int x = int(view->send(SCI_POINTXFROMPOSITION, 0, byte));
        const int y = int(view->send(SCI_POINTYFROMPOSITION, 0, byte));
        const auto line = view->send(SCI_LINEFROMPOSITION, uptr_t(byte));
        const int height = qMax(1, int(view->send(SCI_TEXTHEIGHT, uptr_t(line))));
        const auto next = view->send(SCI_POSITIONAFTER, uptr_t(byte));
        const int nextX = int(view->send(SCI_POINTXFROMPOSITION, 0, next));
        return QRect(view->viewport()->mapToGlobal(QPoint(x, y)), QSize(qMax(1, nextX - x), height));
    }
    int offsetAtPoint(const QPoint &point) const override {
        auto *view = editor();
        if (!view) return -1;
        const auto local = view->viewport()->mapFromGlobal(point);
        if (!view->viewport()->rect().contains(local)) return -1;
        return byteToUtf16(contents(view), view->send(SCI_POSITIONFROMPOINTCLOSE, uptr_t(local.x()), local.y()));
    }
    void scrollToSubstring(int start, int end) override {
        auto *view = editor();
        const auto value = contents(view);
        if (!view || !DocumentSession::utf16Boundary(value, start) || !DocumentSession::utf16Boundary(value, end)) return;
        view->send(SCI_SCROLLRANGE, uptr_t(value.left(start).toUtf8().size()), sptr_t(value.left(end).toUtf8().size()));
    }
    QString attributes(int offset, int *start, int *end) const override {
        const auto value = contents(editor());
        if (!DocumentSession::utf16Boundary(value, offset)) { *start = *end = -1; return {}; }
        *start = 0; *end = value.size();
        return {};
    }
    void deleteText(int start, int end) override { replaceText(start, end, {}); }
    void insertText(int offset, const QString &value) override { replaceText(offset, offset, value); }
    void replaceText(int start, int end, const QString &value) override {
        replaceAccessibleText(editor(), start, end, value, false);
    }
};
}

void SourceEditor::installAccessibility() {
    static bool installed = false;
    if (installed) return;
    installed = true;
    QAccessible::installFactory([](const QString &, QObject *object) -> QAccessibleInterface * {
        if (auto *view = qobject_cast<SourceEditor *>(object)) return new AccessibleSource(view);
        return nullptr;
    });
}

SourceEditor::SourceEditor(DocumentSession *session, QWidget *parent, Appearance *appearance)
    : ScintillaEditBase(parent), m_appearance(appearance ? appearance : new Appearance(this)), m_session(session) {
    Q_ASSERT(session);
    session->attach(this);
    setObjectName(QStringLiteral("sourceEditor"));
    setAccessibleName(QStringLiteral("Markdown 源文"));
    setFrameShape(QFrame::NoFrame);
    send(SCI_SETCODEPAGE, SC_CP_UTF8);
    send(SCI_SETWRAPMODE, SC_WRAP_WORD);
    send(SCI_SETMARGINWIDTHN, 1, 0);
    // The parent window handles file drops through the session command
    // gateway. Scintilla's own popup remains disabled.
    send(SCI_USEPOPUP, SC_POPUP_NEVER);
    setAcceptDrops(true);
    viewport()->setAcceptDrops(true);
    auto font = sourceFont();
    setFont(font);
    const QByteArray family = font.family().toUtf8();
    send(SCI_STYLESETFONT, STYLE_DEFAULT, reinterpret_cast<sptr_t>(family.constData()));
    const auto source = visualTokens().value(QStringLiteral("typography")).toObject().value(QStringLiteral("source")).toObject();
    // Scintilla's public size API is in points; shared tokens are logical pixels.
    const qreal points = source.value(QStringLiteral("size")).toDouble() * 72.0 / logicalDpiY();
    send(SCI_STYLESETSIZEFRACTIONAL, STYLE_DEFAULT, qRound(points * 100));
    connect(m_appearance, &Appearance::changed, this, &SourceEditor::applyAppearance);
    connect(m_appearance->preferences(), &Preferences::changed, this, [this](const QString &section) { if (section == "editor") applyPreferences(); });
    connect(this, &ScintillaEditBase::modified, this, [this](Scintilla::ModificationFlags flags,
            Scintilla::Position position, Scintilla::Position, Scintilla::Position added) {
        if (!(int(flags) & (SC_MOD_INSERTTEXT | SC_MOD_DELETETEXT))) return;
        const int line = int(send(SCI_LINEFROMPOSITION, position));
        const int count = int(send(SCI_GETLINECOUNT));
        const int shift = int(added);
        if (count - shift != m_lineStates.size() || line >= m_lineStates.size()) {
            m_lineStates.clear(); m_firstDirty = 0; m_lastDirty = count - 1; return;
        }
        if (shift > 0) m_lineStates.insert(line + 1, shift, LineState{});
        else if (shift < 0) m_lineStates.remove(line + 1, -shift);
        if (line <= m_lastDirty) m_lastDirty += shift;
        const int first = qMax(0, line - 1);
        m_firstDirty = m_firstDirty < 0 ? first : qMin(first, m_firstDirty);
        m_lastDirty = qMax(m_lastDirty, line + qMax(shift, 0) + 1);
    });
    applyAppearance();
    applyPreferences();
    send(SCI_SETMARGINLEFT, 0, 16);
    setTextZoom(100);
    connect(session, &DocumentSession::stateChanged, this, [this] {
        send(SCI_SETREADONLY, !m_session || m_session->isReadOnly());
        QAccessible::State changed;
        changed.readOnly = true;
        changed.editable = true;
        QAccessibleStateChangeEvent event(this, changed);
        QAccessible::updateAccessibility(&event);
    });
    connect(session, &DocumentSession::changed, this, [this] {
        if (m_styleQueued) return;
        m_styleQueued = true;
        QTimer::singleShot(0, this, [this] {
            m_styleQueued = false;
            restyle();
            if (QAccessible::isActive()) {
                QAccessibleValueChangeEvent event(this, contents(this));
                QAccessible::updateAccessibility(&event);
            }
        });
    });
    connect(session, &QObject::destroyed, this, [this] { send(SCI_SETREADONLY, true); });
    send(SCI_SETREADONLY, session->isReadOnly());
    m_lastAnchor = send(SCI_GETANCHOR); m_lastCursor = send(SCI_GETCURRENTPOS);
    connect(this, &ScintillaEditBase::updateUi, this, [this](Scintilla::Update updated) {
        if (!(static_cast<int>(updated) & SC_UPDATE_SELECTION)) return;
        const auto anchor = send(SCI_GETANCHOR), cursor = send(SCI_GETCURRENTPOS);
        if (anchor == m_lastAnchor && cursor == m_lastCursor) return;
        m_lastAnchor = anchor; m_lastCursor = cursor; emit verticalNavigationRequested();
    });
}

void SourceEditor::setTextZoom(int percent) {
    m_textZoom = qBound(50, percent, 200);
    const auto source = m_appearance->preferences()->section("editor");
    const auto size = source.value("fontSize").toDouble() * m_textZoom / 100.0;
    const auto points = qRound(size * 72.0 / logicalDpiY() * 100);
    for (const auto style : {STYLE_DEFAULT, STYLE_LINENUMBER, 0, 1, 2, 3, 4, 5, 6, 7}) send(SCI_STYLESETSIZEFRACTIONAL, uptr_t(style), points);
    send(SCI_SETEXTRAASCENT, 0); send(SCI_SETEXTRADESCENT, 0);
    const int extra = qMax(0, qRound(size * source.value("lineHeight").toDouble()) - int(send(SCI_TEXTHEIGHT, 0)));
    send(SCI_SETEXTRAASCENT, extra / 2); send(SCI_SETEXTRADESCENT, extra - extra / 2);
}
void SourceEditor::acknowledgeNavigation() { m_lastAnchor = send(SCI_GETANCHOR); m_lastCursor = send(SCI_GETCURRENTPOS); }

void SourceEditor::applyPreferences() {
    auto values = m_appearance->preferences()->section("editor"); values.remove("autoSave");
    if (values == m_editorPreferences) return; m_editorPreferences = values;
    const auto firstLine = send(SCI_DOCLINEFROMVISIBLE, uptr_t(send(SCI_GETFIRSTVISIBLELINE)));
    const auto horizontal = send(SCI_GETXOFFSET);
    auto font = sourceFont(values["fontSize"].toInt());
    if (!values["fontFamily"].toString().isEmpty()) font.setFamily(values["fontFamily"].toString());
    setFont(font);
    const auto family = font.family().toUtf8();
    for (const auto style : {STYLE_DEFAULT, STYLE_LINENUMBER, 0, 1, 2, 3, 4, 5, 6, 7}) send(SCI_STYLESETFONT, uptr_t(style), reinterpret_cast<sptr_t>(family.constData()));
    send(SCI_SETWRAPMODE, values["wordWrap"].toBool() ? SC_WRAP_WORD : SC_WRAP_NONE);
    send(SCI_SETMARGINWIDTHN, 0, values["lineNumbers"].toBool() ? visualTokens()["controls"].toObject()["lineNumberWidth"].toInt() : 0);
    send(SCI_SETTABWIDTH, values["indentWidth"].toInt()); send(SCI_SETINDENT, values["indentWidth"].toInt());
    send(SCI_SETUSETABS, !values["useSpaces"].toBool()); setTextZoom(m_textZoom);
    send(SCI_SETFIRSTVISIBLELINE, uptr_t(send(SCI_VISIBLEFROMDOCLINE, uptr_t(firstLine))));
    send(SCI_SETXOFFSET, values["wordWrap"].toBool() ? 0 : uptr_t(horizontal));
}

void SourceEditor::applyAppearance() {
    setStyleSheet(themedScrollBars(m_appearance));
    const auto ref = [](const QColor &color) { return color.red() | (color.green() << 8) | (color.blue() << 16); };
    send(SCI_STYLESETFORE, STYLE_DEFAULT, ref(m_appearance->color("text")));
    send(SCI_STYLESETBACK, STYLE_DEFAULT, ref(m_appearance->color("background")));
    send(SCI_STYLECLEARALL);
    m_editorPreferences = {};
    send(SCI_STYLESETFORE, STYLE_LINENUMBER, ref(m_appearance->color("textSecondary")));
    send(SCI_STYLESETBACK, STYLE_LINENUMBER, ref(m_appearance->color("background")));
    send(SCI_STYLESETFORE, 1, ref(m_appearance->color("syntaxHeading"))); send(SCI_STYLESETBOLD, 1, true);
    send(SCI_STYLESETFORE, 2, ref(m_appearance->color("syntaxCode")));
    send(SCI_STYLESETFORE, 3, ref(m_appearance->color("textSecondary")));
    send(SCI_STYLESETFORE, 4, ref(m_appearance->color("syntaxHeading")));send(SCI_STYLESETFORE, 5, ref(m_appearance->color("syntaxCode")));send(SCI_STYLESETFORE, 6, ref(m_appearance->color("syntaxCode")));send(SCI_STYLESETFORE, 7, ref(m_appearance->color("textSecondary")));
    send(SCI_SETCARETFORE, ref(m_appearance->color("text")));
    // A selection foreground splits Scintilla's text runs at the selection edges.
    // Highlight the background so selected and unselected text share the same shaping.
    send(SCI_SETSELBACK, true, ref(m_appearance->accentColor("soft")));
    applyPreferences();
    m_lineStates.clear();
    restyle();
}
void SourceEditor::restyle() {
    if (!m_session || m_session->isClosing()) return;
    const int count = int(send(SCI_GETLINECOUNT));
    if (m_lineStates.size() != count) {
        m_lineStates.resize(count);
        m_firstDirty = 0; m_lastDirty = count - 1;
    }
    if (m_firstDirty < 0 || m_firstDirty >= count) return;
    auto state = m_firstDirty > 0 ? m_lineStates.at(m_firstDirty - 1) : LineState{};
    const auto style = [this](qsizetype first, qsizetype length, int number) {
        send(SCI_STARTSTYLING, uptr_t(first)); send(SCI_SETSTYLING, uptr_t(length), number);
    };
    static const QSet<QByteArray> keywords={"fn","let","mut","pub","use","struct","impl","return","if","else","for","while","const","class","function","import","from","def","true","false","null","None","int","void","auto","async","await","var","enum","match","break","continue","switch","case","export","static","namespace","public","private","bool"};
    for (int number = m_firstDirty; number < count; ++number) {
        const auto offset = send(SCI_POSITIONFROMLINE, number);
        const auto end = send(SCI_GETLINEENDPOSITION, number);
        const auto length = send(SCI_LINELENGTH, number);
        QByteArray line(length + 1, '\0');
        send(SCI_GETLINE, number, reinterpret_cast<sptr_t>(line.data()));
        line.resize(end - offset);
        style(offset, length, 0);
        const bool fenced = state.fence != 0;
        const char fence = state.fence < 0 ? '~' : '`';
        const int fenceCount = qAbs(state.fence);
        auto &blockComment = state.blockComment;

        const auto trimmed = line.trimmed();
        int ticks=0;if(!trimmed.isEmpty()&&(trimmed[0]=='`'||trimmed[0]=='~'))while(ticks<trimmed.size()&&trimmed[ticks]==trimmed[0])++ticks;
        if(ticks>=3&&(!fenced||(trimmed[0]==fence&&ticks>=fenceCount&&trimmed.mid(ticks).trimmed().isEmpty()))){style(offset,line.size(),2);if (fenced) state = {};
            else {
                state.fence = trimmed[0] == '~' ? -ticks : ticks;
                const auto language = trimmed.mid(ticks).trimmed().toLower();
                state.hashComments = language == "python" || language == "py" || language == "sh" || language == "bash";
            }}
        else if (fenced) {style(offset,line.size(),2);state.codeBytes = qMin(128 * 1024 + 1, state.codeBytes + int(line.size()));if(state.codeBytes<=128*1024){
            for(qsizetype at=0;at<line.size();){const auto start=at;int number=0;const char ch=line[at];
                if(blockComment||(ch=='/'&&at+1<line.size()&&line[at+1]=='*')){if(!blockComment)at+=2;blockComment=true;while(at<line.size()){if(at+1<line.size()&&line[at]=='*'&&line[at+1]=='/'){at+=2;blockComment=false;break;}++at;}number=7;}
                else if((ch=='/'&&at+1<line.size()&&line[at+1]=='/')||(ch=='#'&&state.hashComments)){at=line.size();number=7;}
                else if(ch=='\''||ch=='"'||ch=='`'){++at;bool escaped=false;while(at<line.size()){const char next=line[at++];if(!escaped&&next==ch)break;escaped=!escaped&&next=='\\';}number=5;}
                else if(ch>='0'&&ch<='9'){++at;while(at<line.size()&&((line[at]>='0'&&line[at]<='9')||(line[at]>='a'&&line[at]<='f')||(line[at]>='A'&&line[at]<='F')||line[at]=='.'||line[at]=='x'||line[at]=='_'))++at;number=6;}
                else if((ch>='a'&&ch<='z')||(ch>='A'&&ch<='Z')||ch=='_'||ch=='$'){++at;while(at<line.size()&&((line[at]>='a'&&line[at]<='z')||(line[at]>='A'&&line[at]<='Z')||(line[at]>='0'&&line[at]<='9')||line[at]=='_'||line[at]=='$'))++at;if(keywords.contains(line.mid(start,at-start)))number=4;}
                else ++at;if(number)style(offset+start,at-start,number);
            }
        }}
        else {
            int hashes = 0; while (hashes < line.size() && hashes < 7 && line[hashes] == '#') ++hashes;
            if (hashes > 0 && hashes <= 6 && line.size() > hashes && line[hashes] == ' ') style(offset, line.size(), 1);
            else if (line.startsWith('>')) style(offset, 1, 3);
            for (qsizetype start = line.indexOf('`'); start >= 0;) {
                const auto end = line.indexOf('`', start + 1); if (end < 0) break;
                style(offset + start, end - start + 1, 2); start = line.indexOf('`', end + 1);
            }
        }
        const bool converged = state == m_lineStates.at(number);
        m_lineStates[number] = state;
        if (number >= m_lastDirty && converged) break;
    }
    m_firstDirty = m_lastDirty = -1;
}

bool SourceEditor::compositionPending() const {
    return m_inIme || m_preedit || send(SCI_GETUNDOTENTATIVE) >= 0;
}
DocumentSession *SourceEditor::session() const { return m_session; }
void SourceEditor::contextMenuEvent(QContextMenuEvent *event) {
    if (!m_session || m_session->isClosing()) return;
    SharedMenu menu(m_appearance, this); menu.setObjectName("sourceContextMenu");
    auto add = [&](const QString &text, const QString &symbol, bool enabled, auto callback) { auto *item = menu.addAction(themedIcon(symbol, m_appearance->color("text")), text); item->setEnabled(enabled); if(m_appearance&&(symbol=="undo"||symbol=="redo"))bindShortcut(item,m_appearance->preferences(),symbol+"Action"); connect(item, &QAction::triggered, this, callback); return item; };
    const bool writable = !m_session->isReadOnly() && !m_session->isBusy() && !m_session->isComposing();
    add(QStringLiteral("撤销"), "undo", writable && send(SCI_CANUNDO), [this] { if (m_session) m_session->undo(); });
    add(QStringLiteral("重做"), "redo", writable && send(SCI_CANREDO), [this] { if (m_session) m_session->redo(); }); menu.addSeparator();
    const bool selected = !send(SCI_GETSELECTIONEMPTY);
    auto selectionCommand = [this](bool cut, bool paste) {
        if (!m_session) return; const auto snapshot = m_session->snapshot(); if (snapshot.result != EditResult::Applied) return;
        const auto start = qsizetype(send(SCI_GETSELECTIONSTART)), end = qsizetype(send(SCI_GETSELECTIONEND));
        const auto first = decodeUtf8Literal(snapshot.utf8.left(start)).size(); const auto text = decodeUtf8Literal(snapshot.utf8.mid(start, end - start));
        if (!paste) QApplication::clipboard()->setText(text);
        if (cut || paste) m_session->replace(int(first), int(first + text.size()), paste ? QApplication::clipboard()->text() : QString(), snapshot.revision);
    };
    add(QStringLiteral("剪切"), "cut", writable && selected, [selectionCommand] { selectionCommand(true, false); });
    add(QStringLiteral("复制"), "copy", selected, [selectionCommand] { selectionCommand(false, false); });
    add(QStringLiteral("粘贴"), "paste", writable, [this, selectionCommand] {
        const auto *mime = QApplication::clipboard()->mimeData();
        if (mime && mime->hasImage() && !mime->hasText()) emit imagePasteRequested(QApplication::clipboard()->image());
        else selectionCommand(false, true);
    }); menu.addSeparator();
    add(QStringLiteral("全选"), "select-all", true, [this] { send(SCI_SELECTALL); });
    menu.exec(event->reason() == QContextMenuEvent::Keyboard ? mapToGlobal(rect().center()) : event->globalPos()); event->accept();
}

void SourceEditor::inputMethodEvent(QInputMethodEvent *event) {
    if (!m_session || m_session->isClosing() || m_session->isBusy() || m_session->isReadOnly()) {
        if (m_session) m_session->reportRejection(m_session->isClosing() ? EditResult::Closing
            : m_session->isReadOnly() ? EditResult::ReadOnly : EditResult::Busy);
        event->accept(); return;
    }
    if (!DocumentSession::validText(event->commitString()) || !DocumentSession::validText(event->preeditString())) {
        m_session->reportRejection(EditResult::InvalidText); event->accept(); return;
    }
    {
        QScopedValueRollback<int> depth(m_inputDepth, m_inputDepth + 1);
        QScopedValueRollback<bool> ime(m_inIme, true);
        m_preedit = !event->preeditString().isEmpty();
        if (!event->commitString().isEmpty() && m_preedit) {
            QInputMethodEvent commit;
            commit.setCommitString(event->commitString(), event->replacementStart(), event->replacementLength());
            ScintillaEditBase::inputMethodEvent(&commit);
            QInputMethodEvent preedit(event->preeditString(), event->attributes());
            ScintillaEditBase::inputMethodEvent(&preedit);
        } else ScintillaEditBase::inputMethodEvent(event);
    }
    if (m_session) m_session->inputFinished();
}

void SourceEditor::keyPressEvent(QKeyEvent *event) {
    if (!m_session || m_session->isClosing() || m_session->isBusy()) { event->ignore(); return; }
    const auto key=QKeySequence(event->keyCombination());
    const auto shortcuts=m_appearance?m_appearance->preferences()->section("shortcuts"):shortcutDefaults();
    if(key==QKeySequence::fromString(shortcuts.value("undoAction").toString(),QKeySequence::PortableText)){m_session->undo();event->accept();return;}
    if(key==QKeySequence::fromString(shortcuts.value("redoAction").toString(),QKeySequence::PortableText)){m_session->redo();event->accept();return;}
    if(event->matches(QKeySequence::Undo)||event->matches(QKeySequence::Redo)){event->accept();return;}
    if (event->matches(QKeySequence::Paste)) {
        const auto *mime = QApplication::clipboard()->mimeData();
        if (mime && mime->hasImage() && !mime->hasText()) { emit imagePasteRequested(QApplication::clipboard()->image()); event->accept(); return; }
    }
    if (!DocumentSession::validText(event->text())) { m_session->reportRejection(EditResult::InvalidText); event->accept(); return; }
    {
        QScopedValueRollback<int> depth(m_inputDepth, m_inputDepth + 1);
        ScintillaEditBase::keyPressEvent(event);
    }
    if (m_session) m_session->inputFinished();
    if (QList<int>{Qt::Key_Up, Qt::Key_Down, Qt::Key_Left, Qt::Key_Right, Qt::Key_Home, Qt::Key_End, Qt::Key_PageUp, Qt::Key_PageDown}.contains(event->key())) emit verticalNavigationRequested();
}
void SourceEditor::wheelEvent(QWheelEvent *event) {
    ScintillaEditBase::wheelEvent(event);
    if (!(event->modifiers() & Qt::ShiftModifier) && (event->angleDelta().y() || event->pixelDelta().y())) emit verticalNavigationRequested();
}
void SourceEditor::setAccessibleSelection(uptr_t anchor, sptr_t cursor) {
    if (QThread::currentThread() != thread()) return;
    if (m_pointerSelection == PointerSelection::Pressed) m_pointerSelection = PointerSelection::Superseded;
    send(SCI_SETSEL, anchor, cursor);
}

void SourceEditor::mousePressEvent(QMouseEvent *event) {
    if (event->button() == Qt::LeftButton) m_pointerSelection = PointerSelection::Pressed;
    const QPointer<SourceEditor> alive(this); ScintillaEditBase::mousePressEvent(event);
    if (alive && event->button() == Qt::LeftButton) emit verticalNavigationRequested();
}
void SourceEditor::mouseMoveEvent(QMouseEvent *event) {
    if ((event->buttons() & Qt::LeftButton) && m_pointerSelection == PointerSelection::Superseded)
        m_pointerSelection = PointerSelection::Pressed;
    const QPointer<SourceEditor> alive(this); ScintillaEditBase::mouseMoveEvent(event);
    if (alive && (event->buttons() & Qt::LeftButton)) emit verticalNavigationRequested();
}
void SourceEditor::mouseReleaseEvent(QMouseEvent *event) {
    const bool preserveSelection = event->button() == Qt::LeftButton && m_pointerSelection == PointerSelection::Superseded;
    if (event->button() == Qt::LeftButton) m_pointerSelection = PointerSelection::Idle;
    if (!preserveSelection) {
        ScintillaEditBase::mouseReleaseEvent(event);
        return;
    }

    // Release Scintilla's pointer capture, then restore the selection that replaced the old gesture.
    const auto anchor = send(SCI_GETANCHOR);
    const auto cursor = send(SCI_GETCURRENTPOS);
    const QPointer<SourceEditor> alive(this);
    ScintillaEditBase::mouseReleaseEvent(event);
    if (alive && (send(SCI_GETANCHOR) != anchor || send(SCI_GETCURRENTPOS) != cursor))
        send(SCI_SETSEL, uptr_t(anchor), cursor);
}
}
