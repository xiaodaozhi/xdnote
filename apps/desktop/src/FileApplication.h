#pragma once
#include "FileManager.h"
#include "Appearance.h"
#include "WindowGeometry.h"
#include "NavigationStore.h"
#include <QSet>
#include <QJsonArray>
#include <QPointer>
namespace xdnote {
class SingleFileWindow;
class WorkspaceWindow;
class SettingsWindow;
class AutoSaveController;
class RecoveryStore;
class UpdateController;
class FileApplication final : public QObject {
    Q_OBJECT
public:
    // HiddenNative is only for controlled probes. It preserves native Qt
    // windows and services without showing or activating the user's desktop.
    enum class Presentation { Visible, HiddenNative };
    explicit FileApplication(QObject *parent = nullptr, QString settingsPath = {}, Presentation presentation = Presentation::Visible);
    ~FileApplication() override;
    void open(const QString &path, SingleFileWindow *empty = nullptr);
    void openExternal(const QString &path);
    SettingsWindow *settingsWindow();
    SingleFileWindow *emptyWindow();
    WorkspaceWindow *workspaceWindow(const QString &root = {});
    void openInWorkspace(const QString &path, WorkspaceWindow *workspace);
    bool transferToWorkspace(SingleFileWindow *pane, WorkspaceWindow *target = nullptr);
    void activate();
    void requestQuit();
    void prepareForUpdate(std::function<void(bool)> ready);
    bool sealUpdateRecovery();
    void cancelUpdateHandoff();
    bool updateHandoffActive() const { return bool(m_updateReady); }
protected:
    bool eventFilter(QObject *target, QEvent *event) override;
private:
    SingleFileWindow *createWindow();
    Presentation m_presentation;
    WorkspaceWindow *createWorkspace();
    void activatePane(SingleFileWindow *pane);
    void trackWorkspaceRequest(const QUuid &intent, SingleFileWindow *pane, WorkspaceWindow *workspace);
    void chooseDirectory(WorkspaceWindow *owner);
    void chooseFile(WorkspaceWindow *owner, bool workspaceTab);
    void newDocument();
    void retryTransfers();
    void advanceQuit();
    void requestExit();
    void advanceUpdateHandoff();
    std::function<void(bool)> m_updateReady;
    QTimer m_updatePoll;
    bool m_updateFrozen = false;
    bool m_updateRecoverySealed = false;
    QList<QPair<QPointer<DocumentSession>, bool>> m_updateReadOnly;
    QList<QPair<QPointer<QWidget>, bool>> m_updateEnabled;
    void captureRecovery();
    void restoreSession();
    void discardPreviousSession();
    void refreshRecoveryActions();
    void updateRecoveryActions();
    void applyRestoredState(SingleFileWindow *pane,const QJsonObject &entry);
    RecoveryStore *m_recovery = nullptr;
    QTimer m_recoveryTimer;
    QHash<QString,QJsonObject> m_unrestored,m_liveRecovery;
    QHash<QUuid,QJsonObject> m_restoreRequests;
    QHash<QString, quint64> m_recoveryRevisions;
    QJsonArray m_lastSession;
    QStringList m_recoveryOrder;
    bool m_restoring = false;
    bool m_recoveryDismissed = false;
    bool m_confirmingRecoveryDiscard = false;
    QString m_recoveryError;
    void openDocumentLink(SingleFileWindow *source, const QString &target, quint64 revision);
    struct LinkNavigation {
        QPointer<SingleFileWindow> source;
        QPointer<WorkspaceWindow> workspace;
        std::shared_ptr<WorkspaceResourceReader> root;
        QString sourcePath, sourceIdentity, fragment;
        quint64 revision = 0;
        bool embedded = false, hasFragment = false;
        bool sourceLocation = false;
        QByteArray sourceSha256;
        QString locationIdentity;
        qsizetype locationStart = 0, locationEnd = 0;
    };
    bool validLinkSource(const LinkNavigation &navigation) const;
    Appearance m_appearance;
    WindowGeometryStore m_geometryStore;
    NavigationStore m_navigation;
    FileManager m_manager;
    QPointer<SettingsWindow> m_settings;
    AutoSaveController *m_autoSave = nullptr;
    UpdateController *m_updates = nullptr;
    QSet<SingleFileWindow *> m_windows;
    QSet<WorkspaceWindow *> m_workspaces;
    struct Transfer { QPointer<SingleFileWindow> pane; QPointer<WorkspaceWindow> target; bool explicitTarget; };
    QHash<QUuid, Transfer> m_transfers;
    QHash<QUuid, QPointer<SingleFileWindow>> m_requests;
    QHash<QUuid, QPointer<WorkspaceWindow>> m_workspaceRequests;
    QHash<QUuid, QPointer<SingleFileWindow>> m_documents;
    QHash<QUuid, LinkNavigation> m_linkNavigations;
    bool m_quitting = false;
    bool m_destroying = false;
};
}
