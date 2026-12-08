#include "GuiRuntime.h"
#include "DocumentSearch.h"
#include "DocumentExport.h"
#include "UiFonts.h"
#include <QBuffer>
#include <QtConcurrentRun>
#include "WorkspaceSearch.h"
#include "Appearance.h"
#include "SharedWidgets.h"
#include "RecoveryStore.h"
#include "Shortcuts.h"
#include "Preferences.h"
#include "FileManager.h"
#include "SingleFileWindow.h"
#include "WorkspaceWindow.h"
#include "SourceEditor.h"
#include "Scintilla.h"
#include "SystemIntegration.h"
#include "FileApplication.h"
#include <QAction>
#include <QJsonArray>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QInputMethodEvent>
#include <QTimer>
#include <QDialog>
#include <QFileDialog>
#include <QMenu>
#include <QLabel>
#include <QApplication>
#include <QTemporaryDir>
#include <QFile>
#include <QLineEdit>
#include <QPushButton>
#include <QSignalSpy>
#include <QtTest>
using namespace xdnote;
class ProductToolsTests final : public QObject {
    Q_OBJECT
private slots:
    void multipagePdfStagesBeforeCommitAndHonorsCancellation() {
        QTemporaryDir dir;
        const auto target = dir.filePath("large.pdf"), source = dir.filePath("large.md");
        QImage image(12, 12, QImage::Format_RGB32); image.fill(Qt::blue);
        QBuffer png; QVERIFY(png.open(QIODevice::WriteOnly)); QVERIFY(image.save(&png, "PNG"));
        DocumentExportData data;
        const QByteArray row = "<table><tr><td>one</td><td>two</td></tr></table><pre>code line</pre>"
            "<img src=\"data:image/png;base64," + png.data().toBase64() + "\">";
        data.html = "<html><body>" + row.repeated(90) + "</body></html>";
        auto cancel = std::make_shared<std::atomic_bool>(false);
        const auto font = uiFont(16); auto *gui = qApp->thread();
        auto stage = [=] { return stageDocumentExport(data, target, true, source, {}, font, gui, cancel); };
        bool processedUiEvent = false;
        QTimer::singleShot(0, this, [&processedUiEvent] { processedUiEvent = true; });
        auto future = QtConcurrent::run(stage);
        QTRY_VERIFY(future.isFinished()); QTRY_VERIFY(processedUiEvent);
        auto result = future.result();
        QVERIFY2(result.file, qPrintable(result.error));
        QCOMPARE(result.file->thread(), gui);
        QVERIFY(!QFileInfo::exists(target)); QVERIFY(result.file->commit());
        QFile pdf(target); QVERIFY(pdf.open(QIODevice::ReadOnly));
        const auto bytes = pdf.readAll(); pdf.close();
        QVERIFY(bytes.count("/Type /Page\n") > 1); QVERIFY(bytes.contains("%%EOF"));
        cancel->store(true);
        result = QtConcurrent::run(stage).result();
        QVERIFY(!result.file); QVERIFY(!result.error.isEmpty());
        QVERIFY(pdf.open(QIODevice::ReadOnly)); QCOMPARE(pdf.readAll(), bytes);
    }
    void draftExportSurvivesClose_data() {
        QTest::addColumn<bool>("recovered"); QTest::addColumn<bool>("pdf");
        QTest::newRow("new-html") << false << false;
        QTest::newRow("new-pdf") << false << true;
        QTest::newRow("recovered-html") << true << false;
        QTest::newRow("recovered-pdf") << true << true;
    }
    void draftExportSurvivesClose() {
        QFETCH(bool, recovered); QFETCH(bool, pdf);
        QTemporaryDir dir;
        const auto target = dir.filePath(pdf ? "output.pdf" : "output.html");
        {
            FileManager manager(nullptr, {}, false);
            if (recovered) manager.createDraft("export fixture", QUuid::createUuid());
            else manager.createUntitled(QUuid::createUuid());
            QTRY_COMPARE(manager.documents().size(), 1);
            auto *doc = manager.documents().first();
            if (!recovered) QCOMPARE(doc->session()->replace(0, 0, "export fixture", doc->session()->revision()), EditResult::Applied);
            SingleFileWindow window(&manager); window.setDocument(doc);
            QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
            QString suggested;
            QTimer::singleShot(0, &window, [&] {
                if (auto *dialog = qobject_cast<QFileDialog *>(qApp->activeModalWidget())) {
                    suggested = dialog->selectedFiles().value(0); dialog->selectFile(target);
                    QMetaObject::invokeMethod(dialog, "accept", Qt::QueuedConnection);
                }
            });
            window.findChild<QMenu *>("exportMenu")->actions().at(pdf ? 1 : 0)->trigger();
            QVERIFY(!suggested.isEmpty()); QVERIFY(!manager.ownsDraftPath(suggested));
            QVERIFY(manager.ownsDraftPath(QFileInfo(doc->path()).dir().filePath("output.html")));
            QTRY_VERIFY(QFileInfo::exists(target));
        }
        QFile file(target); QVERIFY(file.open(QIODevice::ReadOnly));
        const auto bytes = file.readAll();
        QVERIFY(pdf ? bytes.startsWith("%PDF-") && bytes.contains("%%EOF") : bytes.contains("export fixture"));
    }
    void imagePasteContinuesAfterSavingNewDocument() {
        QTemporaryDir dir;
        FileManager manager(nullptr, {}, false); manager.createUntitled(QUuid::createUuid());
        QTRY_COMPARE(manager.documents().size(), 1);
        auto *doc = manager.documents().first();
        SingleFileWindow window(&manager); window.setDocument(doc); window.setEditing(true);
        QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
        const auto target = dir.filePath("saved.md");
        QTimer::singleShot(0, &window, [target] {
            if (auto *dialog = qobject_cast<QFileDialog *>(qApp->activeModalWidget())) {
                dialog->selectFile(target); QMetaObject::invokeMethod(dialog, "accept", Qt::QueuedConnection);
            }
        });
        QImage image(8, 8, QImage::Format_RGB32); image.fill(Qt::blue);
        QSignalSpy finished(&window, &SingleFileWindow::imageImportFinished);
        window.importClipboardImage(image, dir.path());
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY2(finished.first().first().toBool(), qPrintable(finished.first().last().toString()));
        QVERIFY(!doc->untitled()); QVERIFY(doc->session()->snapshot().utf8.contains("!["));
    }
    void saveAsToReplacedOriginalPreservesOtherWindow() {
        QTemporaryDir dir;
        const auto path = dir.filePath("shared.md");
        QFile disk(path); QVERIFY(disk.open(QIODevice::WriteOnly)); disk.write("base"); disk.close();
        FileManager manager(nullptr, {}, false);
        manager.open(path); QTRY_COMPARE(manager.documents().size(), 1);
        auto *first = manager.documents().first();
        manager.open(path, QUuid::createUuid(), QUuid::createUuid());
        QTRY_COMPARE(manager.documents().size(), 2);
        auto others = manager.documents(); others.removeOne(first); auto *second = others.first();
        QCOMPARE(first->session()->replace(0, 4, "first", first->session()->revision()), EditResult::Applied);
        QCOMPARE(second->session()->replace(0, 4, "second", second->session()->revision()), EditResult::Applied);
        QVERIFY(second->save()); QTRY_VERIFY(!second->saving());
        QVERIFY(first->saveAs(path)); QTRY_VERIFY(!first->saving());
        QVERIFY(first->dirty()); QVERIFY(first->conflict());
        QVERIFY(disk.open(QIODevice::ReadOnly)); QCOMPARE(disk.readAll(), QByteArray("second"));
    }
    void workspaceRecoveryKeepsOpenTabOrderAndClearsAfterClose() {
        QTemporaryDir dir;
        const auto settings = dir.filePath("settings.json");
        const QStringList paths{dir.filePath("a.md"), dir.filePath("b.md"), dir.filePath("c.md")};
        {
            FileApplication app(nullptr, settings, FileApplication::Presentation::HiddenNative);
            QPointer<WorkspaceWindow> workspace = app.workspaceWindow(dir.path());
            for (const auto &path : paths) {
                QFile file(path); QVERIFY(file.open(QIODevice::WriteOnly)); file.write("saved"); file.close();
                app.openInWorkspace(path, workspace);
            }
            QTRY_COMPARE(workspace->panes().size(), paths.size());
            const auto openPaths = [&] {
                QStringList open;
                const auto state = app.findChild<RecoveryStore *>()->state();
                for (const auto &entry : state.value("documents").toArray())
                    open.append(entry.toObject().value("path").toString());
                return open;
            };
            QTRY_COMPARE(openPaths(), paths);
            workspace->close(); QTRY_VERIFY(!workspace);
        }
        RecoveryStore store(settings + ".recovery");
        QVERIFY(store.state().value("documents").toArray().isEmpty());
        FileApplication reopened(nullptr, settings, FileApplication::Presentation::HiddenNative);
        QVERIFY(!reopened.workspaceWindow()->findChild<QWidget *>("sessionRecoveryBar"));
    }
    void closingStandaloneLeavesNoRecoveryPrompt_data() {
        QTest::addColumn<bool>("quit");
        QTest::newRow("close-window") << false;
        QTest::newRow("quit-application") << true;
    }
    void closingStandaloneLeavesNoRecoveryPrompt() {
        QFETCH(bool, quit);
        QTemporaryDir dir; QVERIFY(dir.isValid());
        const auto settings = dir.filePath("settings.json");
        QFile source(dir.filePath("note.md"));
        QVERIFY(source.open(QIODevice::WriteOnly)); QCOMPARE(source.write("saved"), 5); source.close();
        {
            FileApplication app(nullptr, settings, FileApplication::Presentation::HiddenNative);
            QPointer<SingleFileWindow> pane = app.emptyWindow();
            app.open(source.fileName(), pane);
            QTRY_VERIFY(pane && pane->document());
            auto *recovery = app.findChild<RecoveryStore *>(); QVERIFY(recovery);
            QTRY_COMPARE(recovery->state().value("documents").toArray().size(), 1);
            QVERIFY(recovery->flush());
            if (quit) app.requestQuit();
            else QVERIFY(pane->close());
            QTRY_VERIFY(!pane);
        }
        FileApplication reopened(nullptr, settings, FileApplication::Presentation::HiddenNative);
        QVERIFY(!reopened.workspaceWindow()->findChild<QWidget *>("sessionRecoveryBar"));
    }
    void cancellingWorkspaceCloseKeepsOnlyTheRemainingTabInRecovery() {
        QTemporaryDir dir; QVERIFY(dir.isValid());
        const auto settings = dir.filePath("settings.json");
        const auto first = dir.filePath("a.md"), second = dir.filePath("b.md");
        for (const auto &path : {first, second}) {
            QFile file(path);
            QVERIFY(file.open(QIODevice::WriteOnly)); QCOMPARE(file.write("saved"), 5);
        }
        FileApplication app(nullptr, settings);
        auto *workspace = app.workspaceWindow(dir.path());
        app.openInWorkspace(first, workspace);
        QTRY_COMPARE(workspace->panes().size(), 1);
        app.openInWorkspace(second, workspace);
        QTRY_COMPARE(workspace->panes().size(), 2);
        auto *session = workspace->panes().last()->document()->session();
        QCOMPARE(session->replace(0, 5, "unsaved", session->revision()), EditResult::Applied);
        auto *recovery = app.findChild<RecoveryStore *>(); QVERIFY(recovery);
        QTRY_COMPARE(recovery->state().value("documents").toArray().size(), 2);
        QTRY_COMPARE(recovery->state().value("drafts").toArray().size(), 1);

        QSignalSpy cancelled(workspace, &WorkspaceWindow::closeCancelled);
        QTimer answer;
        connect(&answer, &QTimer::timeout, workspace, [] {
            if (auto *dialog = QApplication::activeModalWidget())
                if (auto *cancel = dialog->findChild<QPushButton *>("choice0")) cancel->click();
        });
        answer.start(10);
        workspace->close();
        QTRY_COMPARE(cancelled.size(), 1);
        answer.stop();
        QCOMPARE(workspace->panes().size(), 1);
        QTRY_COMPARE(recovery->state().value("documents").toArray().size(), 1);
        QVERIFY(recovery->flush());
        RecoveryStore persisted(settings + ".recovery");
        const auto state = persisted.state();
        QCOMPARE(state.value("documents").toArray().first().toObject().value("path").toString(), second);
        const auto drafts = state.value("drafts").toArray();
        QCOMPARE(drafts.size(), 1);
        QCOMPARE(QByteArray::fromBase64(drafts.first().toObject().value("content").toString().toLatin1()), QByteArray("unsaved"));
    }
    void replacementContinuesAfterInsertedText() {
        QTemporaryDir dir;
        Appearance appearance(nullptr, dir.filePath("settings.json"));
        DocumentSession session("cat cat");
        DocumentSearch bar(&appearance, nullptr);
        bar.setSession(&session); bar.open(true);
        bar.findChild<QLineEdit *>("findQuery")->setText("cat");
        bar.findChild<QLineEdit *>("replaceText")->setText("cats");
        auto *replace = bar.findChild<QPushButton *>("replaceOne");
        replace->click(); replace->click();
        QCOMPARE(session.snapshot().utf8, QByteArray("cats cats"));
        QCOMPARE(session.replace(0, 9, "dog", session.revision()), EditResult::Applied);
        QTRY_COMPARE(bar.findChild<QLabel *>("findStatus")->text(), QStringLiteral("未找到匹配"));
    }
    void incrementalStylesFollowFenceAndCommentEdits() {
        const QByteArray body("plain\r\n~~~cpp\r\nconst int n;\r\n~~~\r\nend");
        DocumentSession session(body);
        SourceEditor editor(&session);
        auto styleAt = [&](const QByteArray &needle) {
            return editor.send(SCI_GETSTYLEAT, session.snapshot().utf8.indexOf(needle));
        };
        QCOMPARE(styleAt("const"), sptr_t(4));
        const int insert = body.indexOf("const");
        QCOMPARE(session.replace(insert, insert, "/*\r", session.revision()), EditResult::Applied);
        QTRY_COMPARE(styleAt("const"), sptr_t(7));
        QCOMPARE(session.undo(), EditResult::Applied);
        QTRY_COMPARE(styleAt("const"), sptr_t(4));
        QCOMPARE(session.replace(7, 10, "abc", session.revision()), EditResult::Applied);
        QTRY_COMPARE(styleAt("const"), sptr_t(0));
        QCOMPARE(session.undo(), EditResult::Applied);
        QTRY_COMPARE(styleAt("const"), sptr_t(4));
        QCOMPARE(session.snapshot().utf8, body);
    }
    void searchUsesEditorAdmissionAndLogicalLines() {
        QTemporaryDir dir;
        QFile file(dir.filePath("sample.md"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        const QByteArray prefix = QStringLiteral("甲\r\n乙\n😀\r").toUtf8();
        file.write(prefix + "needle"); file.close();
        auto root = WorkspaceResourceReader::open(dir.path()).reader;
        QVERIFY(root);
        const auto search = [&] { return searchWorkspace(root, "needle", {}, std::make_shared<std::atomic_bool>(false)); };
        const auto hits = search().hits;
        QCOMPARE(hits.size(), 1); QCOMPARE(hits[0].line, 4); QCOMPARE(hits[0].start, prefix.size());
        QCOMPARE(hits[0].excerpt, QString("needle"));
        QVERIFY(file.open(QIODevice::WriteOnly)); file.write("x\0needle", 8); file.close();
        const auto skipped = search();
        QVERIFY(skipped.hits.isEmpty()); QVERIFY(!skipped.warning.isEmpty());
    }
    void restoreKeepsSameFileInDifferentWindowsAndDeduplicatesWorkspaceTabs() {
        QTemporaryDir dir; QVERIFY(QDir().mkpath(dir.filePath("child")));
        const auto path = dir.filePath("child/shared.md"), settings = dir.filePath("settings.json");
        QFile file(path); QVERIFY(file.open(QIODevice::WriteOnly)); file.write("shared"); file.close();
        QJsonArray entries;
        for (const auto &root : QStringList{dir.path(), dir.filePath("child"), QString(), QString(), dir.path()})
            entries.append(QJsonObject{{"id",QUuid::createUuid().toString()},{"path",path},{"root",root}});
        { RecoveryStore store(settings + ".recovery"); store.save({{"schemaVersion",1},{"documents",entries},{"drafts",QJsonArray{}}}); QVERIFY(store.flush()); }
        FileApplication app(nullptr, settings); auto *welcome = app.workspaceWindow();
        auto *restore = welcome->findChild<QPushButton *>("restoreLastSession"); QVERIFY(restore); restore->click();
        auto *manager = app.findChild<FileManager *>(); QVERIFY(manager); QTRY_COMPARE(manager->documentCount(), 4); QTRY_VERIFY(manager->idle());
        QTRY_VERIFY(!welcome->findChild<QWidget *>("sessionRecoveryBar")->isVisible());
        QCOMPARE(app.workspaceWindow(dir.path())->panes().size(), 1); QCOMPARE(app.workspaceWindow(dir.filePath("child"))->panes().size(), 1);
        QSet<QUuid> ids; for (auto *document : manager->documents()) { ids.insert(document->session()->documentId()); QCOMPARE(document->session()->snapshot().utf8,QByteArray("shared")); }
        QCOMPARE(ids.size(), 4);
    }
    void failedSessionRestoreCanRetryAfterTheFileReturns(){
        QTemporaryDir dir;const auto path=dir.filePath("missing.md"),settings=dir.filePath("settings.json");const QJsonObject entry{{"id",QUuid::createUuid().toString()},{"path",path},{"root",QString()}};{RecoveryStore store(settings+".recovery");store.save({{"schemaVersion",1},{"documents",QJsonArray{entry}},{"drafts",QJsonArray{}}});QVERIFY(store.flush());}
        FileApplication app(nullptr,settings);auto *workspace=app.workspaceWindow();
        auto *restore=workspace->findChild<QPushButton*>("restoreLastSession");
        auto *bar=workspace->findChild<QWidget*>("sessionRecoveryBar");
        auto *message=workspace->findChild<QLabel*>("sessionRecoveryMessage");
        QVERIFY(restore);QVERIFY(bar);QVERIFY(message);QVERIFY(bar->isVisible());
        QCOMPARE(message->text(),QStringLiteral("上次会话有 1 项可恢复"));
        restore->click();QTRY_VERIFY(restore->isEnabled());QVERIFY(bar->isVisible());
        QFile file(path);QVERIFY(file.open(QIODevice::WriteOnly));file.write("returned");file.close();
        restore->click();QTRY_VERIFY(!bar->isVisible());QVERIFY(!restore->isVisible());
    }
    void dismissingRecoveryKeepsThePromptForTheNextLaunch() {
        QTemporaryDir dir; QVERIFY(dir.isValid());
        const auto settings = dir.filePath("settings.json");
        const auto recoveryPath = settings + ".recovery";
        const QJsonObject draft{{"id", QUuid::createUuid().toString()}, {"path", QString()}, {"root", QString()},
                                {"content", QString::fromLatin1(QByteArray("pending draft").toBase64())}};
        {
            RecoveryStore recovery(recoveryPath);
            recovery.save({{"schemaVersion", 1}, {"documents", QJsonArray{}}, {"drafts", QJsonArray{draft}}});
            QVERIFY(recovery.flush());
        }
        {
            FileApplication app(nullptr, settings);
            auto *first = app.workspaceWindow();
            auto *second = app.workspaceWindow(dir.path());
            auto *dismiss = first->findChild<QPushButton *>("dismissSessionRecovery");
            auto *bar = first->findChild<QWidget *>("sessionRecoveryBar");
            auto *secondBar = second->findChild<QWidget *>("sessionRecoveryBar");
            QVERIFY(dismiss && bar && secondBar);
            QVERIFY(bar->isVisible()); QVERIFY(secondBar->isVisible());
            QVERIFY(!dismiss->accessibleName().isEmpty());
            QTest::keyClick(dismiss, Qt::Key_Return);
            QVERIFY(!bar->isVisible()); QVERIFY(!secondBar->isVisible());
            QVERIFY(QDir(dir.path()).mkdir("other"));
            QVERIFY(!app.workspaceWindow(dir.filePath("other"))->findChild<QWidget *>("sessionRecoveryBar"));
            QFile current(dir.filePath("current.md"));
            QVERIFY(current.open(QIODevice::WriteOnly)); QCOMPARE(current.write("clean"), 5); current.close();
            app.openInWorkspace(current.fileName(), second);
            QTRY_COMPARE(second->panes().size(), 1);
            QPointer<WorkspaceWindow> closing(second);
            second->close(); QTRY_VERIFY(!closing);
        }
        RecoveryStore persisted(recoveryPath);
        QCOMPARE(persisted.state().value("drafts").toArray(), QJsonArray{draft});
        QCOMPARE(persisted.state().value("documents").toArray().size(), 1);
        FileApplication reopened(nullptr, settings);
        auto *bar = reopened.workspaceWindow()->findChild<QWidget *>("sessionRecoveryBar");
        QVERIFY(bar); QVERIFY(bar->isVisible());
    }
    void discardingPreviousSessionPreservesCurrentDraftAndOriginalFile() {
        QTemporaryDir dir; QVERIFY(dir.isValid());
        QFile previous(dir.filePath("previous.md"));
        QVERIFY(previous.open(QIODevice::WriteOnly)); QCOMPARE(previous.write("previous on disk"), 16); previous.close();
        QFile current(dir.filePath("current.md"));
        QVERIFY(current.open(QIODevice::WriteOnly)); QCOMPARE(current.write("current on disk"), 15); current.close();
        const auto settings = dir.filePath("settings.json"), recoveryPath = settings + ".recovery";
        const QJsonObject entry{{"id", QUuid::createUuid().toString()}, {"path", previous.fileName()}, {"root", dir.path()}};
        auto draft = entry;
        draft.insert("content", QString::fromLatin1(QByteArray("previous unsaved").toBase64()));
        {
            RecoveryStore recovery(recoveryPath);
            recovery.save({{"schemaVersion", 1}, {"documents", QJsonArray{entry}}, {"drafts", QJsonArray{draft}}});
            QVERIFY(recovery.flush());
        }
        {
            FileApplication app(nullptr, settings);
            auto *workspace = app.workspaceWindow(dir.path());
            app.openInWorkspace(current.fileName(), workspace);
            QTRY_VERIFY(workspace->activePane() && workspace->activePane()->document());
            auto *session = workspace->activePane()->document()->session();
            QCOMPARE(session->replace(0, 15, "current unsaved", session->revision()), EditResult::Applied);
            auto *recovery = app.findChild<RecoveryStore *>(); QVERIFY(recovery);
            QTRY_COMPARE(recovery->state().value("drafts").toArray().size(), 2);

            auto *bar = workspace->findChild<QWidget *>("sessionRecoveryBar");
            auto *discard = workspace->findChild<QPushButton *>("discardLastSession");
            auto *restore = workspace->findChild<QPushButton *>("restoreLastSession");
            QVERIFY(bar && discard && restore);
            discard->click(); QCOMPARE(restore->text(), QStringLiteral("确认放弃"));
            discard->click(); QCOMPARE(restore->text(), QStringLiteral("恢复会话"));
            QCOMPARE(recovery->state().value("drafts").toArray().size(), 2);
            discard->click(); restore->click();
            QVERIFY(!bar->isVisible());
            QCOMPARE(session->snapshot().utf8, QByteArray("current unsaved"));
            RecoveryStore persisted(recoveryPath);
            const auto drafts = persisted.state().value("drafts").toArray();
            QCOMPARE(drafts.size(), 1);
            QCOMPARE(QByteArray::fromBase64(drafts.first().toObject().value("content").toString().toLatin1()), QByteArray("current unsaved"));
            QCOMPARE(persisted.state().value("documents").toArray().size(), 1);
            QVERIFY(previous.open(QIODevice::ReadOnly)); QCOMPARE(previous.readAll(), QByteArray("previous on disk")); previous.close();
            QVERIFY(current.open(QIODevice::ReadOnly)); QCOMPARE(current.readAll(), QByteArray("current on disk")); current.close();
        }
        FileApplication reopened(nullptr, settings);
        auto *message = reopened.workspaceWindow()->findChild<QLabel *>("sessionRecoveryMessage");
        QVERIFY(message);
        QCOMPARE(message->text(), QStringLiteral("上次会话有 1 项可恢复"));
        const auto entries = reopened.findChild<RecoveryStore *>()->state().value("documents").toArray();
        QCOMPARE(entries.size(), 1);
        QCOMPARE(entries.first().toObject().value("path").toString(), current.fileName());
    }
    void failedSessionDiscardKeepsRecoveryUntilRetrySucceeds() {
        QTemporaryDir dir; QVERIFY(dir.isValid());
        const auto settings = dir.filePath("settings.json"), recoveryPath = settings + ".recovery";
        const auto original = dir.filePath("previous-recovery.json");
        const QJsonObject entry{{"id", QUuid::createUuid().toString()}, {"path", dir.filePath("previous.md")}, {"root", dir.path()}};
        {
            RecoveryStore recovery(recoveryPath);
            recovery.save({{"schemaVersion", 1}, {"documents", QJsonArray{entry}}, {"drafts", QJsonArray{}}});
            QVERIFY(recovery.flush());
        }
        {
            FileApplication app(nullptr, settings);
            auto *workspace = app.workspaceWindow();
            auto *bar = workspace->findChild<QWidget *>("sessionRecoveryBar");
            auto *discard = workspace->findChild<QPushButton *>("discardLastSession");
            auto *notice = workspace->findChild<QLabel *>("workspaceNotice");
            QVERIFY(bar && discard && notice);
            QVERIFY(QFile::rename(recoveryPath, original));
            QVERIFY(QDir().mkdir(recoveryPath));
            discard->click();
            QVERIFY(bar->isVisible()); QVERIFY(discard->isEnabled());
            QVERIFY(notice->isVisible());
            QCOMPARE(app.findChild<RecoveryStore *>()->state().value("documents").toArray(), QJsonArray{entry});
            QVERIFY(QDir().rmdir(recoveryPath));
            QVERIFY(QFile::rename(original, recoveryPath));
            discard->click();
            QVERIFY(!bar->isVisible()); QVERIFY(!notice->isVisible());
        }
        FileApplication reopened(nullptr, settings);
        QVERIFY(!reopened.workspaceWindow()->findChild<QWidget *>("sessionRecoveryBar"));
    }
    void recoveryWriteFailureIsObservableAndCanRetry(){
        QTemporaryDir dir;const auto blocker=dir.filePath("blocked"),path=blocker+"/state.json";RecoveryStore store(path);QFile file(blocker);QVERIFY(file.open(QIODevice::WriteOnly));file.write("blocker");file.close();QSignalSpy failed(&store,&RecoveryStore::failed),persisted(&store,&RecoveryStore::persisted);const QJsonObject state{{"schemaVersion",1},{"documents",QJsonArray{}},{"drafts",QJsonArray{}}};store.save(state);QTRY_COMPARE(failed.size(),1);QVERIFY(!store.error().isEmpty());QVERIFY(QFile::remove(blocker));store.save(state);QTRY_COMPARE(persisted.size(),1);QVERIFY(store.error().isEmpty());
    }
    void standaloneReportsCorruptRecoveryWithoutResettingIt(){
        QTemporaryDir dir;const auto settings=dir.filePath("settings.json"),source=dir.filePath("source.md");QFile recovery(settings+".recovery");QVERIFY(recovery.open(QIODevice::WriteOnly));recovery.write("broken");recovery.close();QFile file(source);QVERIFY(file.open(QIODevice::WriteOnly));file.write("source");file.close();{FileApplication app(nullptr,settings);auto *pane=app.emptyWindow();app.open(source,pane);QTRY_VERIFY(pane->document());bool shown=false;for(auto *label:pane->findChildren<QLabel*>())if(label->text().contains(QStringLiteral("恢复记录")))shown=true;QVERIFY(shown);}QVERIFY(recovery.open(QIODevice::ReadOnly));QCOMPARE(recovery.readAll(),QByteArray("broken"));
    }
    void closingAChangedTabRemovesRecoveryAfterSaveOrDiscard_data() {
        QTest::addColumn<bool>("save");
        QTest::newRow("save") << true;
        QTest::newRow("discard") << false;
    }
    void closingAChangedTabRemovesRecoveryAfterSaveOrDiscard(){
        QFETCH(bool, save);
        QTemporaryDir dir;const auto original=dir.filePath("original.md"),settings=dir.filePath("settings.json");QFile file(original);QVERIFY(file.open(QIODevice::WriteOnly));file.write("disk");file.close();
        {
            FileApplication app(nullptr, settings);
            auto *workspace = app.workspaceWindow(dir.path()); app.openInWorkspace(original, workspace);
            QTRY_VERIFY(workspace->activePane() && workspace->activePane()->document());
            auto *pane = workspace->activePane(); auto *session = pane->document()->session();
            QCOMPARE(session->replace(0, 4, "edited", session->revision()), EditResult::Applied);
            auto *recovery = app.findChild<RecoveryStore *>(); QVERIFY(recovery);
            QTRY_COMPARE(recovery->state().value("drafts").toArray().size(), 1);
            QTimer::singleShot(0, workspace, [save] {
                if (auto *dialog = QApplication::activeModalWidget())
                    if (auto *button = dialog->findChild<QPushButton *>(save ? "choice1" : "choice2")) button->click();
            });
            pane->close(); QTRY_VERIFY(workspace->panes().isEmpty());
            QTRY_VERIFY(recovery->state().value("documents").toArray().isEmpty());
        }
        RecoveryStore store(settings + ".recovery");
        QVERIFY(store.state().value("documents").toArray().isEmpty());
        QVERIFY(store.state().value("drafts").toArray().isEmpty());
        QVERIFY(file.open(QIODevice::ReadOnly)); QCOMPARE(file.readAll(), save ? QByteArray("edited") : QByteArray("disk"));
    }
    void remappedUndoDoesNotKeepTheOldEditorBinding(){
        Appearance a;QVERIFY(a.preferences()->setValues("shortcuts",{{"undoAction","Ctrl+Alt+U"}}));DocumentSession session("before");SourceEditor editor(&session,nullptr,&a);QCOMPARE(session.replace(0,6,"after",session.revision()),EditResult::Applied);QKeyEvent old(QEvent::KeyPress,Qt::Key_Z,Qt::ControlModifier);QApplication::sendEvent(&editor,&old);QCOMPARE(session.snapshot().utf8,QByteArray("after"));QKeyEvent current(QEvent::KeyPress,Qt::Key_U,Qt::ControlModifier|Qt::AltModifier);QApplication::sendEvent(&editor,&current);QCOMPARE(session.snapshot().utf8,QByteArray("before"));
    }
    void newDefaultShortcutDoesNotResetAnExistingCustomBinding(){
        QTemporaryDir dir;const auto path=dir.filePath("settings.json");QFile f(path);QVERIFY(f.open(QIODevice::WriteOnly));f.write(R"({"schemaVersion":1,"shortcuts":{"saveAction":"Ctrl+Shift+F","futureCommand":"retained"},"reader":{"fontSize":19}})");f.close();Preferences p(nullptr,path);QCOMPARE(p.value("shortcuts","saveAction").toString(),QString("Ctrl+Shift+F"));QCOMPARE(p.value("shortcuts","fullSearchAction").toString(),QString());QCOMPARE(p.value("reader","fontSize").toInt(),19);QVERIFY(p.setValues("reader",{{"fontSize",20}}));QVERIFY(f.open(QIODevice::ReadOnly));QCOMPARE(QJsonDocument::fromJson(f.readAll()).object()["shortcuts"].toObject()["futureCommand"].toString(),QString("retained"));
    }
    void sessionReopenRestoresDirtyCopyWithoutOverwritingDisk(){
        QTemporaryDir dir;const auto original=dir.filePath("original.md"),settings=dir.filePath("settings.json");QFile file(original);QVERIFY(file.open(QIODevice::WriteOnly));file.write("disk");file.close();
        {FileApplication app(nullptr,settings);auto *workspace=app.workspaceWindow(dir.path());app.openInWorkspace(original,workspace);QTRY_VERIFY(workspace->activePane()&&workspace->activePane()->document());auto *pane=workspace->activePane();auto *session=pane->document()->session();QCOMPARE(session->replace(0,4,QStringLiteral("未保存😀"),session->revision()),EditResult::Applied);pane->setViewMode(SingleFileWindow::ViewMode::Split);pane->setContentZoom(150);}
        RecoveryStore evidence(settings+".recovery");QCOMPARE(evidence.state()["drafts"].toArray().size(),1);
        {
            FileApplication app(nullptr,settings);auto *welcome=app.workspaceWindow();auto *restore=welcome->findChild<QPushButton*>("restoreLastSession");QVERIFY(restore);restore->click();
            const auto findDraft=[]()->SingleFileWindow*{for(auto *w:QApplication::topLevelWidgets())if(auto *pane=qobject_cast<SingleFileWindow*>(w))if(pane->document()&&pane->document()->untitled())return pane;return nullptr;};
            QTRY_VERIFY(findDraft());auto *recovered=findDraft();QVERIFY(recovered->isWindow());QVERIFY(!recovered->embedded());
            QCOMPARE(recovered->viewMode(), SingleFileWindow::ViewMode::Split);
            for(auto *w:QApplication::topLevelWidgets())if(auto *workspace=qobject_cast<WorkspaceWindow*>(w))QVERIFY(workspace->panes().isEmpty());
            QCOMPARE(recovered->document()->session()->snapshot().utf8,QStringLiteral("未保存😀").toUtf8());QCOMPARE(recovered->contentZoom(),150);QVERIFY(file.open(QIODevice::ReadOnly));QCOMPARE(file.readAll(),QByteArray("disk"));file.close();
        }
    }
    void legacyOutsideWorkspaceSessionRestoresInStandaloneWithoutRewritingSettings(){
        QTemporaryDir dir,outside;const auto path=outside.filePath("outside.md"),settings=dir.filePath("settings.json");QFile file(path);QVERIFY(file.open(QIODevice::WriteOnly));file.write("outside");file.close();
        const QJsonObject entry{{"id",QUuid::createUuid().toString()},{"path",path},{"root",dir.path()}};
        {RecoveryStore store(settings+".recovery");store.save({{"schemaVersion",1},{"documents",QJsonArray{entry}},{"drafts",QJsonArray{}}});QVERIFY(store.flush());}
        FileApplication app(nullptr,settings);auto *welcome=app.workspaceWindow();welcome->findChild<QPushButton*>("restoreLastSession")->click();
        const auto findPane=[&]()->SingleFileWindow*{for(auto *w:QApplication::topLevelWidgets())if(auto *pane=qobject_cast<SingleFileWindow*>(w))if(pane->document()&&pane->document()->path()==path)return pane;return nullptr;};
        QTRY_VERIFY(findPane());QVERIFY(!findPane()->embedded());QCOMPARE(findPane()->document()->session()->snapshot().utf8,QByteArray("outside"));
        for(auto *w:QApplication::topLevelWidgets())if(auto *workspace=qobject_cast<WorkspaceWindow*>(w))QVERIFY(workspace->panes().isEmpty());
    }
    void registrationOnlyOffersOpenWithAndDoesNotTakeDefaults(){
        const auto entries=associationValues(QStringLiteral("C:/程序/xdnote.exe"));QCOMPARE(entries.size(),13);for(const auto &entry:entries){QVERIFY(!entry.path.contains("UserChoice"));QVERIFY(!entry.path.endsWith("\\.md"));QVERIFY(!entry.path.endsWith("\\.markdown"));}QVERIFY(entries[2].value.endsWith("\" \"%1\""));QVERIFY(associationValues("bad\"path").isEmpty());
    }
    void liveFindBarAndWorkspaceEntryUseSharedControls(){
QTemporaryDir dir;QFile f(dir.filePath("a.md"));QVERIFY(f.open(QIODevice::WriteOnly));f.write("one two one");f.close();FileManager manager(nullptr,{},false);QSignalSpy opened(&manager,&FileManager::opened);manager.open(f.fileName());QTRY_COMPARE(opened.size(),1);auto *document=qvariant_cast<FileDocument*>(opened.first()[1]);QVERIFY(document);Appearance a;SingleFileWindow pane(&manager,&a);pane.setAttribute(Qt::WA_DeleteOnClose,false);pane.setDocument(document);pane.show();pane.findChild<QAction*>("findAction")->trigger();auto *bar=pane.findChild<DocumentSearch*>();QVERIFY(bar->isVisible());bar->findChild<QLineEdit*>("findQuery")->setText("two");QCOMPARE(pane.viewMode(),SingleFileWindow::ViewMode::Source);QCOMPARE(pane.editor()->send(SCI_GETSELECTIONSTART),sptr_t(4));QCOMPARE(pane.editor()->send(SCI_GETSELECTIONEND),sptr_t(7));WorkspaceWindow workspace(&a,nullptr,nullptr,&manager);workspace.setAttribute(Qt::WA_DeleteOnClose,false);workspace.setRootPath(dir.path());workspace.show();workspace.findChild<QAction*>("fullSearchAction")->trigger();QVERIFY(workspace.findChild<WorkspaceSearch*>()->isVisible());
    }
    void shortcutsPersistRejectConflictsAndUpdateActions(){
        QTemporaryDir dir;Preferences p(nullptr,dir.filePath("settings.json"));QAction action(nullptr);bindShortcut(&action,&p,"findAction");QCOMPARE(action.shortcut(),QKeySequence::Find);QVERIFY(!p.setValues("shortcuts",{{"findAction",p.value("shortcuts","saveAction")}}));QCOMPARE(action.shortcut(),QKeySequence::Find);
        QVERIFY(p.setValues("shortcuts",{{"findAction","Ctrl+Alt+F"}}));QCOMPARE(action.shortcut(),QKeySequence("Ctrl+Alt+F"));QVERIFY(!p.setValues("shortcuts",{{"replaceAction","Ctrl+Alt+F, Ctrl+H"}}));QVERIFY(!p.setValues("shortcuts",{{"findAction","A"}}));Preferences reopened(nullptr,dir.filePath("settings.json"));QCOMPARE(reopened.value("shortcuts","findAction").toString(),QString("Ctrl+Alt+F"));QVERIFY(reopened.setValues("shortcuts",{{"findAction",""}}));QVERIFY(validShortcut(""));QVERIFY(!validShortcut("Ctrl+UnknownKey"));
    }
    void recoveryPreservesBytesAndCorruptRecords(){
        QTemporaryDir dir;const auto path=dir.filePath("state.json");const QString id=QUuid::createUuid().toString();const QJsonObject entry{{"id",id},{"path",dir.filePath("original.md")},{"root",QString()},{"content",QString::fromLatin1(QStringLiteral("未保存😀").toUtf8().toBase64())}};
        {RecoveryStore store(path);store.save({{"schemaVersion",1},{"documents",QJsonArray{entry}},{"drafts",QJsonArray{entry}}});QVERIFY(store.flush());}RecoveryStore reopened(path);QCOMPARE(reopened.state()["drafts"].toArray().size(),1);QCOMPARE(QByteArray::fromBase64(reopened.state()["drafts"].toArray()[0].toObject()["content"].toString().toLatin1()),QStringLiteral("未保存😀").toUtf8());QVERIFY(!QFile::exists(dir.filePath("original.md")));
        const auto broken=dir.filePath("broken.json");QFile f(broken);QVERIFY(f.open(QIODevice::WriteOnly));f.write("broken");f.close();RecoveryStore invalid(broken);QVERIFY(!invalid.error().isEmpty());invalid.save(reopened.state());QVERIFY(!invalid.flush());QVERIFY(f.open(QIODevice::ReadOnly));QCOMPARE(f.readAll(),QByteArray("broken"));
    }
    void recoveredDraftRequiresSaveAsAndProtectsOriginal(){
        QTemporaryDir dir;FileManager manager(nullptr,{},false);QSignalSpy opened(&manager,&FileManager::opened);manager.createDraft("recovered",QUuid::createUuid(),true);QTRY_COMPARE(opened.size(),1);auto *doc=qvariant_cast<FileDocument*>(opened.first()[1]);QVERIFY(doc&&doc->untitled());QVERIFY(doc->bom());QVERIFY(doc->dirty());QCOMPARE(doc->session()->snapshot().utf8,QByteArray("recovered"));QVERIFY(!doc->save());const auto path=dir.filePath("chosen.md");QVERIFY(doc->saveAs(path));QTRY_VERIFY(!doc->saving());QVERIFY(!doc->untitled());QVERIFY(!doc->dirty());QFile file(path);QVERIFY(file.open(QIODevice::ReadOnly));QCOMPARE(file.readAll(),QByteArray("\xef\xbb\xbf")+"recovered");
    }
    void unicodeLiteralWordCaseAndBounds(){
        QCOMPARE(findText(QStringLiteral("中文 😀 One one alone"),"one").items.size(),3);
        QCOMPARE(findText(QStringLiteral("中文 😀 One one alone"),"one",false,true).items.size(),2);
        QCOMPARE(findText("One one","one",true).items.size(),1);
        QCOMPARE(findText(QStringLiteral("😀word😀"),"word",false,true).items.size(),1);
        const auto emoji=findText(QStringLiteral("甲😀乙😀"),QStringLiteral("😀"));QCOMPARE(emoji.items.size(),2);QCOMPARE(emoji.items[0].start,1);QCOMPARE(emoji.items[0].length,2);
        const auto limited=findText("aaa","a",false,false,2);QCOMPARE(limited.items.size(),2);QVERIFY(!limited.complete);QVERIFY(findText("a","").items.isEmpty());
    }
    void replacementsUseOneUndoAndRespectReadOnly(){
        Appearance a;DocumentSession session("one one");DocumentSearch bar(&a,nullptr);bar.setSession(&session);bar.open(true);bar.findChild<QLineEdit*>("findQuery")->setText("one");bar.findChild<QLineEdit*>("replaceText")->setText(QStringLiteral("中文"));
        bar.findChild<QPushButton*>("replaceAll")->click();QCOMPARE(session.snapshot().utf8,QStringLiteral("中文 中文").toUtf8());QCOMPARE(session.undo(),EditResult::Applied);QCOMPARE(session.snapshot().utf8,QByteArray("one one"));
        session.setReadOnly(true);bar.findChild<QPushButton*>("replaceAll")->click();QCOMPARE(session.snapshot().utf8,QByteArray("one one"));session.setReadOnly(false);QCOMPARE(session.redo(),EditResult::Applied);QCOMPARE(session.snapshot().utf8,QStringLiteral("中文 中文").toUtf8());
    }
    void optimizeMarkdownUsesTheSharedMenuAndUndoHistory_data() {
        QTest::addColumn<bool>("workspaceMode");
        QTest::newRow("standalone") << false;
        QTest::newRow("workspace-split") << true;
    }
    void optimizeMarkdownUsesTheSharedMenuAndUndoHistory() {
        QFETCH(bool, workspaceMode);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto before = QStringLiteral("#   中文😀\r\n正文\r\n\r\n-   item\r\n").toUtf8();
        const auto after = QStringLiteral("# 中文😀\r\n\r\n正文\r\n\r\n- item\r\n").toUtf8();
        QFile file(dir.filePath("format.md"));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write(before), before.size());
        file.close();

        FileApplication app(nullptr, dir.filePath("settings.json"), FileApplication::Presentation::HiddenNative);
        SingleFileWindow *pane = nullptr;
        if (workspaceMode) {
            auto *workspace = app.workspaceWindow(dir.path());
            app.openInWorkspace(file.fileName(), workspace);
            QTRY_VERIFY(workspace->activePane());
            pane = workspace->activePane();
        } else {
            pane = app.emptyWindow();
            app.open(file.fileName(), pane);
        }
        QTRY_VERIFY(pane->document());
        const auto menu = pane->findChild<QMenu *>("documentMenu");
        QVERIFY(menu);
        const auto action = menu->findChild<QAction *>("optimizeMarkdownAction");
        QVERIFY(action && menu->actions().contains(action));
        pane->setViewMode(SingleFileWindow::ViewMode::Reading);
        QVERIFY(!action->isEnabled());
        pane->setViewMode(SingleFileWindow::ViewMode::Split);
        QVERIFY(action->isEnabled());
        auto *session = pane->document()->session();
        auto *editor = pane->editor();
        QInputMethodEvent composing(QStringLiteral("zhong"), {});
        QApplication::sendEvent(editor, &composing);
        QVERIFY(session->isComposing());
        QVERIFY(!action->isEnabled());
        QInputMethodEvent cancelled;
        QApplication::sendEvent(editor, &cancelled);
        QVERIFY(action->isEnabled());
        QCOMPARE(session->beginResourceUpdate(), EditResult::Applied);
        QVERIFY(!action->isEnabled());
        session->endResourceUpdate();
        QVERIFY(action->isEnabled());

        const auto emoji = QStringLiteral("😀").toUtf8();
        editor->send(SCI_SETSEL, uptr_t(before.indexOf("item")), sptr_t(before.indexOf(emoji)));
        action->trigger();
        QCOMPARE(session->snapshot().utf8, after);
        QVERIFY(session->isDirty());
        QCOMPARE(editor->send(SCI_GETANCHOR), sptr_t(after.indexOf("item")));
        QCOMPARE(editor->send(SCI_GETCURRENTPOS), sptr_t(after.indexOf(emoji)));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), before);
        file.close();

        const auto formattedRevision = session->revision();
        action->trigger();
        QCOMPARE(session->revision(), formattedRevision);
        pane->findChild<QAction *>("undoAction")->trigger();
        QCOMPARE(session->snapshot().utf8, before);
        QVERIFY(!session->isDirty());
        QCOMPARE(session->undo(), EditResult::Unchanged);
        pane->findChild<QAction *>("redoAction")->trigger();
        QCOMPARE(session->snapshot().utf8, after);
        QCOMPARE(session->undo(), EditResult::Applied);
    }
    void workspaceUsesDirtyBufferSkipsInvalidAndCancels(){
        QTemporaryDir dir;QVERIFY(dir.isValid());const auto write=[&](const QString&name,const QByteArray&bytes){QFile f(dir.filePath(name));QVERIFY(f.open(QIODevice::WriteOnly));QCOMPARE(f.write(bytes),bytes.size());};write("a.md","disk only");write("b.md",QStringLiteral("中文 target\nnext target").toUtf8());write("invalid.md",QByteArray(1,char(0xff)));write("other.txt","target");
        auto root=WorkspaceResourceReader::open(dir.path()).reader;QVERIFY(root);const auto metadata=root->inspect("a.md");QVERIFY(metadata.ok());QHash<QString,SearchBuffer> buffers{{"a.md",{"unsaved target",metadata.identity,true}}};auto cancel=std::make_shared<std::atomic_bool>(false);
        const auto result=searchWorkspace(root,"target",buffers,cancel);QCOMPARE(result.hits.size(),3);QVERIFY(!result.warning.isEmpty());bool dirty=false;for(const auto&hit:result.hits){QVERIFY(hit.end>hit.start);if(hit.path=="a.md"){dirty=true;QCOMPARE(hit.start,qsizetype(8));}QVERIFY(hit.path.endsWith(".md"));}QVERIFY(dirty);
        auto stale=buffers;stale["a.md"].identity="stale-identity";const auto rejected=searchWorkspace(root,"unsaved",stale,cancel);QVERIFY(rejected.hits.isEmpty());QVERIFY(!rejected.warning.isEmpty());
#ifdef Q_OS_WIN
        QHash<QString,SearchBuffer> alternate{{"A.MD",buffers["a.md"]}};QCOMPARE(searchWorkspace(root,"unsaved",alternate,cancel).hits.size(),1);
#endif
        cancel->store(true);QVERIFY(searchWorkspace(root,"target",{},cancel).cancelled);cancel->store(false);root->revoke();QVERIFY(searchWorkspace(root,"target",{},cancel).hits.isEmpty());
    }
};
int main(int argc,char**argv){initializeGuiRuntime();QApplication app(argc,argv);configureGuiApplication();ProductToolsTests tests;return QTest::qExec(&tests,argc,argv);}
#include "product_tools_tests.moc"
