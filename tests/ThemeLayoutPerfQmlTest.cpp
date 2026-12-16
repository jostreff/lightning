#include <QtTest/QtTest>

#include <QElapsedTimer>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>

#include "app/AppController.h"
#include "auth/AuthManager.h"
#include "models/PaginationController.h"
#include "models/RoomListModel.h"
#include "models/TimelineModel.h"
#include "matrix/MockMatrixClient.h"

namespace {
constexpr int kSignalTimeoutMs = 2000;
constexpr int kHangGuardMs = 15000;
constexpr int kEventCount = 300;

QList<TimelineEvent> makeMessages(int n)
{
    static const QStringList senders = {
        QStringLiteral("@alice:mock.local"),
        QStringLiteral("@bob:mock.local"),
        QStringLiteral("@carol:mock.local"),
        QStringLiteral("@dave:mock.local"),
        QStringLiteral("@erin:mock.local"),
    };
    static const QStringList names = { QStringLiteral("Alice"),
                                       QStringLiteral("Bob"),
                                       QStringLiteral("Carol"),
                                       QStringLiteral("Dave"),
                                       QStringLiteral("Erin") };
    QList<TimelineEvent> events;
    events.reserve(n);
    for (int i = 0; i < n; ++i) {
        TimelineEvent e;
        const int s = i % senders.size();
        e.sender = senders.at(s);
        e.senderDisplayName = names.at(s);
        e.body = (i % 7 == 0)
            ? QStringLiteral("a considerably longer message %1 that wraps "
                             "across several lines in the timeline view "
                             "whenever the available width changes at all")
                  .arg(i)
            : QStringLiteral("message %1 from %2 with some ordinary text")
                  .arg(i)
                  .arg(names.at(s));
        e.type = TimelineEvent::TextMessage;
        e.status = TimelineEvent::Sent;
        e.timestamp =
            QDateTime::currentDateTimeUtc().addSecs(-(n - i) * 60);
        events.append(e);
    }
    return events;
}

QQuickItem *itemAtViewRow(QQuickItem *timeline, int row)
{
    QQuickItem *item = nullptr;
    if (!QMetaObject::invokeMethod(timeline, "itemAtViewRow",
                                   Q_RETURN_ARG(QQuickItem *, item),
                                   Q_ARG(QVariant, row)))
        return nullptr;
    return item;
}
}

class ThemeLayoutPerfQmlTest : public QObject
{
    Q_OBJECT

    struct Boot {
        AppController controller{ AppController::MockBackend };
        QQmlApplicationEngine engine;
        QQuickWindow window;
        QStringList warnings;
        MockMatrixClient *mock = nullptr;
        QQuickItem *root = nullptr;
        QQuickItem *timeline = nullptr;
        QObject *theme = nullptr;
    };

    bool boot(Boot &b)
    {
        QSignalSpy loginSpy(b.controller.auth(),
                            &AuthManager::loginSucceeded);
        b.controller.auth()->login(QStringLiteral("https://mock.local"),
                                   QStringLiteral("alice"),
                                   QStringLiteral("unused"));
        if (!loginSpy.wait(kSignalTimeoutMs))
            return false;
        for (int i = 0; i < 50 && b.controller.roomList()->rowCount() <= 0;
             ++i)
            QTest::qWait(20);
        if (b.controller.roomList()->rowCount() <= 0)
            return false;
        b.mock = b.controller.findChild<MockMatrixClient *>();
        if (!b.mock)
            return false;
        const QString roomId = QStringLiteral("!general:mock.local");
        b.controller.setCurrentRoomId(roomId);
        b.mock->setPaginationDelayForTest(0);
        b.mock->resetTimelineForTest(roomId, makeMessages(kEventCount), 0);

        connect(&b.engine, &QQmlEngine::warnings, this,
                [&b](const QList<QQmlError> &errors) {
                    for (const auto &e : errors)
                        b.warnings << e.toString();
                });
        b.engine.rootContext()->setContextProperty("app", &b.controller);
        QSignalSpy createdSpy(&b.engine,
                              &QQmlApplicationEngine::objectCreated);
        b.engine.loadFromModule(QStringLiteral("MatrixClient"),
                                QStringLiteral("TimelinePane"));
        if (createdSpy.isEmpty() && !createdSpy.wait(kSignalTimeoutMs))
            return false;
        if (createdSpy.isEmpty())
            return false;
        b.root = qobject_cast<QQuickItem *>(
            createdSpy.at(0).at(0).value<QObject *>());
        if (!b.root)
            return false;
        b.theme = b.engine.singletonInstance<QObject *>(
            QStringLiteral("MatrixClient"), QStringLiteral("AppTheme"));
        if (!b.theme)
            return false;
        b.window.resize(760, 620);
        b.root->setParentItem(b.window.contentItem());
        b.root->setSize(QSizeF(b.window.width(), b.window.height()));
        b.window.show();

        b.timeline = b.root->findChild<QQuickItem *>(
            QStringLiteral("timelineListView"));
        if (!b.timeline)
            return false;
        for (int i = 0; i < 200; ++i) {
            QCoreApplication::processEvents();
            const bool ready =
                b.timeline->property("presentationReady").toBool()
                && b.timeline->property("count").toInt() >= kEventCount
                && !b.controller.pagination()->busy();
            if (ready)
                return true;
            QTest::qWait(10);
        }
        return false;
    }

    // Geometry signature whose stability means the frame has settled.
    QString signature(Boot &b)
    {
        QString sig = QStringLiteral("%1|%2|%3")
                          .arg(b.timeline->property("contentHeight").toReal())
                          .arg(b.timeline->property("contentY").toReal())
                          .arg(b.timeline->property("count").toInt());
        const int last = b.timeline->property("count").toInt() - 1;
        for (int row : { 0, 10, kEventCount / 2, last }) {
            if (row < 0)
                continue;
            if (QQuickItem *item = itemAtViewRow(b.timeline, row))
                sig += QStringLiteral("|%1x%2@%3")
                           .arg(item->width())
                           .arg(item->height())
                           .arg(item->y());
        }
        return sig;
    }

    struct Timed {
        qint64 syncMs = -1;
        qint64 settleMs = -1;
    };

    // Runs `action`, then drains the event loop until the timeline geometry
    // is stable. syncMs is the GUI-thread block before returning control;
    // settleMs includes the deferred relayout.
    template<typename Action>
    Timed timeSettled(Boot &b, Action &&action)
    {
        QElapsedTimer timer;
        timer.start();
        action();
        Timed t;
        t.syncMs = timer.elapsed();
        QString prev = signature(b);
        int stable = 0;
        const qint64 deadline =
            QDateTime::currentMSecsSinceEpoch() + kHangGuardMs;
        while (QDateTime::currentMSecsSinceEpoch() < deadline) {
            QCoreApplication::processEvents();
            QTest::qWait(5);
            const QString now = signature(b);
            if (now == prev) {
                if (++stable >= 4)
                    break;
            } else {
                stable = 0;
                prev = now;
            }
        }
        t.settleMs = timer.elapsed();
        return t;
    }

    QStringList checkNoTeardown(Boot &b, const QSignalSpy &resetSpy,
                                QQuickItem *delegateBefore,
                                const char *what)
    {
        QStringList problems;
        if (resetSpy.count() != 0)
            problems << QStringLiteral("%1 reset the timeline model (%2 resets)")
                            .arg(QString::fromLatin1(what))
                            .arg(resetSpy.count());
        if (itemAtViewRow(b.timeline, 10) != delegateBefore)
            problems << QStringLiteral(
                            "%1 recreated delegates (itemAtViewRow(10) "
                            "changed identity)")
                            .arg(QString::fromLatin1(what));
        return problems;
    }

private Q_SLOTS:
    void themeLayoutFontResizeSettleTimes()
    {
        Boot b;
        QVERIFY2(boot(b), "harness boot failed");
        QVERIFY(b.controller.timeline()->rowCount() >= kEventCount);
        qInfo("devicePixelRatio=%1 rows=%d viewRows=%d",
              b.window.devicePixelRatio(),
              b.controller.timeline()->rowCount(),
              b.timeline->property("count").toInt());

        // Micro-costs behind a theme switch, independent of relayout.
        // paletteForTheme(5) is the deep-scan case: the precomputed-luminance
        // fit evaluates at most ~4060 luminances per call for any theme
        // (9 fits, each <=11 surfaces once + <=401 candidates); the old
        // per-try recomputation measured 8340 for theme 5.
        {
            QVariant out;
            QVERIFY(QMetaObject::invokeMethod(b.theme,
                                              "resetLuminanceEvals"));
            QVERIFY(QMetaObject::invokeMethod(
                b.theme, "paletteForTheme", Q_RETURN_ARG(QVariant, out),
                Q_ARG(QVariant, 5)));
            QVariant evals;
            QVERIFY(QMetaObject::invokeMethod(
                b.theme, "luminanceEvals", Q_RETURN_ARG(QVariant, evals)));
            const qint64 count = evals.toLongLong();
            qInfo("paletteForTheme(5) luminanceEvals=%lld",
                  static_cast<long long>(count));
            QVERIFY2(count > 0 && count < 5000,
                     qPrintable(QStringLiteral(
                                    "paletteForTheme(5) evaluated luminance "
                                    "%1 times (budget 5000)")
                                    .arg(count)));
            QElapsedTimer timer;
            timer.start();
            for (int i = 0; i < 100; ++i) {
                QVERIFY(QMetaObject::invokeMethod(
                    b.theme, "paletteForTheme", Q_RETURN_ARG(QVariant, out),
                    Q_ARG(QVariant, 11)));
            }
            const qint64 paletteTotal = timer.elapsed();
            qInfo("paletteForTheme(11) x100 totalMs=%lld avgMs=%.2f",
                  static_cast<long long>(paletteTotal),
                  double(paletteTotal) / 100.0);
            QElapsedTimer userTimer;
            userTimer.start();
            for (int i = 0; i < kEventCount; ++i) {
                QVERIFY(QMetaObject::invokeMethod(
                    b.theme, "userColor", Q_RETURN_ARG(QVariant, out),
                    Q_ARG(QVariant,
                          QStringLiteral("@alice:mock.local"))));
            }
            const qint64 userTotal = userTimer.elapsed();
            qInfo("userColor x%d totalMs=%lld", kEventCount,
                  static_cast<long long>(userTotal));
            QVERIFY2(userTotal < 1000,
                     qPrintable(QStringLiteral(
                                    "userColor x%1 took %2 ms")
                                    .arg(kEventCount)
                                    .arg(userTotal)));
        }

        QStringList problems;
        const auto run = [this, &b, &problems](const char *label,
                                         auto &&action) {
            QSignalSpy resetSpy(b.controller.timeline(),
                                SIGNAL(modelAboutToBeReset()));
            QQuickItem *before = itemAtViewRow(b.timeline, 10);
            const Timed t = timeSettled(b, action);
            qInfo("%s syncMs=%lld settleMs=%lld resets=%d", label,
                  static_cast<long long>(t.syncMs),
                  static_cast<long long>(t.settleMs), resetSpy.count());
            if (t.settleMs < 0 || t.settleMs >= kHangGuardMs)
                problems << QStringLiteral("%1 never settled")
                                .arg(QString::fromLatin1(label));
            else if (t.settleMs >= 1000 || t.syncMs >= 1000)
                problems << QStringLiteral(
                                "%1 blocked the GUI thread too long "
                                "(syncMs=%2 settleMs=%3, budget 1000 ms)")
                                .arg(QString::fromLatin1(label))
                                .arg(t.syncMs)
                                .arg(t.settleMs);
            problems << checkNoTeardown(b, resetSpy, before, label);
            return t;
        };

        // Theme switch (settings write + the mode write Main.qml's Binding
        // performs), there and back.
        run("theme->2", [&] {
            b.controller.settings()->setTheme(SettingsManager::DarkTheme);
            b.theme->setProperty("mode", 2);
        });
        QVERIFY(b.theme->property("mode").toInt() == 2);
        run("theme->11", [&] {
            b.controller.settings()->setTheme(SettingsManager::StormTheme);
            b.theme->setProperty("mode", 11);
        });
        QVERIFY(b.theme->property("mode").toInt() == 11);

        // Layout switches: bubbles (1), compact (2), small avatars (3).
        for (int layout : { 1, 2, 3, 0 }) {
            run(qPrintable(QStringLiteral("layout->%1").arg(layout)),
                [&] { b.controller.settings()->setMessageLayout(layout); });
            QVERIFY(b.controller.settings()->messageLayout() == layout);
        }

        // Font scale, as the settings slider drives it.
        run("textScale->140", [&] {
            b.controller.settings()->setTextScale(140);
            b.theme->setProperty("textScale", 1.4);
        });
        QVERIFY(qAbs(b.theme->property("textScale").toReal() - 1.4) < 0.001);
        run("textScale->100", [&] {
            b.controller.settings()->setTextScale(100);
            b.theme->setProperty("textScale", 1.0);
        });

        // Window resize with the timeline open, there and back.
        run("resize->1100x850", [&] {
            b.window.resize(1100, 850);
            b.root->setSize(QSizeF(1100, 850));
        });
        QVERIFY(b.window.width() == 1100);
        run("resize->760x620", [&] {
            b.window.resize(760, 620);
            b.root->setSize(QSizeF(760, 620));
        });
        QVERIFY(b.window.width() == 760);

        // Maximise (offscreen may not honour it; the resize above is the
        // same relayout path), then restore.
        run("maximise", [&] { b.window.setVisibility(QWindow::Maximized); });
        run("restore-windowed", [&] {
            b.window.setVisibility(QWindow::Windowed);
            b.window.resize(760, 620);
            b.root->setSize(QSizeF(760, 620));
        });

        QVERIFY2(problems.isEmpty(),
                 qPrintable(problems.join(QStringLiteral("\n"))));

        // No binding loops may have been triggered by any interaction.
        QStringList loops;
        for (const QString &w : b.warnings) {
            if (w.contains(QStringLiteral("Binding loop")))
                loops << w;
        }
        QVERIFY2(loops.isEmpty(),
                 qPrintable(QStringLiteral("binding loops on this surface:\n%1")
                                .arg(loops.join(QStringLiteral("\n")))));
    }
};

QTEST_MAIN(ThemeLayoutPerfQmlTest)
#include "ThemeLayoutPerfQmlTest.moc"
