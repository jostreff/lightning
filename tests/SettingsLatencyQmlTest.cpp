
#include <QtTest/QtTest>

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>

#include "app/AppController.h"
#include "auth/AuthManager.h"

namespace {

constexpr int kSignalTimeoutMs = 5000;

qint64 settleMs(QElapsedTimer &timer)
{
    QCoreApplication::processEvents();
    QTest::qWait(1);
    QCoreApplication::processEvents();
    return timer.elapsed();
}

QStringList g_latencyLines;

void logMs(const char *name, qint64 ms)
{
    const QString line = QStringLiteral("settingsLatency %1 %2 ms")
                             .arg(QLatin1String(name))
                             .arg(ms);
    g_latencyLines.append(line);
    qInfo().noquote() << line;
}

void writeLatencyFile()
{
    const QString path = QStringLiteral("%1/../out/settings-latency.txt")
                             .arg(QDir::currentPath());
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        for (const QString &line : g_latencyLines)
            file.write(qPrintable(line + QLatin1Char('\n')));
    }
}

}

class SettingsLatencyQmlTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
    AppController *m_controller = nullptr;
    QQmlApplicationEngine *m_engine = nullptr;
    QQuickWindow *m_window = nullptr;
    QStringList m_warnings;

    static QQuickItem *findItem(QQuickItem *parent, const QString &name)
    {
        if (!parent)
            return nullptr;
        if (parent->objectName() == name)
            return parent;
        const auto children = parent->childItems();
        for (QQuickItem *child : children) {
            if (QQuickItem *hit = findItem(child, name))
                return hit;
        }
        return nullptr;
    }

    QQuickItem *item(const char *name) const
    {
        return findItem(m_window->contentItem(), QLatin1String(name));
    }

    QQuickItem *screen() const
    {
        return item("settingsScreenRoot");
    }

    QObject *popup(const char *name) const
    {
        return m_window->findChild<QObject *>(QLatin1String(name));
    }

    void clickItem(QQuickItem *target)
    {
        const QPoint where = target->mapToScene(
            QPointF(target->width() / 2, target->height() / 2)).toPoint();
        QTest::mouseClick(m_window, Qt::LeftButton, Qt::NoModifier, where);
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("settings-latency-qml-test"));
        QSettings().clear();

        m_controller = new AppController(AppController::MockBackend);
        m_engine = new QQmlApplicationEngine;
        connect(m_engine, &QQmlEngine::warnings, this,
                [this](const QList<QQmlError> &warnings) {
                    for (const auto &w : warnings) {
                        const QString text = w.toString();
                        if (text.contains(QLatin1String(
                                "QQuickImage: Host mock.local not found")))
                            continue;
                        m_warnings.append(text);
                    }
                });
        m_engine->rootContext()->setContextProperty(QStringLiteral("app"),
                                                    m_controller);
        QSignalSpy createdSpy(m_engine,
                              &QQmlApplicationEngine::objectCreated);
        m_engine->loadFromModule(QStringLiteral("MatrixClient"),
                                 QStringLiteral("Main"));
        if (createdSpy.isEmpty())
            QVERIFY(createdSpy.wait(kSignalTimeoutMs));
        m_window = qobject_cast<QQuickWindow *>(
            createdSpy.at(0).at(0).value<QObject *>());
        QVERIFY(m_window);
        m_window->setWidth(1374);
        m_window->setHeight(944);
        QVERIFY(QTest::qWaitForWindowExposed(m_window));

        QSignalSpy loginSpy(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("mock-password-fixture"));
        QVERIFY(loginSpy.wait(kSignalTimeoutMs));
        QTRY_VERIFY(m_controller->loggedIn());
        m_controller->setCurrentRoomId(QStringLiteral("!general:mock.local"));
        QCoreApplication::processEvents();
    }

    void cleanupTestCase()
    {
        delete m_engine;
        delete m_controller;
    }

    void searchRevealIntoUnvisitedShortcutsSectionFlashesHalo()
    {
        m_controller->showSettingsSection(QStringLiteral("appearance"));
        QTRY_VERIFY_WITH_TIMEOUT(item("settingsSearchField"), 5000);
        QVERIFY2(!item("shortcutRow_nav.historyBack"),
                 "the shortcuts section was already built before its first visit");
        auto *screenRoot = screen();
        auto *search = item("settingsSearchField");
        auto *flick = item("settingsContentFlick");
        QVERIFY(screenRoot && search && flick);
        search->setProperty("text", QStringLiteral("Alt+Left"));
        QCoreApplication::processEvents();
        int hitIndex = -1;
        const QVariantList hits =
            screenRoot->property("matchedSearchResults").toList();
        for (int i = 0; i < hits.size(); ++i) {
            if (hits.at(i).toMap().value(QStringLiteral("anchor")).toString()
                == QStringLiteral("shortcutRow_nav.historyBack"))
                hitIndex = i;
        }
        QVERIFY2(hitIndex >= 0,
                 "searching \"Alt+Left\" returns no History Back shortcut");
        auto *title = item(qPrintable(
            QStringLiteral("settingsSearchResultTitle_%1").arg(hitIndex)));
        QVERIFY2(title, "the shortcut search result has no title item");

        clickItem(title);
        QQuickItem *row = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT(
            (row = item("shortcutRow_nav.historyBack")) != nullptr, 5000);
        auto *halo = item("settingsSearchRevealHalo");
        QVERIFY(row && halo);

        qreal top = -1;
        qreal contentY = -1;
        qreal haloOpacity = 0;
        qreal haloY = -1;
        QString section;
        bool revealed = false;
        for (int i = 0; i < 500; ++i) {
            auto *content =
                flick->property("contentItem").value<QQuickItem *>();
            section = screenRoot->property("section").toString();
            if (content && section == QLatin1String("shortcuts")
                && row->isVisible() && halo->opacity() > 0.5) {
                top = row->mapToItem(content, QPointF(0, 0)).y();
                contentY = flick->property("contentY").toReal();
                if (top >= contentY && top <= contentY + flick->height()) {
                    haloOpacity = halo->opacity();
                    haloY = halo->y();
                    revealed = true;
                    break;
                }
            }
            QTest::qWait(10);
        }
        search->setProperty("text", QString());
        QCoreApplication::processEvents();

        QVERIFY2(revealed,
                 "a search reveal into an unvisited section never scrolled "
                 "to the row with the halo lit");
        QCOMPARE(section, QStringLiteral("shortcuts"));
        QVERIFY2(contentY > 0.0,
                 "clicking the shortcut result left the page at the top");
        QVERIFY2(top >= contentY && top <= contentY + flick->height(),
                 qPrintable(QStringLiteral(
                     "the shortcut row is at %1 and the viewport shows %2..%3")
                         .arg(top).arg(contentY).arg(contentY + flick->height())));
        QVERIFY2(haloOpacity > 0.5, "the reveal halo never lit");
        QVERIFY2(qAbs(haloY - top) < 12.0,
                 qPrintable(QStringLiteral(
                     "the halo is at y=%1 and the row it names at y=%2")
                         .arg(haloY).arg(top)));
    }

    void navigationSweepKeepsVisitedSectionsAcrossClose()
    {
        QElapsedTimer timer;

        timer.start();
        m_controller->showSettings();
        settleMs(timer);
        QTRY_VERIFY_WITH_TIMEOUT(screen(), 5000);
        logMs("open-first", timer.elapsed());
        QCOMPARE(int(m_controller->currentScreen()),
                 int(AppController::SettingsScreen));

        QVERIFY2(!item("noiseSuppressionCard"),
                 "the Labs section was already built before its first visit");
        timer.start();
        m_controller->showSettingsSection(QStringLiteral("labs"));
        QVERIFY2(!item("noiseSuppressionCard"),
                 "switching to Labs built its section synchronously");
        QTRY_VERIFY_WITH_TIMEOUT(item("noiseSuppressionCard"), 5000);
        logMs("visit-labs-async", timer.elapsed());

        struct SectionCase {
            const char *key;
            const char *marker;
        };
        const SectionCase sections[] = {
            { "privacy", "videoPrefetchCheck" },
            { "notifications", "notificationsEnabledCheck" },
            { "sound", "callDeviceSettings" },
            { "shortcuts", "shortcutsHeading" },
            { "sessions", "sessionsHeading" },
            { "account", "accountIdentityCard" },
            { "chat", "showRoomActivityCheck" },
            { "layout", "layoutPresetControl" },
            { "labs", "noiseSuppressionCard" },
            { "about", "aboutAppLogo" },
            { "updates", "updatesSection" },
            { "appearance", "matchSystemSwitch" },
        };
        for (const SectionCase &section : sections) {
            timer.start();
            m_controller->showSettingsSection(
                QString::fromLatin1(section.key));
            settleMs(timer);
            QTRY_VERIFY_WITH_TIMEOUT(item(section.marker), 5000);
            if (QLatin1String(section.key) == QLatin1String("shortcuts")) {
                QTRY_VERIFY_WITH_TIMEOUT(
                    item("shortcutRow_dialog.previousItem"), 5000);
            }
            logMs(qPrintable(QStringLiteral("visit-%1").arg(
                                 QLatin1String(section.key))),
                  timer.elapsed());
        }

        QPointer<QQuickItem> privacyItem = item("videoPrefetchCheck");
        QVERIFY(privacyItem);
        const QStringList keptBefore =
            screen()->property("keptSections").toStringList();
        QVERIFY(keptBefore.contains(QStringLiteral("privacy")));
        QVERIFY(keptBefore.contains(QStringLiteral("shortcuts")));

        auto *closeButton = item("settingsCloseButton");
        QVERIFY(closeButton);
        timer.start();
        clickItem(closeButton);
        const qint64 closeMs = settleMs(timer);
        logMs("close-X", closeMs);
        QTRY_COMPARE_WITH_TIMEOUT(int(m_controller->currentScreen()),
                                  int(AppController::MainScreen), 3000);
        QVERIFY2(!privacyItem.isNull(),
                 "closing Settings destroyed the visited Privacy section");
        QCOMPARE(screen()->property("keptSections").toStringList(),
                 keptBefore);

        timer.start();
        m_controller->showSettingsSection(QStringLiteral("privacy"));
        const qint64 reopenMs = settleMs(timer);
        logMs("reopen-switch-privacy", reopenMs);
        QCOMPARE(item("videoPrefetchCheck"),
                 static_cast<QQuickItem *>(privacyItem));
        QTRY_VERIFY(item("videoPrefetchCheck")->isVisible());

        const bool invoked = QMetaObject::invokeMethod(
            screen(), "refreshOutlineActive");
        timer.start();
        QTest::qWait(120);
        QCoreApplication::processEvents();
        QTRY_COMPARE_WITH_TIMEOUT(
            (QMetaObject::invokeMethod(screen(), "refreshOutlineActive"),
             screen()->property("outlineActive").toInt()),
            0, 5000);
        logMs(invoked ? "outline-settle-after-switch"
                      : "outline-settle (refreshOutlineActive not invokable)",
              timer.elapsed());
        {
            const QString line =
                QStringLiteral("settingsLatency outlineActive=%1")
                    .arg(screen()->property("outlineActive").toInt());
            g_latencyLines.append(line);
            qInfo().noquote() << line;
        }

        timer.start();
        QTest::keyClick(m_window, Qt::Key_Escape);
        const qint64 escMs = settleMs(timer);
        logMs("close-Esc", escMs);
        QTRY_COMPARE_WITH_TIMEOUT(int(m_controller->currentScreen()),
                                  int(AppController::MainScreen), 3000);
        QVERIFY(!privacyItem.isNull());

        m_controller->showSettingsSection(QStringLiteral("appearance"));
        QCoreApplication::processEvents();
        auto *loader = item("themeEditorLoader");
        QVERIFY(loader);
        timer.start();
        loader->setProperty("active", true);
        bool opened = false;
        while (timer.elapsed() < kSignalTimeoutMs) {
            QCoreApplication::processEvents();
            QObject *dialog = popup("themeEditorDialog");
            if (dialog && dialog->property("opened").toBool()) {
                opened = true;
                break;
            }
            QTest::qWait(10);
        }
        logMs("themeEditor-open", timer.elapsed());
        QVERIFY2(opened, "the theme editor never opened");
        QObject *dialog = popup("themeEditorDialog");
        QVERIFY(dialog);
        QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
        QTRY_VERIFY_WITH_TIMEOUT(!loader->property("active").toBool(), 3000);

        for (const QString &warning : m_warnings) {
            QVERIFY2(!warning.contains(QLatin1String("Binding loop")),
                     qPrintable(warning));
        }

        m_controller->showMain();
        QCoreApplication::processEvents();
        writeLatencyFile();
    }

    void closingSettingsWipesSectionSecrets()
    {
        // Shown-gated wipes fire on the shown transition, so each section closes while shown.
        m_controller->showSettingsSection(QStringLiteral("account"));
        QTRY_VERIFY_WITH_TIMEOUT(item("networkRoutePasswordField"), 5000);
        item("networkRoutePasswordField")->setProperty(
            "text", QStringLiteral("proxy-secret"));
        QTRY_VERIFY_WITH_TIMEOUT(item("currentPasswordField"), 5000);
        item("currentPasswordField")->setProperty(
            "text", QStringLiteral("current-secret"));
        item("newPasswordField")->setProperty(
            "text", QStringLiteral("new-secret"));
        item("confirmPasswordField")->setProperty(
            "text", QStringLiteral("confirm-secret"));
        QTRY_VERIFY_WITH_TIMEOUT(item("deactivateConfirmationField"), 5000);
        item("deactivateConfirmationField")->setProperty(
            "text", QStringLiteral("deactivate"));
        item("eraseMessagesCheck")->setProperty("checked", true);
        QCOMPARE(item("currentPasswordField")->property("text").toString(),
                 QStringLiteral("current-secret"));

        auto *closeButton = item("settingsCloseButton");
        QVERIFY(closeButton);
        clickItem(closeButton);
        QTRY_COMPARE_WITH_TIMEOUT(int(m_controller->currentScreen()),
                                  int(AppController::MainScreen), 3000);

        m_controller->showSettingsSection(QStringLiteral("account"));
        QTRY_VERIFY_WITH_TIMEOUT(item("networkRoutePasswordField"), 5000);
        QCOMPARE(item("networkRoutePasswordField")->property("text").toString(),
                 QStringLiteral(""));
        QCOMPARE(item("currentPasswordField")->property("text").toString(),
                 QStringLiteral(""));
        QCOMPARE(item("newPasswordField")->property("text").toString(),
                 QStringLiteral(""));
        QCOMPARE(item("confirmPasswordField")->property("text").toString(),
                 QStringLiteral(""));
        QCOMPARE(item("deactivateConfirmationField")->property("text").toString(),
                 QStringLiteral(""));
        QCOMPARE(item("eraseMessagesCheck")->property("checked").toBool(), false);

        m_controller->showSettingsSection(QStringLiteral("sessions"));
        QTRY_VERIFY_WITH_TIMEOUT(item("sessionsRecoveryField"), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(item("plainVerifyRecoveryField"), 5000);

        m_controller->showSettingsSection(QStringLiteral("privacy"));
        QTRY_VERIFY_WITH_TIMEOUT(item("appLockSettingsSection"), 5000);
        auto *appLock = item("appLockSettingsSection");
        QVERIFY(appLock);
        QVERIFY(QMetaObject::invokeMethod(
            appLock, "begin", Q_ARG(QVariant, QStringLiteral("enable"))));
        QTRY_VERIFY_WITH_TIMEOUT(item("appLockNewField"), 5000);
        item("appLockNewField")->setProperty(
            "text", QStringLiteral("secret-new-passcode"));
        QCOMPARE(item("appLockSettingsSection")->property("editorMode").toString(),
                 QStringLiteral("enable"));
        QTRY_VERIFY_WITH_TIMEOUT(item("roomKeyImportPanel"), 5000);
        auto *importPanel = item("roomKeyImportPanel");
        QVERIFY(importPanel);
        importPanel->setProperty(
            "selectedFileUrl",
            QUrl(QStringLiteral("file:///tmp/keys.lightning-export")));
        QCoreApplication::processEvents();
        QTRY_VERIFY_WITH_TIMEOUT(item("roomKeyImportPassphraseField"), 5000);
        item("roomKeyImportPassphraseField")->setProperty(
            "text", QStringLiteral("import-secret"));
        QTRY_VERIFY_WITH_TIMEOUT(item("roomKeyExportPassphraseField"), 5000);
        item("roomKeyExportPassphraseField")->setProperty(
            "text", QStringLiteral("export-secret"));
        item("roomKeyExportConfirmField")->setProperty(
            "text", QStringLiteral("export-confirm-secret"));
        QTRY_VERIFY_WITH_TIMEOUT(item("recoveryInputField"), 5000);
        item("recoveryInputField")->setProperty(
            "text", QStringLiteral("recovery-secret"));
        QTRY_VERIFY_WITH_TIMEOUT(item("crossSigningSetupCard"), 5000);
        item("crossSigningSetupCard")->setProperty(
            "pendingConfirm", QStringLiteral("reset"));
        item("crossSigningPasswordField")->setProperty(
            "text", QStringLiteral("account-secret"));
        item("crossSigningCurrentRecoveryKey")->setProperty(
            "text", QStringLiteral("current-key-secret"));
        QTRY_VERIFY_WITH_TIMEOUT(item("healthRecoveryField"), 5000);
        item("healthRecoveryField")->setProperty(
            "text", QStringLiteral("health-recovery-secret"));
        item("sessionsRecoveryField")->setProperty(
            "text", QStringLiteral("sessions-recovery-secret"));
        item("plainVerifyRecoveryField")->setProperty(
            "text", QStringLiteral("plain-verify-secret"));
        QCOMPARE(item("healthRecoveryField")->property("text").toString(),
                 QStringLiteral("health-recovery-secret"));
        QCOMPARE(item("sessionsRecoveryField")->property("text").toString(),
                 QStringLiteral("sessions-recovery-secret"));
        QCOMPARE(item("plainVerifyRecoveryField")->property("text").toString(),
                 QStringLiteral("plain-verify-secret"));
        QCOMPARE(item("appLockNewField")->property("text").toString(),
                 QStringLiteral("secret-new-passcode"));

        closeButton = item("settingsCloseButton");
        QVERIFY(closeButton);
        clickItem(closeButton);
        QTRY_COMPARE_WITH_TIMEOUT(int(m_controller->currentScreen()),
                                  int(AppController::MainScreen), 3000);

        m_controller->showSettingsSection(QStringLiteral("privacy"));
        QTRY_VERIFY_WITH_TIMEOUT(item("appLockSettingsSection"), 5000);
        QCOMPARE(item("appLockSettingsSection")->property("editorMode").toString(),
                 QStringLiteral(""));
        QCOMPARE(item("appLockNewField")->property("text").toString(),
                 QStringLiteral(""));
        QCOMPARE(item("roomKeyImportPassphraseField")->property("text").toString(),
                 QStringLiteral(""));
        QCOMPARE(item("roomKeyImportPanel")->property("selectedFileUrl").toString(),
                 QStringLiteral(""));
        QCOMPARE(item("roomKeyExportPassphraseField")->property("text").toString(),
                 QStringLiteral(""));
        QCOMPARE(item("roomKeyExportConfirmField")->property("text").toString(),
                 QStringLiteral(""));
        QCOMPARE(item("recoveryInputField")->property("text").toString(),
                 QStringLiteral(""));
        QCOMPARE(item("crossSigningSetupCard")->property("pendingConfirm").toString(),
                 QStringLiteral(""));
        QCOMPARE(item("crossSigningPasswordField")->property("text").toString(),
                 QStringLiteral(""));
        QCOMPARE(item("crossSigningCurrentRecoveryKey")->property("text").toString(),
                 QStringLiteral(""));
        QCOMPARE(item("healthRecoveryField")->property("text").toString(),
                 QStringLiteral(""));
        QTRY_VERIFY_WITH_TIMEOUT(item("sessionsRecoveryField"), 5000);
        QCOMPARE(item("sessionsRecoveryField")->property("text").toString(),
                 QStringLiteral(""));
        QTRY_VERIFY_WITH_TIMEOUT(item("plainVerifyRecoveryField"), 5000);
        QCOMPARE(item("plainVerifyRecoveryField")->property("text").toString(),
                 QStringLiteral(""));

        m_controller->showSettingsSection(QStringLiteral("sessions"));
        QTRY_VERIFY_WITH_TIMEOUT(item("sessionsRecoveryField"), 5000);

        m_controller->showMain();
        QCoreApplication::processEvents();
    }
};

int main(int argc, char *argv[])
{
    QGuiApplication app(argc, argv);
    SettingsLatencyQmlTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "SettingsLatencyQmlTest.moc"
