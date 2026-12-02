#pragma once

#include "ScintillaEditBase.h"
#include <QImage>
#include <QPointer>
#include <QJsonObject>

namespace xdnote {
class DocumentSession;
class Appearance;

class SourceEditor final : public ScintillaEditBase {
    Q_OBJECT
public:
    explicit SourceEditor(DocumentSession *session, QWidget *parent = nullptr, Appearance *appearance = nullptr);
    DocumentSession *session() const;
    bool compositionPending() const;
    bool dispatching() const { return m_inputDepth != 0; }
    static void installAccessibility();
    void setAccessibleSelection(uptr_t anchor, sptr_t cursor);
    void setTextZoom(int percent);
    void acknowledgeNavigation();

signals:
    void imagePasteRequested(QImage image);
    void verticalNavigationRequested();

protected:
    void inputMethodEvent(QInputMethodEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;

private:
    enum class PointerSelection { Idle, Pressed, Superseded };
    void applyAppearance();
    void applyPreferences();
    struct LineState {
        int fence = 0; // Positive for backticks, negative for tildes.
        int codeBytes = 0;
        bool hashComments = false, blockComment = false;
        bool operator==(const LineState &other) const {
            return fence == other.fence && codeBytes == other.codeBytes &&
                hashComments == other.hashComments && blockComment == other.blockComment;
        }
    };
    QVector<LineState> m_lineStates;
    int m_firstDirty = 0, m_lastDirty = 0;
    bool m_styleQueued = false;
    void restyle();
    QPointer<Appearance> m_appearance;
    QPointer<DocumentSession> m_session;
    int m_inputDepth = 0;
    bool m_preedit = false;
    bool m_inIme = false;
    int m_textZoom = 100;
    QJsonObject m_editorPreferences;
    qintptr m_lastAnchor = 0, m_lastCursor = 0;
    PointerSelection m_pointerSelection = PointerSelection::Idle;
};
}
