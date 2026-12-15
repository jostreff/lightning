// Server-side message search: debounced dispatch, roomName resolution against
// the room list, next_batch paging, stale superseding, scope-change clears
// and sign-out invalidation. Encrypted rooms are excluded by the server, which
// this mock cannot observe.

#include "app/SettingsManager.h"
#include "matrix/MockMatrixClient.h"
#include "models/MessageSearchController.h"
#include "profile/UserProfileResolver.h"

#include <QElapsedTimer>
#include <QFile>
#include <QSet>
#include <QSettings>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>
#include <algorithm>
#include <QtTest/QtTest>

namespace {
constexpr int kSignalTimeoutMs = 3000;

QVariantMap resultRow(const QString &roomId, const QString &eventId,
                      const QString &body)
{
    QVariantMap row;
    row.insert(QStringLiteral("roomId"), roomId);
    row.insert(QStringLiteral("eventId"), eventId);
    row.insert(QStringLiteral("sender"), QStringLiteral("@bob:mock.local"));
    row.insert(QStringLiteral("senderDisplayName"), QStringLiteral("Bob"));
    row.insert(QStringLiteral("senderAvatarUrl"), QString());
    row.insert(QStringLiteral("timestampMs"), qint64(1700000000000));
    row.insert(QStringLiteral("msgtype"), QStringLiteral("m.text"));
    row.insert(QStringLiteral("body"), body);
    return row;
}

class PagedLocalSearchClient final : public MockMatrixClient
{
    Q_OBJECT
public:
    QList<int> limits;
    int available = 0;

    quint64 localSearch(const QString &query, const QString &roomId,
                        int limit, int offset) override
    {
        Q_UNUSED(query);
        Q_UNUSED(roomId);
        Q_UNUSED(offset);
        limits.append(limit);
        const quint64 op = ++m_fakeOp;
        QVariantList rows;
        for (int i = 0; i < qMin(limit, available); ++i) {
            rows.append(resultRow(QStringLiteral("!general:mock.local"),
                                  QStringLiteral("$e%1").arg(i),
                                  QStringLiteral("needle %1").arg(i)));
        }
        QTimer::singleShot(0, this, [this, op, rows] {
            Q_EMIT localSearchFinished(op, true, QString(), 3, rows);
        });
        return op;
    }

private:
    // The mock's own op counter is private and nothing here runs the base
    // implementation; any distinct non-zero id serves.
    quint64 m_fakeOp = 1000000;
};

class FixedLocalSearchClient final : public MockMatrixClient
{
    Q_OBJECT
public:
    QVariantList rows;

    quint64 localSearch(const QString &, const QString &, int, int) override
    {
        const quint64 op = ++m_fakeOp;
        const QVariantList answer = rows;
        QTimer::singleShot(0, this, [this, op, answer] {
            Q_EMIT localSearchFinished(op, true, QString(), 3, answer);
        });
        return op;
    }

private:
    quint64 m_fakeOp = 2000000;
};

class RecordingLocalSearchClient final : public MockMatrixClient
{
    Q_OBJECT
public:
    QString lastRoom;
    QString lastQuery;
    QVariantList rows;
    int calls = 0;

    quint64 localSearch(const QString &query, const QString &roomId,
                        int, int) override
    {
        lastRoom = roomId;
        lastQuery = query;
        ++calls;
        const quint64 op = ++m_fakeOp;
        const QVariantList answer = rows;
        QTimer::singleShot(0, this, [this, op, answer] {
            Q_EMIT localSearchFinished(op, true, QString(), 3, answer);
        });
        return op;
    }

private:
    quint64 m_fakeOp = 4000000;
};

class EndlessServerClient final : public MockMatrixClient
{
    Q_OBJECT
public:
    int pagesServed = 0;

    quint64 searchMessages(const QString &, const QString &, const QString &,
                           int, const QVariantMap &) override
    {
        const quint64 op = ++m_fakeOp;
        ++pagesServed;
        QTimer::singleShot(0, this, [this, op] {
            Q_EMIT messageSearchFinished(
                op, true,
                QVariantList{ resultRow(QStringLiteral("!general:mock.local"),
                                        QStringLiteral("$p%1").arg(op),
                                        QStringLiteral("plain text")) },
                QStringLiteral("more"), 100, QString());
        });
        return op;
    }

private:
    quint64 m_fakeOp = 3000000;
};
TimelineEvent linkedMessage(const QString &eventId, const QString &body,
                           qint64 tsMs)
{
    TimelineEvent event;
    event.eventId = eventId;
    event.sender = QStringLiteral("@bob:mock.local");
    event.senderDisplayName = QStringLiteral("Bob");
    event.body = body;
    event.timestamp = QDateTime::fromMSecsSinceEpoch(tsMs);
    return event;
}

class ManualSearchClient final : public MockMatrixClient
{
public:
    quint64 searchMessages(const QString &, const QString &, const QString &,
                           int, const QVariantMap &) override
    {
        serverOp = ++nextOp;
        return serverOp;
    }
    quint64 localSearch(const QString &, const QString &, int, int) override
    {
        localOp = ++nextOp;
        return localOp;
    }
    void answerServer(const QVariantList &rows,
                      const QString &nextBatch = QString())
    {
        answerServer(rows, nextBatch, static_cast<quint64>(rows.size()));
    }
    void answerServer(const QVariantList &rows, const QString &nextBatch,
                      quint64 count)
    {
        Q_EMIT messageSearchFinished(serverOp, true, rows, nextBatch,
                                     count, QString());
    }
    void answerLocal(const QVariantList &rows)
    {
        Q_EMIT localSearchFinished(localOp, true, QString(), 3, rows);
    }
    quint64 serverOp = 0;
    quint64 localOp = 0;
    quint64 nextOp = 4000000;
};

class DeepIndexClient final : public MockMatrixClient
{
    Q_OBJECT
public:
    quint64 answer = 0;
    int asked = 0;
    quint64 coverageOp = 0;
    quint64 cancelled = 0;
    quint64 requestRoomSearchCoverage(const QString &) override { return ++coverageOp; }
    void cancelRoomSearchIndex(quint64 op) override { cancelled = op; }

    quint64 deepenSearchIndex(const QString &) override
    {
        ++asked;
        return answer;
    }
};

class IndexJobClient final : public MockMatrixClient
{
    Q_OBJECT
public:
    quint64 jobOp = 0;
    quint64 statusOp = 0;
    bool confirmPause = true;
    bool confirmCancel = true;
    bool emitStartProgress = true;

    quint64 indexAllRooms(bool resumeOnly) override
    {
        indexAllStarts.append(resumeOnly);
        if (jobOp != 0)
            return ++m_controlOp;
        jobOp = ++m_startOp;
        const quint64 op = jobOp;
        if (!emitStartProgress)
            return op;
        QTimer::singleShot(0, this, [this, op] {
            Q_EMIT searchIndexAllProgress(
                op, indexStatus(QStringLiteral("running"), 0, 10));
        });
        return op;
    }

    quint64 indexAllRoomsInBackground() override
    {
        ++indexAllBackgroundStarts;
        return indexAllRooms(true);
    }

    quint64 pauseIndexAll() override
    {
        ++indexAllPauses;
        const quint64 control = ++m_controlOp;
        const quint64 job = jobOp;
        if (!confirmPause || job == 0)
            return control;
        QTimer::singleShot(0, this, [this, job] {
            Q_EMIT searchIndexAllProgress(
                job, indexStatus(QStringLiteral("paused"), 0, 10));
        });
        return control;
    }

    quint64 cancelIndexAll() override
    {
        ++indexAllCancels;
        const quint64 control = ++m_controlOp;
        const quint64 job = jobOp;
        jobOp = 0;
        if (!confirmCancel || job == 0)
            return control;
        QTimer::singleShot(0, this, [this, job] {
            Q_EMIT searchIndexAllProgress(
                job, indexStatus(QStringLiteral("cancelled"), 0, 0));
        });
        return control;
    }

    quint64 requestIndexAllStatus() override { return statusOp = ++m_controlOp; }

private:
    static QVariantMap indexStatus(const QString &state, int position, int total)
    {
        QVariantMap status;
        status.insert(QStringLiteral("state"), state);
        status.insert(QStringLiteral("position"), position);
        status.insert(QStringLiteral("total"), total);
        return status;
    }

    quint64 m_startOp = 7000000;
    quint64 m_controlOp = 8000000;
};
}

class MessageSearchControllerTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_configHome;

    static QString alice() { return QStringLiteral("@alice:mock.local"); }

    static void recordAccount(SettingsManager &settings, const QString &userId)
    {
        settings.saveSession(QStringLiteral("https://mock.local"), userId,
                             QStringLiteral("DEVICE"),
                             QStringLiteral("token-fixture"));
    }

    static QVariantMap progress(const QString &state, int position, int total)
    {
        return {
            { QStringLiteral("state"), state },
            { QStringLiteral("position"), position },
            { QStringLiteral("total"), total },
        };
    }

    static bool login(MockMatrixClient &client)
    {
        QSignalSpy spy(&client, &MatrixClient::loginSucceeded);
        client.login(QStringLiteral("https://mock.local"),
                     QStringLiteral("alice"), QStringLiteral("x"));
        if (!spy.wait(kSignalTimeoutMs))
            return false;
        client.startSync();
        return true;
    }

    static bool signInWithoutSync(MockMatrixClient &client)
    {
        QSignalSpy spy(&client, &MatrixClient::loginSucceeded);
        client.login(QStringLiteral("https://mock.local"),
                     QStringLiteral("alice"), QStringLiteral("x"));
        return spy.wait(kSignalTimeoutMs);
    }

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("message-search-test"));
    }

    void init()
    {
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    void aSavedViewRestoresItsScopeAndFiltersAfterRestart()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("saved-searches.json"));
        RecordingLocalSearchClient first;
        QVERIFY(login(first));
        {
            MessageSearchController saved;
            saved.setDebounceMs(0);
            saved.setClient(&first);
            saved.openSavedSearches(path);
            saved.setSource(QStringLiteral("local"));
            saved.setRoomId(QStringLiteral("!general:mock.local"));
            saved.setQuery(QStringLiteral("needle"));
            saved.setFilters({
                { QStringLiteral("contentTypes"),
                  QStringList{ QStringLiteral("image") } },
                { QStringLiteral("afterMs"), qint64(123) },
                { QStringLiteral("pinnedMode"), QStringLiteral("pinned") },
            });
            QVERIFY(saved.saveSearchView(QStringLiteral("Weekly review")));
        }
        RecordingLocalSearchClient second;
        QVERIFY(login(second));
        MessageSearchController reopened;
        reopened.setDebounceMs(0);
        reopened.setClient(&second);
        reopened.openSavedSearches(path);
        QCOMPARE(reopened.savedViews().size(), 1);
        QVERIFY(reopened.applySearchView(QStringLiteral("Weekly review")));
        QCOMPARE(reopened.query(), QStringLiteral("needle"));
        QCOMPARE(reopened.roomId(), QStringLiteral("!general:mock.local"));
        QCOMPARE(reopened.source(), QStringLiteral("local"));
        QCOMPARE(reopened.filters().value(QStringLiteral("contentTypes"))
                     .toStringList(),
                 QStringList{ QStringLiteral("image") });
        QCOMPARE(reopened.filters().value(QStringLiteral("afterMs"))
                     .toLongLong(),
                 qint64(123));
        QTRY_COMPARE(second.lastRoom, QStringLiteral("!general:mock.local"));
        QCOMPARE(second.lastQuery, QStringLiteral("needle"));
    }

    void aSavedViewKeepsItsExactRoomScopeWhenThatRoomIsGone()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("saved-searches.json"));
        RecordingLocalSearchClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        model.openSavedSearches(path);
        model.setSource(QStringLiteral("local"));
        model.setRoomId(QStringLiteral("!left:mock.local"));
        model.setQuery(QStringLiteral("decision"));
        QVERIFY(model.saveSearchView(QStringLiteral("Left room")));
        QVERIFY(model.applySearchView(QStringLiteral("Left room")));
        QCOMPARE(model.roomId(), QStringLiteral("!left:mock.local"));
        QTRY_COMPARE(client.lastRoom, QStringLiteral("!left:mock.local"));
        QVERIFY2(client.lastRoom != QString(),
                 "an unavailable room scope was silently widened to all rooms");
    }

    void aSavedViewForALeftRoomReturnsNoIndexedHits()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("saved-searches.json"));
        const QString room = QStringLiteral("!t10:mock.local");
        MockMatrixClient client;
        QVERIFY(login(client));
        client.addRoomForTest(room);
        client.setRoomNameForTest(room, QStringLiteral("T10 Leaving"));
        client.appendEventForTest(room, linkedMessage(
            QStringLiteral("$leavehit"),
            QStringLiteral("leaveterm from bob"), 1700000001000));

        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        model.openSavedSearches(path);
        model.setSource(QStringLiteral("local"));
        model.setRoomId(room);
        model.setQuery(QStringLiteral("leaveterm"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.rowAt(0).value(QStringLiteral("roomName")).toString(),
                 QStringLiteral("T10 Leaving"));
        QVERIFY(model.saveSearchView(QStringLiteral("T10 leave saved")));

        // The timeline the mock searches stands in for the index, which keeps
        // a left room's rows; leaving only drops the room from the room list.
        client.removeRoomForTest(room);
        QCOMPARE(model.rowCount(), 0);

        QVERIFY(model.applySearchView(QStringLiteral("T10 leave saved")));
        QCOMPARE(model.roomId(), room);
        QTRY_COMPARE(model.state(), QStringLiteral("no_results"));
        QCOMPARE(model.rowCount(), 0);

        model.setRoomId(QString());
        model.search();
        QTRY_COMPARE(model.state(), QStringLiteral("no_results"));
        QCOMPARE(model.rowCount(), 0);
    }

    void aSavedViewFromAnotherAccountIsRefused()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("saved-searches.json"));
        RecordingLocalSearchClient alice;
        QVERIFY(login(alice));
        {
            MessageSearchController model;
            model.setClient(&alice);
            model.openSavedSearches(path);
            model.setSource(QStringLiteral("local"));
            model.setQuery(QStringLiteral("private plan"));
            QVERIFY(model.saveSearchView(QStringLiteral("Private")));
        }
        RecordingLocalSearchClient bob;
        QSignalSpy loggedIn(&bob, &MatrixClient::loginSucceeded);
        bob.login(QStringLiteral("https://mock.local"),
                  QStringLiteral("bob"), QStringLiteral("x"));
        QVERIFY(loggedIn.wait(kSignalTimeoutMs));
        bob.startSync();
        MessageSearchController other;
        other.setClient(&bob);
        other.openSavedSearches(path);
        QVERIFY(!other.savedViewsLoaded());
        QVERIFY(other.savedViewsError().contains(QStringLiteral("another account")));
        QVERIFY(!other.applySearchView(QStringLiteral("Private")));
        QCOMPARE(other.query(), QString());
        QCOMPARE(bob.calls, 0);
    }

    void backlinksKeepOnlyExactIndexedPermalinksToVisibleRooms()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        const QString room = QStringLiteral("!general:mock.local");
        const QString target = QStringLiteral("$target:mock.local");
        client.appendEventForTest(room, linkedMessage(
            QStringLiteral("$plain"),
            QStringLiteral("see https://matrix.to/#/!general:mock.local/$target:mock.local"),
            1700000001000));
        client.appendEventForTest(room, linkedMessage(
            QStringLiteral("$encoded"),
            QStringLiteral("see https://matrix.to/#/%21general%3Amock.local/%24target%3Amock.local?via=mock.local"),
            1700000002000));
        client.appendEventForTest(room, linkedMessage(
            QStringLiteral("$otherEvent"),
            QStringLiteral("see https://matrix.to/#/!general:mock.local/$other:mock.local"),
            1700000003000));
        client.appendEventForTest(room, linkedMessage(
            QStringLiteral("$bareId"),
            QStringLiteral("the id $target:mock.local without a link"),
            1700000004000));
        client.appendEventForTest(QStringLiteral("!secret:mock.local"),
                                  linkedMessage(
            QStringLiteral("$secret"),
            QStringLiteral("https://matrix.to/#/!general:mock.local/$target:mock.local"),
            1700000005000));

        MessageSearchController model;
        model.setClient(&client);
        model.findBacklinks(room, target);
        QTRY_COMPARE(model.backlinkState(), QStringLiteral("results"));
        QCOMPARE(model.backlinks().size(), 2);
        QSet<QString> events;
        for (const QVariant &value : model.backlinks())
            events.insert(value.toMap().value(QStringLiteral("eventId")).toString());
        QVERIFY(events.contains(QStringLiteral("$plain")));
        QVERIFY(events.contains(QStringLiteral("$encoded")));
        QVERIFY(!events.contains(QStringLiteral("$secret")));
        QVERIFY(!events.contains(QStringLiteral("$bareId")));
        QCOMPARE(model.backlinkRoomId(), room);
        QCOMPARE(model.backlinkEventId(), target);
    }

    void backlinksFindRawAndEncodedPermalinksForHashedIds()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        const QString room = QStringLiteral("!general:mock.local");
        const QString target = QStringLiteral("$_J2BBDdfMoHcekYn_bkaTUY32QfBwG4taTCFtLEfRD8");
        client.appendEventForTest(room, linkedMessage(
            QStringLiteral("$raw"),
            QStringLiteral("t10 referrer raw link https://matrix.to/#!general:mock.local/$_J2BBDdfMoHcekYn_bkaTUY32QfBwG4taTCFtLEfRD8"),
            1700000001000));
        client.appendEventForTest(room, linkedMessage(
            QStringLiteral("$encoded"),
            QStringLiteral("t10 referrer percent link https://matrix.to/#/%21general%3Amock.local/%24_J2BBDdfMoHcekYn_bkaTUY32QfBwG4taTCFtLEfRD8"),
            1700000002000));
        client.appendEventForTest(room, linkedMessage(
            QStringLiteral("$formattedOnly"),
            QStringLiteral("t10 referrer formatted only link"),
            1700000003000));
        client.appendEventForTest(room, linkedMessage(
            QStringLiteral("$bareId"),
            QStringLiteral("the id $_J2BBDdfMoHcekYn_bkaTUY32QfBwG4taTCFtLEfRD8 without a link"),
            1700000004000));

        MessageSearchController model;
        model.setClient(&client);
        model.findBacklinks(room, target);
        QTRY_COMPARE(model.backlinkState(), QStringLiteral("results"));
        QCOMPARE(model.backlinks().size(), 2);
        QSet<QString> events;
        for (const QVariant &value : model.backlinks())
            events.insert(value.toMap().value(QStringLiteral("eventId")).toString());
        QVERIFY(events.contains(QStringLiteral("$raw")));
        QVERIFY(events.contains(QStringLiteral("$encoded")));
        QVERIFY(!events.contains(QStringLiteral("$formattedOnly")));
        QVERIFY(!events.contains(QStringLiteral("$bareId")));
    }

    void backlinksFindPermalinksWhoseEventIdContainsASlash()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        const QString room = QStringLiteral("!general:mock.local");
        const QString target = QStringLiteral("$ab/cd+ef:mock.local");
        client.appendEventForTest(room, linkedMessage(
            QStringLiteral("$slashRaw"),
            QStringLiteral("see https://matrix.to/#!general:mock.local/$ab/cd+ef:mock.local"),
            1700000001000));
        client.appendEventForTest(room, linkedMessage(
            QStringLiteral("$slashEncoded"),
            QStringLiteral("see https://matrix.to/#/%21general%3Amock.local/%24ab%2Fcd%2Bef%3Amock.local"),
            1700000002000));

        MessageSearchController model;
        model.setClient(&client);
        model.findBacklinks(room, target);
        QTRY_COMPARE(model.backlinkState(), QStringLiteral("results"));
        QCOMPARE(model.backlinks().size(), 2);
        QSet<QString> events;
        for (const QVariant &value : model.backlinks())
            events.insert(value.toMap().value(QStringLiteral("eventId")).toString());
        QVERIFY(events.contains(QStringLiteral("$slashRaw")));
        QVERIFY(events.contains(QStringLiteral("$slashEncoded")));
    }

    void backlinksSkipALongSlashHeavyPermalinkBeforeAValidOne()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        const QString room = QStringLiteral("!general:mock.local");
        const QString target = QStringLiteral("$_J2BBDdfMoHcekYn_bkaTUY32QfBwG4taTCFtLEfRD8");
        const QString junk = QStringLiteral("a/").repeated(400);
        client.appendEventForTest(room, linkedMessage(
            QStringLiteral("$afterJunk"),
            QStringLiteral("see https://matrix.to/#!") + junk
                + QStringLiteral("b then https://matrix.to/#!general:mock.local/$_J2BBDdfMoHcekYn_bkaTUY32QfBwG4taTCFtLEfRD8"),
            1700000001000));

        MessageSearchController model;
        model.setClient(&client);
        model.findBacklinks(room, target);
        QTRY_COMPARE(model.backlinkState(), QStringLiteral("results"));
        QCOMPARE(model.backlinks().size(), 1);
        QCOMPARE(model.backlinks().first().toMap()
                     .value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$afterJunk"));
    }

    void aBacklinkDisappearsWhenItsMessageOrTheTargetIsRedacted()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        const QString room = QStringLiteral("!general:mock.local");
        const QString target = QStringLiteral("$target:mock.local");
        client.appendEventForTest(room, linkedMessage(
            QStringLiteral("$one"),
            QStringLiteral("https://matrix.to/#/!general:mock.local/$target:mock.local"),
            1700000001000));
        client.appendEventForTest(room, linkedMessage(
            QStringLiteral("$two"),
            QStringLiteral("https://matrix.to/#/!general:mock.local/$target:mock.local"),
            1700000002000));
        MessageSearchController model;
        model.setClient(&client);
        model.findBacklinks(room, target);
        QTRY_COMPARE(model.backlinkState(), QStringLiteral("results"));
        QCOMPARE(model.backlinks().size(), 2);

        Q_EMIT client.eventRedacted(room, QStringLiteral("$one"));
        QCOMPARE(model.backlinks().size(), 1);
        QCOMPARE(model.backlinks().first().toMap()
                     .value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$two"));

        Q_EMIT client.eventRedacted(room, target);
        QCOMPARE(model.backlinks().size(), 0);
        QCOMPARE(model.backlinkState(), QStringLiteral("idle"));
    }

    void debouncedQueryPopulatesWithRoomNames()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        // Server search explicitly: the mock also has a local index, which
        // the controller would otherwise prefer.
        model.setSource(QStringLiteral("server"));
        QVERIFY(model.supported());

        // "!general:mock.local" is a seeded mock room with a display name;
        // an unknown room id must fall back to the id itself.
        client.mockSearchResults = {
            resultRow(QStringLiteral("!general:mock.local"),
                      QStringLiteral("$e1"), QStringLiteral("hello world")),
            resultRow(QStringLiteral("!unknown:mock.local"),
                      QStringLiteral("$e2"), QStringLiteral("hello again")),
        };
        model.setQuery(QStringLiteral("hello"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 2);
        const QString knownName =
            model.rowAt(0).value(QStringLiteral("roomName")).toString();
        QVERIFY(!knownName.isEmpty());
        QVERIFY(knownName != QStringLiteral("!general:mock.local"));
        QCOMPARE(model.rowAt(1).value(QStringLiteral("roomName")).toString(),
                 QStringLiteral("!unknown:mock.local"));
    }

    void emptyQueryClearsToIdle()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        // Server search explicitly: the mock also has a local index, which
        // the controller would otherwise prefer.
        model.setSource(QStringLiteral("server"));
        client.mockSearchResults = { resultRow(
            QStringLiteral("!general:mock.local"), QStringLiteral("$e1"),
            QStringLiteral("x")) };
        model.setQuery(QStringLiteral("x"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        model.setQuery(QString());
        QCOMPARE(model.state(), QStringLiteral("idle"));
        QCOMPARE(model.rowCount(), 0);
    }

    void scopeChangeDropsTheOldScopesAnswers()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        // Server search explicitly: the mock also has a local index, which
        // the controller would otherwise prefer.
        model.setSource(QStringLiteral("server"));
        client.mockSearchResults = { resultRow(
            QStringLiteral("!general:mock.local"), QStringLiteral("$e1"),
            QStringLiteral("x")) };
        model.setQuery(QStringLiteral("x"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        model.setRoomId(QStringLiteral("!general:mock.local"));
        QCOMPARE(model.state(), QStringLiteral("idle"));
        QCOMPARE(model.rowCount(), 0);
    }

    void pagesWithNextBatchAndTerminates()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        // Server search explicitly: the mock also has a local index, which
        // the controller would otherwise prefer.
        model.setSource(QStringLiteral("server"));
        client.mockSearchResults = { resultRow(
            QStringLiteral("!general:mock.local"), QStringLiteral("$e1"),
            QStringLiteral("hit one")) };
        client.mockSearchNextBatch = QStringLiteral("batch2");
        model.setQuery(QStringLiteral("hit"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QVERIFY(model.canLoadMore());
        model.loadMore();
        QTRY_COMPARE(model.rowCount(), 2);
        QVERIFY(!model.canLoadMore());
    }

    void staleAnswersNeverRepaintANewerQuery()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        // Server search explicitly: the mock also has a local index, which
        // the controller would otherwise prefer.
        model.setSource(QStringLiteral("server"));
        client.mockSearchResults = { resultRow(
            QStringLiteral("!general:mock.local"), QStringLiteral("$old"),
            QStringLiteral("old answer")) };
        model.setQuery(QStringLiteral("first"));
        client.mockSearchResults = { resultRow(
            QStringLiteral("!general:mock.local"), QStringLiteral("$new"),
            QStringLiteral("new answer")) };
        model.setQuery(QStringLiteral("second"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.rowAt(0).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$new"));
    }

    void appliesCombinedFiltersAndForwardsServerSenders()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        // Server search explicitly: the mock also has a local index, which
        // the controller would otherwise prefer.
        model.setSource(QStringLiteral("server"));
        model.setRoomId(QStringLiteral("!general:mock.local"));

        QVariantMap matching = resultRow(
            QStringLiteral("!general:mock.local"), QStringLiteral("$match"),
            QStringLiteral("image for Alice"));
        matching.insert(QStringLiteral("msgtype"), QStringLiteral("m.image"));
        matching.insert(QStringLiteral("mentionUserIds"),
                        QVariantList{ QStringLiteral("@alice:mock.local") });
        matching.insert(QStringLiteral("timestampMs"), qint64(1700000000000));

        QVariantMap wrongKind = matching;
        wrongKind.insert(QStringLiteral("eventId"), QStringLiteral("$text"));
        wrongKind.insert(QStringLiteral("msgtype"), QStringLiteral("m.text"));
        QVariantMap wrongMention = matching;
        wrongMention.insert(QStringLiteral("eventId"), QStringLiteral("$mention"));
        wrongMention.insert(QStringLiteral("mentionUserIds"),
                            QVariantList{ QStringLiteral("@carol:mock.local") });
        client.mockSearchResults = { matching, wrongKind, wrongMention };

        const QVariantMap filters{
            { QStringLiteral("fromUserIds"),
              QVariantList{ QStringLiteral("@bob:mock.local") } },
            { QStringLiteral("mentionUserIds"),
              QVariantList{ QStringLiteral("@alice:mock.local") } },
            { QStringLiteral("contentTypes"),
              QVariantList{ QStringLiteral("image") } },
            { QStringLiteral("afterMs"), qint64(1699999999000) },
            { QStringLiteral("beforeMs"), qint64(1700000001000) },
            { QStringLiteral("pinnedMode"), QStringLiteral("pinned") },
            { QStringLiteral("pinnedEventIds"),
              QVariantList{ QStringLiteral("$match") } },
        };
        model.setFilters(filters);
        model.setQuery(QStringLiteral("image"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.rowAt(0).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$match"));
        QCOMPARE(client.lastSearchFilters, filters);
    }

    void loggedOutClears()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        // Server search explicitly: the mock also has a local index, which
        // the controller would otherwise prefer.
        model.setSource(QStringLiteral("server"));
        client.mockSearchResults = { resultRow(
            QStringLiteral("!general:mock.local"), QStringLiteral("$e1"),
            QStringLiteral("x")) };
        model.setQuery(QStringLiteral("x"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        client.logout();
        QTRY_COMPARE(model.state(), QStringLiteral("idle"));
        QCOMPARE(model.rowCount(), 0);
    }
    void indexingUnderALiveResultListRefreshesIt()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        QCOMPARE(model.source(), QStringLiteral("local"));
        model.setRoomId(QStringLiteral("!general:mock.local"));
        model.setQuery(QStringLiteral("Welcome"));
        QTRY_VERIFY(model.rowCount() > 0);

        int before = 0;
        QSignalSpy searches(&client, &MatrixClient::localSearchFinished);
        Q_EMIT client.searchIndexSwept(1, 1, 5, 999, 1);
        QTRY_VERIFY_WITH_TIMEOUT(searches.count() > before, kSignalTimeoutMs);

        before = searches.count();
        Q_EMIT client.searchIndexSwept(2, 1, 0, 999, 1);
        QTest::qWait(120);
        QCOMPARE(searches.count(), before);

        // An explicit "Index this room" refreshes even when it writes nothing
        // (the mock's deepen answers written == 0).
        before = searches.count();
        model.indexRoomHistory(QStringLiteral("!general:mock.local"));
        QTRY_VERIFY_WITH_TIMEOUT(searches.count() > before, kSignalTimeoutMs);
    }

    void dateBoundsAloneDecideWhichRowsSurvive()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        model.setSource(QStringLiteral("server"));

        const qint64 lower = 1700000000000LL;
        const qint64 upper = 1700000010000LL;
        auto atTime = [](const QString &id, qint64 ts) {
            QVariantMap row = resultRow(QStringLiteral("!general:mock.local"),
                                        id, QStringLiteral("x"));
            row.insert(QStringLiteral("timestampMs"), ts);
            return row;
        };
        client.mockSearchResults = {
            atTime(QStringLiteral("$tooEarly"), lower - 1),
            atTime(QStringLiteral("$atLowerBound"), lower),
            atTime(QStringLiteral("$inside"), lower + 5000),
            atTime(QStringLiteral("$atUpperBound"), upper),
            atTime(QStringLiteral("$tooLate"), upper + 1),
        };
        model.setFilters(QVariantMap{
            { QStringLiteral("afterMs"), lower },
            { QStringLiteral("beforeMs"), upper },
        });
        model.setQuery(QStringLiteral("x"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));

        QStringList kept;
        for (int i = 0; i < model.rowCount(); ++i)
            kept << model.rowAt(i).value(QStringLiteral("eventId")).toString();
        std::sort(kept.begin(), kept.end());
        QCOMPARE(kept, (QStringList{ QStringLiteral("$atLowerBound"),
                                     QStringLiteral("$inside") }));
    }

    void theLinkFilterWorksOnLocalRowsByTheirBody()
    {
        FixedLocalSearchClient client;
        QVERIFY(login(client));
        client.rows = {
            resultRow(QStringLiteral("!general:mock.local"), QStringLiteral("$a"),
                      QStringLiteral("see https://example.org/x for details")),
            resultRow(QStringLiteral("!general:mock.local"), QStringLiteral("$b"),
                      QStringLiteral("no address in here")),
        };
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        QCOMPARE(model.source(), QStringLiteral("local"));
        model.setFilters(QVariantMap{
            { QStringLiteral("contentTypes"),
              QVariantList{ QStringLiteral("link") } },
        });
        model.setQuery(QStringLiteral("x"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.rowAt(0).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$a"));
    }

    void filtersTheLocalIndexCannotEvaluateAreDeclaredAndIgnored()
    {
        FixedLocalSearchClient client;
        QVERIFY(login(client));
        client.rows = {
            resultRow(QStringLiteral("!general:mock.local"), QStringLiteral("$a"),
                      QStringLiteral("hello")),
        };
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        QVERIFY(model.unsupportedFilters().contains(QStringLiteral("sticker")));
        QVERIFY(model.unsupportedFilters().contains(QStringLiteral("mentions")));
        model.setFilters(QVariantMap{
            { QStringLiteral("contentTypes"),
              QVariantList{ QStringLiteral("sticker") } },
            { QStringLiteral("mentionUserIds"),
              QVariantList{ QStringLiteral("@alice:mock.local") } },
        });
        QCOMPARE(model.ignoredFilters(),
                 (QStringList{ QStringLiteral("sticker"),
                               QStringLiteral("mentions") }));
        model.setQuery(QStringLiteral("hello"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 1);

        model.setSource(QStringLiteral("server"));
        QVERIFY(model.unsupportedFilters().isEmpty());
        QVERIFY(model.ignoredFilters().isEmpty());
    }

    void aFilteredServerSearchThatRanOutOfBudgetSaysSo()
    {
        EndlessServerClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        model.setSource(QStringLiteral("server"));
        model.setFilters(QVariantMap{
            { QStringLiteral("contentTypes"),
              QVariantList{ QStringLiteral("image") } },
        });
        model.setQuery(QStringLiteral("plain"));
        QTRY_COMPARE(model.state(), QStringLiteral("no_results"));
        QCOMPARE(client.pagesServed, 4);
        QVERIFY(model.scanLimited());
        QVERIFY(model.canLoadMore());

        model.loadMore();
        QTRY_COMPARE(client.pagesServed, 8);
        QVERIFY(model.scanLimited());

        model.setFilters(QVariantMap());
        model.setQuery(QStringLiteral("plain2"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QVERIFY(!model.scanLimited());
    }

    void aLocalPageIsFullOnlyRelativeToWhatItAskedFor()
    {
        PagedLocalSearchClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        QCOMPARE(model.source(), QStringLiteral("local"));

        client.available = 50;
        model.setQuery(QStringLiteral("needle"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 50);
        QCOMPARE(client.limits, (QList<int>{ 50 }));
        QVERIFY(model.canLoadMore());

        model.loadMore();
        QCOMPARE(model.state(), QStringLiteral("loading_more"));
        QCOMPARE(client.limits, (QList<int>{ 50, 100 }));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 50);
        QVERIFY2(!model.canLoadMore(),
                 "a 50-row answer to a 100-row request is an exhausted "
                 "index, and offering More again is the paging spin");

        client.available = 500;
        model.setQuery(QStringLiteral("needle2"));
        QTRY_VERIFY(client.limits.size() == 3);
        QTRY_VERIFY(model.canLoadMore());
        QCOMPARE(model.rowCount(), 50);
        model.loadMore();
        QCOMPARE(client.limits.last(), 100);
        QTRY_COMPARE(model.rowCount(), 100);
        QVERIFY(model.canLoadMore());
    }

    // A grown local page re-asks with a bigger limit, so its first rows are
    // the rows already shown: appending must insert the tail, not reset the
    // model and rebuild every delegate.
    void aLocalLoadMoreAppendsRowsWithoutResettingTheModel()
    {
        PagedLocalSearchClient client;
        QVERIFY(login(client));
        client.available = 500;
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        model.setQuery(QStringLiteral("needle"));
        QTRY_COMPARE(model.rowCount(), 50);

        QSignalSpy resets(&model, &QAbstractItemModel::modelAboutToBeReset);
        QSignalSpy inserts(&model, &QAbstractItemModel::rowsAboutToBeInserted);
        QElapsedTimer timer;
        timer.start();
        model.loadMore();
        QTRY_COMPARE(model.rowCount(), 100);
        qInfo() << "PERF local loadMore append 50->100 rows took"
                << timer.elapsed() << "ms";
        QCOMPARE(resets.count(), 0);
        QCOMPARE(inserts.count(), 1);
        QCOMPARE(model.rowAt(99).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$e99"));

        timer.restart();
        model.loadMore();
        QTRY_COMPARE(model.rowCount(), 150);
        qInfo() << "PERF local loadMore append 100->150 rows took"
                << timer.elapsed() << "ms";
        QCOMPARE(resets.count(), 0);
        QCOMPARE(inserts.count(), 2);
        QCOMPARE(model.rowAt(149).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$e149"));
    }

    // When the grown page's prefix moved (a newer hit indexed in front), the
    // append shortcut must not splice onto the wrong rows: reset instead.
    void aGrownLocalPageWithADifferentPrefixStillResets()
    {
        ManualSearchClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        model.setQuery(QStringLiteral("needle"));
        QVariantList firstPage;
        for (int i = 0; i < 50; ++i) {
            firstPage.append(resultRow(
                QStringLiteral("!general:mock.local"),
                QStringLiteral("$e%1").arg(i),
                QStringLiteral("needle %1").arg(i)));
        }
        client.answerLocal(firstPage);
        QTRY_COMPARE(model.rowCount(), 50);
        QVERIFY(model.canLoadMore());

        QSignalSpy resets(&model, &QAbstractItemModel::modelAboutToBeReset);
        model.loadMore();
        QVariantList grown;
        grown.append(resultRow(QStringLiteral("!general:mock.local"),
                               QStringLiteral("$new"),
                               QStringLiteral("needle new")));
        grown.append(firstPage);
        client.answerLocal(grown);
        QTRY_COMPARE(model.rowCount(), 51);
        QCOMPARE(resets.count(), 1);
        QCOMPARE(model.rowAt(0).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$new"));
        QCOMPARE(model.rowAt(50).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$e49"));
    }

    // The next limit grows from the raw page, not from the filtered rows: a
    // filter that drops a whole page must not freeze the limit at 0 + 50.
    // Every mock row has timestampMs 1700000000000, so an afterMs one
    // millisecond later drops all of them.
    void aFullyFilteredPageStillGrowsTheNextRequestsLimit()
    {
        PagedLocalSearchClient client;
        QVERIFY(login(client));
        client.available = 60;
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        QCOMPARE(model.source(), QStringLiteral("local"));
        model.setFilters(QVariantMap{
            { QStringLiteral("afterMs"), qint64(1700000000001) },
        });
        model.setQuery(QStringLiteral("needle"));
        QTRY_COMPARE(model.state(), QStringLiteral("no_results"));
        QCOMPARE(model.rowCount(), 0);
        QVERIFY(model.canLoadMore());

        model.loadMore();
        QTRY_VERIFY(!model.canLoadMore());
        QCOMPARE(client.limits, (QList<int>{ 50, 100 }));
    }

    void aLocalResultCarriesItsSenderThroughToTheModel()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        QVERIFY(model.localAvailable());
        QCOMPARE(model.source(), QStringLiteral("local"));
        model.setRoomId(QStringLiteral("!general:mock.local"));
        // A needle from the mock's OWN seeded timeline — the local index
        // scans what the backend holds, not mockSearchResults.
        model.setQuery(QStringLiteral("Welcome"));
        QTRY_VERIFY(model.rowCount() > 0);
        const QModelIndex idx = model.index(0);
        const QString shown =
            model.data(idx, MessageSearchController::SenderDisplayNameRole)
                .toString();
        const QString mxid =
            model.data(idx, MessageSearchController::SenderRole).toString();
        QVERIFY2(!mxid.isEmpty(), "a local row lost its sender id");
        QVERIFY2(!shown.isEmpty(),
                 "a local row lost its sender display name — the producers "
                 "and MessageSearchController disagree on the key");
    }
    void aRowShowsItsSendersCurrentRoomNameNotTheIndexedOne()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        model.setSource(QStringLiteral("server"));
        QVariantMap row = resultRow(QStringLiteral("!general:mock.local"),
                                    QStringLiteral("$e1"), QStringLiteral("hello"));
        row.insert(QStringLiteral("senderDisplayName"), QStringLiteral("Old Bob"));
        client.mockSearchResults = { row };
        model.setQuery(QStringLiteral("hello"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.data(model.index(0),
                            MessageSearchController::SenderDisplayNameRole)
                     .toString(),
                 QStringLiteral("Bob"));
        QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
        Q_EMIT client.membersChanged(QStringLiteral("!general:mock.local"));
        QCOMPARE(changed.count(), 1);
    }

    void aRowWithNoAvatarGetsTheSendersGlobalProfile()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        client.mockDisplayNames.insert(QStringLiteral("@bob:mock.local"),
                                       QStringLiteral("Bob"));
        client.mockAvatarUrls.insert(QStringLiteral("@bob:mock.local"),
                                     QStringLiteral("mxc://mock.local/bob"));
        UserProfileResolver profiles;
        profiles.setClient(&client);
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        model.setProfileResolver(&profiles);
        model.setSource(QStringLiteral("server"));
        client.mockSearchResults = {
            resultRow(QStringLiteral("!general:mock.local"),
                      QStringLiteral("$e1"), QStringLiteral("hello"))
        };
        model.setQuery(QStringLiteral("hello"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        const QModelIndex idx = model.index(0);
        QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
        QVERIFY(model.data(idx, MessageSearchController::SenderAvatarUrlRole)
                    .toString().isEmpty());
        QTRY_VERIFY(changed.count() > 0);
        QCOMPARE(model.data(idx, MessageSearchController::SenderAvatarUrlRole)
                     .toString(),
                 QStringLiteral("mxc://mock.local/bob"));
    }

    void indexAllStateFollowsTheBackendsProgress()
    {
        IndexJobClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setClient(&client);

        model.indexAllRooms();
        QCOMPARE(client.indexAllStarts, QList<bool>{ false });
        QTRY_COMPARE(model.indexAllState(), QStringLiteral("running"));
        QVERIFY(model.indexAllActive());
        QCOMPARE(model.indexAllEtaMs(), qint64(-1));
        const quint64 jobOp = client.jobOp;
        QVERIFY(jobOp != 0);

        QVariantMap status = progress(QStringLiteral("running"), 2, 4);
        status.insert(QStringLiteral("currentRoomId"),
                      QStringLiteral("!general:mock.local"));
        status.insert(QStringLiteral("written"), 120);
        status.insert(QStringLiteral("undecryptable"), 7);
        status.insert(QStringLiteral("elapsedMs"), 60000);
        Q_EMIT client.searchIndexAllProgress(jobOp, status);
        QCOMPARE(model.indexAllPosition(), 2);
        QCOMPARE(model.indexAllTotal(), 4);
        QCOMPARE(model.indexAllWritten(), qint64(120));
        QCOMPARE(model.indexAllUndecryptable(), qint64(7));
        QVERIFY2(!model.indexAllRoomName().isEmpty()
                     && model.indexAllRoomName()
                            != QStringLiteral("!general:mock.local"),
                 "the room in progress was not shown by its name");
        QCOMPARE(model.indexAllEtaMs(), qint64(60000));

        for (const char *state : { "held", "backoff" }) {
            Q_EMIT client.searchIndexAllProgress(
                jobOp, progress(QString::fromLatin1(state), 2, 4));
            QVERIFY2(model.indexAllActive(), state);
            QVERIFY(!model.indexAllResumable());
        }

        model.pauseIndexAll();
        QCOMPARE(client.indexAllPauses, 1);
        QTRY_COMPARE(model.indexAllState(), QStringLiteral("paused"));
        QVERIFY(!model.indexAllActive());
        QVERIFY(model.indexAllResumable());
        QCOMPARE(model.indexAllEtaMs(), qint64(-1));

        model.cancelIndexAll();
        QCOMPARE(client.indexAllCancels, 1);
        QTRY_COMPARE(model.indexAllState(), QStringLiteral("cancelled"));
        QVERIFY(!model.indexAllResumable());
        QVERIFY(!model.indexAllActive());
    }

    void lateProgressFromACancelledJobCannotRewriteItsSuccessor()
    {
        IndexJobClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setClient(&client);

        model.indexAllRooms();
        QTRY_COMPARE(model.indexAllState(), QStringLiteral("running"));
        const quint64 opA = client.jobOp;
        QVERIFY(opA != 0);
        Q_EMIT client.searchIndexAllProgress(
            opA, progress(QStringLiteral("running"), 3, 10));
        QCOMPARE(model.indexAllPosition(), 3);

        model.cancelIndexAll();
        QTRY_COMPARE(model.indexAllState(), QStringLiteral("cancelled"));
        QCOMPARE(client.indexAllCancels, 1);

        model.indexAllRooms();
        QTRY_COMPARE(model.indexAllState(), QStringLiteral("running"));
        const quint64 opB = client.jobOp;
        QVERIFY(opB != 0);
        QVERIFY2(opB != opA, "the superseding start reused the old job id");
        Q_EMIT client.searchIndexAllProgress(
            opB, progress(QStringLiteral("running"), 2, 8));
        QCOMPARE(model.indexAllPosition(), 2);
        QCOMPARE(model.indexAllTotal(), 8);

        QVariantMap late = progress(QStringLiteral("running"), 9, 10);
        late.insert(QStringLiteral("written"), 900);
        Q_EMIT client.searchIndexAllProgress(opA, late);
        QCOMPARE(model.indexAllState(), QStringLiteral("running"));
        QVERIFY(model.indexAllActive());
        QCOMPARE(model.indexAllPosition(), 2);
        QCOMPARE(model.indexAllTotal(), 8);
        QCOMPARE(model.indexAllWritten(), qint64(0));

        Q_EMIT client.searchIndexAllProgress(
            opA, progress(QStringLiteral("done"), 0, 0));
        QCOMPARE(model.indexAllState(), QStringLiteral("running"));
        QVERIFY(model.indexAllActive());
        QCOMPARE(model.indexAllPosition(), 2);
    }

    void repeatedStartsBeforeProgressKeepTheExistingJob()
    {
        IndexJobClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setClient(&client);
        model.indexAllRooms();
        const quint64 job = client.jobOp;
        model.indexAllRooms();
        QCOMPARE(client.jobOp, job);
        QTRY_COMPARE(model.indexAllState(), QStringLiteral("running"));
        Q_EMIT client.searchIndexAllProgress(
            job, progress(QStringLiteral("running"), 2, 8));
        QCOMPARE(model.indexAllPosition(), 2);
    }

    void anOlderStatusSnapshotCannotResurrectACompletedJob()
    {
        IndexJobClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setClient(&client);
        model.indexAllRooms();
        QTRY_COMPARE(model.indexAllState(), QStringLiteral("running"));
        model.refreshIndexAllStatus();
        const quint64 statusOp = client.statusOp;
        Q_EMIT client.searchIndexAllProgress(
            client.jobOp, progress(QStringLiteral("done"), 8, 8));
        QCOMPARE(model.indexAllState(), QStringLiteral("done"));
        Q_EMIT client.searchIndexAllProgress(
            statusOp, progress(QStringLiteral("running"), 2, 8));
        QCOMPARE(model.indexAllState(), QStringLiteral("done"));
        QCOMPARE(model.indexAllPosition(), 8);
        QVERIFY(!model.indexAllActive());
    }

    void aPendingSuccessorSurvivesOlderJobEvents_data()
    {
        QTest::addColumn<bool>("terminalFirst");
        QTest::newRow("terminal-before-successor") << true;
        QTest::newRow("terminal-after-successor") << false;
    }

    void aPendingSuccessorSurvivesOlderJobEvents()
    {
        QFETCH(bool, terminalFirst);
        IndexJobClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setClient(&client);
        model.indexAllRooms();
        QTRY_COMPARE(model.indexAllState(), QStringLiteral("running"));
        const quint64 opA = client.jobOp;

        client.confirmCancel = false;
        client.emitStartProgress = false;
        model.cancelIndexAll();
        model.indexAllRooms();
        const quint64 opB = client.jobOp;
        QVERIFY(opA != opB);
        Q_EMIT client.searchIndexAllProgress(
            opA, progress(QStringLiteral("running"), 4, 10));
        if (terminalFirst)
            Q_EMIT client.searchIndexAllProgress(
                opA, progress(QStringLiteral("cancelled"), 0, 0));
        Q_EMIT client.searchIndexAllProgress(
            opB, progress(QStringLiteral("running"), 2, 8));
        QCOMPARE(model.indexAllState(), QStringLiteral("running"));
        QCOMPARE(model.indexAllPosition(), 2);
        QCOMPARE(model.indexAllTotal(), 8);
        if (!terminalFirst)
            Q_EMIT client.searchIndexAllProgress(
                opA, progress(QStringLiteral("cancelled"), 0, 0));
        Q_EMIT client.searchIndexAllProgress(
            opA, progress(QStringLiteral("done"), 0, 0));
        QCOMPARE(model.indexAllState(), QStringLiteral("running"));
        QCOMPARE(model.indexAllPosition(), 2);
        Q_EMIT client.searchIndexAllProgress(
            opB, progress(QStringLiteral("running"), 3, 8));
        QCOMPARE(model.indexAllPosition(), 3);
    }

    void aTerminalObserverCanStartTheNextJob()
    {
        IndexJobClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setClient(&client);
        model.indexAllRooms();
        QTRY_COMPARE(model.indexAllState(), QStringLiteral("running"));
        const quint64 opA = client.jobOp;
        connect(&model, &MessageSearchController::indexAllChanged, &model, [&] {
            if (model.indexAllState() == QLatin1String("cancelled"))
                model.indexAllRooms();
        });
        model.cancelIndexAll();
        QTRY_VERIFY(client.jobOp != 0 && client.jobOp != opA);
        QTRY_COMPARE(model.indexAllState(), QStringLiteral("running"));
        Q_EMIT client.searchIndexAllProgress(
            client.jobOp, progress(QStringLiteral("running"), 2, 8));
        QCOMPARE(model.indexAllPosition(), 2);
    }

    void mockIndexJobIdentityEndsWithItsLifecycle_data()
    {
        QTest::addColumn<QString>("action");
        QTest::newRow("clear") << QStringLiteral("clear");
        QTest::newRow("logout") << QStringLiteral("logout");
        QTest::newRow("detach") << QStringLiteral("detach");
    }

    void mockIndexJobIdentityEndsWithItsLifecycle()
    {
        QFETCH(QString, action);
        MockMatrixClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setClient(&client);
        model.indexAllRooms();
        QTRY_COMPARE(model.indexAllState(), QStringLiteral("running"));
        const quint64 opA = client.indexAllJobOp;
        if (action == QLatin1String("clear")) {
            QVERIFY(model.clearIndex());
        } else {
            if (action == QLatin1String("logout"))
                client.logout();
            else
                QVERIFY(client.detachSession());
            QVERIFY(login(client));
        }
        model.indexAllRooms();
        const quint64 opB = client.indexAllJobOp;
        QVERIFY(opB != 0);
        QVERIFY(opB != opA);
        QSignalSpy answers(&client, &MatrixClient::searchIndexAllProgress);
        QTRY_VERIFY(!answers.isEmpty());
        Q_EMIT client.searchIndexAllProgress(
            opB, progress(QStringLiteral("running"), 2, 8));
        QCOMPARE(model.indexAllState(), QStringLiteral("running"));
        QCOMPARE(model.indexAllPosition(), 2);
        Q_EMIT client.searchIndexAllProgress(
            opA, progress(QStringLiteral("done"), 0, 0));
        QCOMPARE(model.indexAllState(), QStringLiteral("running"));
        QCOMPARE(model.indexAllPosition(), 2);
    }

    void pauseAcceptanceDoesNotClaimTheIndexStopped()
    {
        IndexJobClient client;
        client.confirmPause = false;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setClient(&client);

        model.indexAllRooms();
        QTRY_COMPARE(model.indexAllState(), QStringLiteral("running"));
        const quint64 jobOp = client.jobOp;
        QVERIFY(jobOp != 0);

        model.pauseIndexAll();
        QCOMPARE(client.indexAllPauses, 1);
        QTest::qWait(30);
        QCOMPARE(model.indexAllState(), QStringLiteral("running"));
        QVERIFY(model.indexAllActive());

        Q_EMIT client.searchIndexAllProgress(
            jobOp, progress(QStringLiteral("paused"), 1, 10));
        QCOMPARE(model.indexAllState(), QStringLiteral("paused"));
        QVERIFY(!model.indexAllActive());
        QVERIFY(model.indexAllResumable());
    }

    void aSettledIndexAllPassRefreshesALiveResultList()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        model.setRoomId(QStringLiteral("!general:mock.local"));
        model.setQuery(QStringLiteral("Welcome"));
        QTRY_VERIFY(model.rowCount() > 0);

        QSignalSpy progressSignals(&client, &MatrixClient::searchIndexAllProgress);
        QSignalSpy searches(&client, &MatrixClient::localSearchFinished);
        model.indexAllRooms();
        QTRY_VERIFY(progressSignals.count() > 0);
        const quint64 jobOp = progressSignals.first().at(0).toULongLong();
        Q_EMIT client.searchIndexAllProgress(
            jobOp, progress(QStringLiteral("running"), 1, 3));
        Q_EMIT client.searchIndexAllProgress(
            jobOp, progress(QStringLiteral("running"), 2, 3));
        QTest::qWait(120);
        QCOMPARE(searches.count(), 0);

        Q_EMIT client.searchIndexAllProgress(
            jobOp, progress(QStringLiteral("done"), 0, 0));
        QTRY_VERIFY_WITH_TIMEOUT(searches.count() > 0, kSignalTimeoutMs);
    }

    void aSettledIndexAllPassRequestsFreshIndexStats()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setClient(&client);

        QSignalSpy progressSignals(&client, &MatrixClient::searchIndexAllProgress);
        QSignalSpy stats(&client, &MatrixClient::searchIndexStatsReceived);
        model.indexAllRooms();
        QTRY_VERIFY(progressSignals.count() > 0);
        const quint64 jobOp = progressSignals.first().at(0).toULongLong();
        Q_EMIT client.searchIndexAllProgress(
            jobOp, progress(QStringLiteral("running"), 1, 3));
        QTest::qWait(60);
        QCOMPARE(stats.count(), 0);

        Q_EMIT client.searchIndexAllProgress(
            jobOp, progress(QStringLiteral("done"), 0, 0));
        QTRY_VERIFY_WITH_TIMEOUT(stats.count() > 0, kSignalTimeoutMs);
    }

    void indexRebuildStateFollowsPendingFailureSuccessAndReopen()
    {
        class StatsClient final : public MockMatrixClient {
        public:
            quint64 searchIndexStats() override { return ++op; }
            quint64 op = 10;
        } client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setClient(&client);
        QCOMPARE(model.indexRebuildState(), QStringLiteral("unknown"));

        QSignalSpy changed(&model,
                           &MessageSearchController::indexRebuildStateChanged);
        Q_EMIT client.searchIndexStatusReceived(
            0, false, 0, 0, QStringLiteral("ready"), QString());
        QCOMPARE(model.indexRebuildState(), QStringLiteral("unknown"));
        QCOMPARE(changed.count(), 0);

        model.refreshIndexStats();
        Q_EMIT client.searchIndexStatusReceived(
            11, false, 0, 0, QStringLiteral("pending_source"),
            QStringLiteral("index_pending"));
        QCOMPARE(model.indexRebuildState(), QStringLiteral("pending_source"));
        QCOMPARE(changed.count(), 1);

        model.refreshIndexStats();
        Q_EMIT client.searchIndexStatusReceived(
            11, false, 0, 0, QStringLiteral("rebuilding"), QString());
        QCOMPARE(model.indexRebuildState(), QStringLiteral("pending_source"));
        Q_EMIT client.searchIndexStatusReceived(
            12, false, 0, 0, QStringLiteral("rebuilding"), QString());
        QCOMPARE(model.indexRebuildState(), QStringLiteral("rebuilding"));
        QCOMPARE(changed.count(), 2);
        Q_EMIT client.searchIndexStatusReceived(
            12, false, 0, 0, QStringLiteral("failed"),
            QStringLiteral("index_unavailable"));
        QCOMPARE(model.indexRebuildState(), QStringLiteral("failed"));
        QCOMPARE(model.indexedMessages(), qint64(0));
        QCOMPARE(changed.count(), 3);
        Q_EMIT client.searchIndexStatusReceived(
            12, false, 0, 0, QStringLiteral("rebuilding"), QString());
        QCOMPARE(model.indexRebuildState(), QStringLiteral("failed"));

        model.refreshIndexStats();
        Q_EMIT client.searchIndexStatusReceived(
            13, true, 42, 3, QStringLiteral("ready"), QString());
        QCOMPARE(model.indexRebuildState(), QStringLiteral("ready"));
        QCOMPARE(model.indexedMessages(), qint64(42));
        QCOMPARE(model.indexedRooms(), qint64(3));

        model.refreshIndexStats();
        Q_EMIT client.loggedOut();
        QCOMPARE(model.indexRebuildState(), QStringLiteral("unknown"));
        QCOMPARE(model.indexedMessages(), qint64(0));
        QCOMPARE(model.indexedRooms(), qint64(0));
        Q_EMIT client.searchIndexStatusReceived(
            14, true, 42, 3, QStringLiteral("ready"), QString());
        QCOMPARE(model.indexRebuildState(), QStringLiteral("unknown"));
        QCOMPARE(model.indexedMessages(), qint64(0));
        model.setClient(nullptr);
        model.setClient(&client);
        model.refreshIndexStats();
        Q_EMIT client.searchIndexStatusReceived(
            15, false, 0, 0, QStringLiteral("failed"),
            QStringLiteral("index_unavailable"));
        QCOMPARE(model.indexRebuildState(), QStringLiteral("failed"));
    }

    void staleSweepStatusAndFailureCannotOverwriteNewerStats()
    {
        class StatusClient final : public MockMatrixClient {
        public:
            quint64 searchIndexStats() override { return ++op; }
            quint64 sweepSearchIndex() override { return ++op; }
            quint64 op = 20;
        } client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setClient(&client);
        model.sweepIndex();
        Q_EMIT client.searchIndexStatusReceived(
            21, false, 0, 0, QStringLiteral("rebuilding"), QString());
        QCOMPARE(model.indexRebuildState(), QStringLiteral("rebuilding"));
        QVERIFY(model.sweeping());
        model.sweepIndex();
        QCOMPARE(client.op, 21ull);
        model.refreshIndexStats();
        Q_EMIT client.searchIndexStatusReceived(
            22, true, 42, 3, QStringLiteral("ready"), QString());
        QCOMPARE(model.indexRebuildState(), QStringLiteral("ready"));
        Q_EMIT client.searchIndexStatusReceived(
            21, false, 0, 0, QStringLiteral("rebuilding"), QString());
        QCOMPARE(model.indexRebuildState(), QStringLiteral("ready"));
        Q_EMIT client.searchIndexStatusReceived(
            21, false, 0, 0, QStringLiteral("failed"), QStringLiteral("index_unavailable"));
        Q_EMIT client.searchIndexSwept(21, 0, 0, 0, 0);
        QVERIFY(!model.sweeping());
        QCOMPARE(model.indexRebuildState(), QStringLiteral("ready"));
        QCOMPARE(model.indexedMessages(), qint64(42));
        QCOMPARE(model.indexedRooms(), qint64(3));
    }

    void indexAllHoldsReachTheBackendAsOneBitSet()
    {
        MockMatrixClient client;
        MessageSearchController model;
        model.setClient(&client);
        model.setIndexAllHold(MatrixClient::IndexAllHoldCall, true);
        model.setIndexAllHold(MatrixClient::IndexAllHoldScroll, true);
        QCOMPARE(client.indexAllHold,
                 unsigned(MatrixClient::IndexAllHoldCall
                          | MatrixClient::IndexAllHoldScroll));
        model.setIndexAllHold(MatrixClient::IndexAllHoldCall, false);
        QCOMPARE(client.indexAllHold, unsigned(MatrixClient::IndexAllHoldScroll));

        MockMatrixClient next;
        model.setClient(&next);
        QCOMPARE(next.indexAllHold, unsigned(MatrixClient::IndexAllHoldScroll));
    }

    void aResumeOnSyncNeverStartsAFreshPass()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setClient(&client);
        QSignalSpy answers(&client, &MatrixClient::searchIndexAllProgress);

        model.resumeIndexAllIfPending();
        QCOMPARE(client.indexAllStarts, QList<bool>{ true });
        QVERIFY(answers.wait(kSignalTimeoutMs));
        QCOMPARE(model.indexAllState(), QStringLiteral("idle"));

        client.mockIndexAllPending = true;
        model.resumeIndexAllIfPending();
        QTRY_COMPARE(model.indexAllState(), QStringLiteral("running"));
    }

    void theBackgroundPassStartsOncePerLifecycleAfterSync()
    {
        SettingsManager settings;
        MockMatrixClient client;
        QVERIFY(signInWithoutSync(client));
        MessageSearchController model;
        model.setBackgroundIndexDelayMs(0);
        model.setSettings(&settings);
        model.setClient(&client);
        QVERIFY(settings.backgroundIndexing());

        QTest::qWait(30);
        QCOMPARE(client.indexAllBackgroundStarts, 0);

        client.startSync();
        QTRY_COMPARE(client.indexAllBackgroundStarts, 1);
        QTRY_VERIFY(model.indexAllFinishedMs() > 0);

        client.stopSync();
        client.startSync();
        QTest::qWait(30);
        QCOMPARE(client.indexAllBackgroundStarts, 1);
        QCOMPARE(client.indexAllStarts, (QList<bool>{ true, true }));

        recordAccount(settings, alice());
        model.offerIndexAllAfterSignIn(alice(), true);
        QVERIFY2(!model.indexAllOffered(),
                 "the sign-in offer was made while background indexing is on");

        client.logout();
        QCOMPARE(model.indexAllFinishedMs(), qint64(0));
        QVERIFY(signInWithoutSync(client));
        client.startSync();
        QTRY_COMPARE(client.indexAllBackgroundStarts, 2);
        model.setSettings(nullptr);
    }

    void theBackgroundPassFollowsTheSettingAndTheUsersChoices()
    {
        SettingsManager settings;
        settings.setBackgroundIndexing(false);
        MockMatrixClient client;
        QVERIFY(signInWithoutSync(client));
        MessageSearchController model;
        model.setBackgroundIndexDelayMs(0);
        model.setSettings(&settings);
        model.setClient(&client);

        client.startSync();
        QTest::qWait(30);
        QCOMPARE(client.indexAllBackgroundStarts, 0);
        QCOMPARE(client.indexAllStarts, QList<bool>{ true });

        settings.setBackgroundIndexing(true);
        recordAccount(settings, client.currentUserId());
        settings.setIndexAllOfferAnswer(client.currentUserId(),
                                        QStringLiteral("no"));
        client.stopSync();
        client.startSync();
        QTest::qWait(30);
        QVERIFY2(client.indexAllBackgroundStarts == 0,
                 "an account that declined indexing was indexed anyway");

        settings.setIndexAllOfferAnswer(client.currentUserId(), QString());
        QVERIFY(model.clearIndex());
        client.stopSync();
        client.startSync();
        QTest::qWait(30);
        QVERIFY2(client.indexAllBackgroundStarts == 0,
                 "a cleared index was refilled in the same session");

        model.indexAllRooms();
        QTRY_VERIFY(model.indexAllActive());
        settings.setBackgroundIndexing(false);
        QCOMPARE(client.indexAllPauses, 1);
        model.setSettings(nullptr);
    }

    void noBackgroundPassWhileOneIsActive()
    {
        SettingsManager settings;
        MockMatrixClient client;
        QVERIFY(signInWithoutSync(client));
        MessageSearchController model;
        model.setBackgroundIndexDelayMs(40);
        model.setSettings(&settings);
        model.setClient(&client);

        client.startSync();
        model.indexAllRooms();
        QTRY_VERIFY(model.indexAllActive());
        QTest::qWait(150);
        QCOMPARE(client.indexAllBackgroundStarts, 0);
        QCOMPARE(client.indexAllStarts, (QList<bool>{ true, false }));
        model.setSettings(nullptr);
    }

    void aSweepForNewMessagesIsReportedWhileItRuns()
    {
        MockMatrixClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setClient(&client);
        QVERIFY(!model.sweeping());
        model.sweepIndex();
        QVERIFY2(model.sweeping(), "a sweep in flight was not reported");
        QTRY_VERIFY(!model.sweeping());
        QCOMPARE(client.indexSweeps, 1);
    }

    void theIndexAllOfferIsMadeOnceAfterASignInMadeHere()
    {
        SettingsManager settings;
        settings.setBackgroundIndexing(false);
        recordAccount(settings, alice());
        MockMatrixClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setClient(&client);
        model.setSettings(&settings);
        QSignalSpy offerChanged(&model,
                                &MessageSearchController::indexAllOfferChanged);

        model.offerIndexAllAfterSignIn(alice(),true);
        QVERIFY(model.indexAllOffered());
        QCOMPARE(offerChanged.count(), 1);

        model.answerIndexAllOffer(QStringLiteral("no"));
        QVERIFY(!model.indexAllOffered());
        QVERIFY2(client.indexAllStarts.isEmpty(), "No started a pass");
        QCOMPARE(settings.indexAllOfferAnswer(alice()), QStringLiteral("no"));

        SettingsManager reread;
        model.setSettings(&reread);
        model.offerIndexAllAfterSignIn(alice(), true);
        QVERIFY2(!model.indexAllOffered(), "the offer was made twice");
        model.setSettings(nullptr);
    }

    void aRestoredSessionIsNeverOfferedIndexAll()
    {
        SettingsManager settings;
        settings.setBackgroundIndexing(false);
        recordAccount(settings, alice());
        MockMatrixClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setClient(&client);
        model.setSettings(&settings);

        model.offerIndexAllAfterSignIn(alice(),false);
        QVERIFY2(!model.indexAllOffered(), "a restored session was offered");
        QVERIFY2(settings.indexAllOfferAnswer(alice()).isEmpty(),
                 "a restore consumed the one offer");

        model.offerIndexAllAfterSignIn(alice(), true);
        QVERIFY(model.indexAllOffered());
        model.offerIndexAllAfterSignIn(QStringLiteral("@bob:mock.local"), false);
        QVERIFY2(!model.indexAllOffered(),
                 "an offer survived a switch to another account");
        model.answerIndexAllOffer(QStringLiteral("yes"));
        QVERIFY2(client.indexAllStarts.isEmpty(),
                 "a withdrawn offer could still start a pass");

        model.offerIndexAllAfterSignIn(QStringLiteral("@carol:mock.local"), true);
        QVERIFY2(!model.indexAllOffered(),
                 "an account with no record was offered");

        model.offerIndexAllAfterSignIn(alice(), true);
        QVERIFY(model.indexAllOffered());
        client.logout();
        QTRY_VERIFY(!model.indexAllOffered());
        model.setSettings(nullptr);
    }

    void yesToTheIndexAllOfferStartsThePass()
    {
        SettingsManager settings;
        settings.setBackgroundIndexing(false);
        recordAccount(settings, alice());
        MockMatrixClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setClient(&client);
        model.setSettings(&settings);

        model.offerIndexAllAfterSignIn(alice(), true);
        QVERIFY(model.indexAllOffered());
        model.answerIndexAllOffer(QStringLiteral("yes"));
        QCOMPARE(client.indexAllStarts, QList<bool>{ false });
        QTRY_COMPARE(model.indexAllState(), QStringLiteral("running"));
        QVERIFY(!model.indexAllOffered());
        QCOMPARE(settings.indexAllOfferAnswer(alice()), QStringLiteral("yes"));
        model.setSettings(nullptr);
    }

    void aLocalResultCarriesItsAttachmentFileName()
    {
        FixedLocalSearchClient client;
        QVERIFY(login(client));
        QVariantMap row = resultRow(QStringLiteral("!general:mock.local"),
                                    QStringLiteral("$img"),
                                    QStringLiteral("look at the sunset"));
        row.insert(QStringLiteral("msgtype"), QStringLiteral("m.image"));
        row.insert(QStringLiteral("filename"), QStringLiteral("IMG_2041.png"));
        client.rows = { row };
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        model.setQuery(QStringLiteral("IMG_2041"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.data(model.index(0, 0),
                            MessageSearchController::FilenameRole).toString(),
                 QStringLiteral("IMG_2041.png"));
    }

    void changingRoomsKeepsTheScanTargetAndRejectsStaleCoverage()
    {
        DeepIndexClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setClient(&client);
        const QString first = QStringLiteral("!first:mock.local");
        const QString second = QStringLiteral("!second:mock.local");
        model.setRoomId(first);
        model.refreshRoomCoverage();
        const auto old = client.coverageOp;
        client.answer = 45;
        model.indexRoomHistory(first);
        model.setRoomId(second);
        model.refreshRoomCoverage();
        const QVariantMap receipt{{QStringLiteral("state"), QStringLiteral("capped")}};
        Q_EMIT client.roomSearchCoverageReceived(old, first, receipt);
        QVERIFY(model.roomCoverage().isEmpty());
        Q_EMIT client.roomSearchCoverageReceived(client.coverageOp, second, receipt);
        QCOMPARE(model.roomCoverage(), receipt);
        QCOMPARE(model.indexingRoomId(), first);
        model.cancelRoomIndex();
        QCOMPARE(client.cancelled, quint64(45));
        Q_EMIT client.searchIndexDeepened(45, false, first, 0, false, 0, 0, QStringLiteral("local_storage"));
        QVERIFY(!model.indexWriteFailed());
        model.setRoomId(first);
        QVERIFY(model.indexWriteFailed());
        Q_EMIT client.loggedOut();
        QVERIFY(model.roomCoverage().isEmpty());
        QVERIFY(!model.indexWriteFailed());
    }

    void aRefusedRoomIndexEndsAtOnceAndCanBeRetried()
    {
        DeepIndexClient client;
        MessageSearchController model;
        model.setClient(&client);
        QSignalSpy ended(&model, &MessageSearchController::roomHistoryIndexed);
        const QString room = QStringLiteral("!general:mock.local");
        model.indexRoomHistory(room);
        QVERIFY(!model.indexing());
        QCOMPARE(ended.count(), 1);
        QCOMPARE(ended.first().at(0).toString(), room);
        QCOMPARE(ended.first().at(1).toBool(), false);
        client.answer = 41;
        model.indexRoomHistory(room);
        QCOMPARE(client.asked, 2);
        QVERIFY(model.indexing());
    }

    void aPendingRoomIndexEndsOnlyWithItsOwnResultOrSignOut()
    {
        DeepIndexClient client;
        client.answer = 41;
        MessageSearchController model;
        model.setClient(&client);
        QSignalSpy ended(&model, &MessageSearchController::roomHistoryIndexed);
        const QString room = QStringLiteral("!general:mock.local");
        model.indexRoomHistory(room);
        QVERIFY(model.indexing());
        Q_EMIT client.searchIndexDeepened(40, true, room, 1, true, 0, 0, QString());
        QVERIFY2(model.indexing(), "a stale completion ended the newer operation");
        Q_EMIT client.loggedOut();
        QVERIFY2(!model.indexing(), "sign-out left the room index busy");
        Q_EMIT client.searchIndexDeepened(41, true, room, 1, true, 0, 0, QString());
        QCOMPARE(ended.count(), 0);
        client.answer = 42;
        model.indexRoomHistory(room);
        QCOMPARE(client.asked, 2);
    }

    void aRedactionDropsAServerResultAndALatePageCannotRestoreIt()
    {
        ManualSearchClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        model.setSource(QStringLiteral("server"));
        const QString room = QStringLiteral("!general:mock.local");
        model.setQuery(QStringLiteral("hit"));
        QTRY_COMPARE(model.state(), QStringLiteral("loading"));
        client.answerServer(
            QVariantList{ resultRow(room, QStringLiteral("$secret"),
                                    QStringLiteral("secret body")),
                          resultRow(room, QStringLiteral("$keep"),
                                    QStringLiteral("keep body")) },
            QStringLiteral("batch2"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 2);

        model.loadMore();
        QTRY_COMPARE(model.state(), QStringLiteral("loading_more"));
        Q_EMIT client.eventRedacted(room, QStringLiteral("$secret"));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.rowAt(0).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$keep"));

        client.answerServer(
            QVariantList{ resultRow(room, QStringLiteral("$secret"),
                                    QStringLiteral("secret body")),
                          resultRow(room, QStringLiteral("$older"),
                                    QStringLiteral("older body")) });
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QStringList ids;
        for (int row = 0; row < model.rowCount(); ++row)
            ids << model.rowAt(row).value(QStringLiteral("eventId")).toString();
        QCOMPARE(ids, (QStringList{ "$keep", "$older" }));
    }

    void aRedactionDropsALocalResultAndALateAnswerCannotRestoreIt()
    {
        ManualSearchClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        const QString room = QStringLiteral("!general:mock.local");
        model.setQuery(QStringLiteral("needle"));
        QTRY_COMPARE(model.state(), QStringLiteral("loading"));
        client.answerLocal(
            QVariantList{ resultRow(room, QStringLiteral("$secret"),
                                    QStringLiteral("secret needle")),
                          resultRow(room, QStringLiteral("$keep"),
                                    QStringLiteral("keep needle")) });
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 2);

        model.search();
        QTRY_COMPARE(model.state(), QStringLiteral("loading"));
        Q_EMIT client.eventRedacted(room, QStringLiteral("$secret"));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.rowAt(0).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$keep"));

        client.answerLocal(
            QVariantList{ resultRow(room, QStringLiteral("$secret"),
                                    QStringLiteral("secret needle")),
                          resultRow(room, QStringLiteral("$older"),
                                    QStringLiteral("older needle")) });
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.rowAt(0).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$older"));
    }

    void aRedactedReplyTargetKeepsTheReplyAndScrubsItsFallback()
    {
        ManualSearchClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        model.setSource(QStringLiteral("server"));
        const QString room = QStringLiteral("!general:mock.local");
        model.setQuery(QStringLiteral("answer"));
        QTRY_COMPARE(model.state(), QStringLiteral("loading"));

        QVariantMap reply = resultRow(
            room, QStringLiteral("$reply"),
            QStringLiteral("> <@alice:mock.local> secret\n\nmy answer"));
        reply.insert(QStringLiteral("replyToEventId"), QStringLiteral("$orig"));
        client.answerServer(
            QVariantList{ reply,
                          resultRow(room, QStringLiteral("$keep"),
                                    QStringLiteral("keep answer")) },
            QStringLiteral("batch2"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.totalCount(), 2);

        model.loadMore();
        QTRY_COMPARE(model.state(), QStringLiteral("loading_more"));
        Q_EMIT client.eventRedacted(room, QStringLiteral("$orig"));
        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.rowAt(0).value(QStringLiteral("body")).toString(),
                 QStringLiteral("my answer"));

        QVariantMap late = resultRow(
            room, QStringLiteral("$lateReply"),
            QStringLiteral("> <@alice:mock.local> secret\n\nlate answer"));
        late.insert(QStringLiteral("replyToEventId"), QStringLiteral("$orig"));
        client.answerServer(
            QVariantList{ late,
                          resultRow(room, QStringLiteral("$older"),
                                    QStringLiteral("older answer")) });
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 4);
        bool found = false;
        for (int row = 0; row < model.rowCount(); ++row) {
            const QVariantMap value = model.rowAt(row);
            if (value.value(QStringLiteral("eventId")).toString()
                != QLatin1String("$lateReply"))
                continue;
            found = true;
            QCOMPARE(value.value(QStringLiteral("body")).toString(),
                     QStringLiteral("late answer"));
        }
        QVERIFY(found);
    }

    void aFallbackOnlyReplyIsDroppedWhenItsTargetIsRedacted()
    {
        ManualSearchClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        model.setSource(QStringLiteral("server"));
        const QString room = QStringLiteral("!general:mock.local");
        model.setQuery(QStringLiteral("fallback"));
        QTRY_COMPARE(model.state(), QStringLiteral("loading"));

        QVariantMap reply = resultRow(
            room, QStringLiteral("$reply"),
            QStringLiteral("> <@alice:mock.local> secret\n\n"));
        reply.insert(QStringLiteral("replyToEventId"), QStringLiteral("$orig"));
        client.answerServer(
            QVariantList{ reply,
                          resultRow(room, QStringLiteral("$keep"),
                                    QStringLiteral("keep fallback")) },
            QStringLiteral("batch2"), 3);
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.totalCount(), 3);

        model.loadMore();
        QTRY_COMPARE(model.state(), QStringLiteral("loading_more"));
        Q_EMIT client.eventRedacted(room, QStringLiteral("$orig"));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.rowAt(0).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$keep"));
        QCOMPARE(model.totalCount(), 2);

        QVariantMap late = resultRow(
            room, QStringLiteral("$lateReply"),
            QStringLiteral("> <@alice:mock.local> secret\n\n"));
        late.insert(QStringLiteral("replyToEventId"), QStringLiteral("$orig"));
        client.answerServer(
            QVariantList{ late,
                          resultRow(room, QStringLiteral("$older"),
                                    QStringLiteral("older fallback")) },
            QString(), 3);
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.rowAt(0).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$keep"));
        QCOMPARE(model.rowAt(1).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$older"));
        QCOMPARE(model.totalCount(), 2);
    }

    void aRedactedEditTargetDropsTheResultImmediatelyAndOnALatePage()
    {
        ManualSearchClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        model.setSource(QStringLiteral("server"));
        const QString room = QStringLiteral("!general:mock.local");
        model.setQuery(QStringLiteral("revised"));
        QTRY_COMPARE(model.state(), QStringLiteral("loading"));

        QVariantMap edit = resultRow(room, QStringLiteral("$edit"),
                                     QStringLiteral("* revised"));
        edit.insert(QStringLiteral("editId"), QStringLiteral("$edit"));
        edit.insert(QStringLiteral("replacesEventId"),
                    QStringLiteral("$orig"));
        client.answerServer(
            QVariantList{ edit,
                          resultRow(room, QStringLiteral("$keep"),
                                    QStringLiteral("keep revised")) },
            QStringLiteral("batch2"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 2);

        model.loadMore();
        QTRY_COMPARE(model.state(), QStringLiteral("loading_more"));
        Q_EMIT client.eventRedacted(room, QStringLiteral("$orig"));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.rowAt(0).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$keep"));
        QCOMPARE(model.totalCount(), 1);

        QVariantMap lateEdit = resultRow(room, QStringLiteral("$lateEdit"),
                                         QStringLiteral("* late revised"));
        lateEdit.insert(QStringLiteral("editId"),
                        QStringLiteral("$lateEdit"));
        lateEdit.insert(QStringLiteral("replacesEventId"),
                        QStringLiteral("$orig"));
        client.answerServer(
            QVariantList{ lateEdit,
                          resultRow(room, QStringLiteral("$older"),
                                    QStringLiteral("older revised")) });
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.rowAt(0).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$keep"));
        QCOMPARE(model.rowAt(1).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$older"));
    }

    void aRedactionDropsALocalEditAndItsLateAnswer()
    {
        ManualSearchClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        const QString room = QStringLiteral("!general:mock.local");
        model.setQuery(QStringLiteral("edited"));
        QTRY_COMPARE(model.state(), QStringLiteral("loading"));

        QVariantMap edit = resultRow(room, QStringLiteral("$local"),
                                     QStringLiteral("edited body"));
        edit.insert(QStringLiteral("editId"), QStringLiteral("$revision"));
        client.answerLocal(
            QVariantList{ edit,
                          resultRow(room, QStringLiteral("$keep"),
                                    QStringLiteral("keep edited")) });
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 2);

        model.search();
        QTRY_COMPARE(model.state(), QStringLiteral("loading"));
        Q_EMIT client.eventRedacted(room, QStringLiteral("$revision"));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.rowAt(0).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$keep"));

        QVariantMap lateEdit = resultRow(room, QStringLiteral("$late"),
                                         QStringLiteral("late edited"));
        lateEdit.insert(QStringLiteral("editId"),
                        QStringLiteral("$revision"));
        client.answerLocal(
            QVariantList{ lateEdit,
                          resultRow(room, QStringLiteral("$older"),
                                    QStringLiteral("older edited")) });
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.rowAt(0).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$older"));
    }

    void aPendingAnswerCannotRaiseTheCountOverARedactedResult()
    {
        ManualSearchClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        model.setSource(QStringLiteral("server"));
        const QString room = QStringLiteral("!general:mock.local");
        model.setQuery(QStringLiteral("count"));
        QTRY_COMPARE(model.state(), QStringLiteral("loading"));
        client.answerServer(
            QVariantList{ resultRow(room, QStringLiteral("$secret"),
                                    QStringLiteral("secret count")),
                          resultRow(room, QStringLiteral("$keep"),
                                    QStringLiteral("keep count")) },
            QStringLiteral("batch2"));
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.totalCount(), 2);

        model.loadMore();
        QTRY_COMPARE(model.state(), QStringLiteral("loading_more"));
        Q_EMIT client.eventRedacted(room, QStringLiteral("$secret"));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.totalCount(), 1);

        client.answerServer(QVariantList{}, QString(), 2);
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.totalCount(), 1);
        QVERIFY(model.totalCount() >= static_cast<quint64>(model.rowCount()));
    }

    void aFirstPageWithOnlyARedactedResultHasZeroCount()
    {
        ManualSearchClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        model.setSource(QStringLiteral("server"));
        const QString room = QStringLiteral("!general:mock.local");
        model.setQuery(QStringLiteral("only"));
        QTRY_COMPARE(model.state(), QStringLiteral("loading"));

        Q_EMIT client.eventRedacted(room, QStringLiteral("$secret"));
        client.answerServer(
            QVariantList{ resultRow(room, QStringLiteral("$secret"),
                                    QStringLiteral("secret only")) },
            QString(), 1);
        QTRY_COMPARE(model.state(), QStringLiteral("no_results"));
        QCOMPARE(model.rowCount(), 0);
        QCOMPARE(model.totalCount(), 0);
    }

    void aFirstPageRedactionKeepsTheCompanionCount()
    {
        ManualSearchClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        model.setSource(QStringLiteral("server"));
        const QString room = QStringLiteral("!general:mock.local");
        model.setQuery(QStringLiteral("companion"));
        QTRY_COMPARE(model.state(), QStringLiteral("loading"));

        Q_EMIT client.eventRedacted(room, QStringLiteral("$secret"));
        client.answerServer(
            QVariantList{ resultRow(room, QStringLiteral("$secret"),
                                    QStringLiteral("secret companion")),
                          resultRow(room, QStringLiteral("$keep"),
                                    QStringLiteral("keep companion")) },
            QString(), 2);
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.rowAt(0).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$keep"));
        QCOMPARE(model.totalCount(), 1);
    }

    void aRepeatedRedactedIdentityIsNotCountedTwice()
    {
        ManualSearchClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        model.setSource(QStringLiteral("server"));
        const QString room = QStringLiteral("!general:mock.local");
        model.setQuery(QStringLiteral("repeat"));
        QTRY_COMPARE(model.state(), QStringLiteral("loading"));
        client.answerServer(
            QVariantList{ resultRow(room, QStringLiteral("$secret"),
                                    QStringLiteral("secret repeat")),
                          resultRow(room, QStringLiteral("$keep"),
                                    QStringLiteral("keep repeat")) },
            QStringLiteral("batch2"), 4);
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.totalCount(), 4);

        model.loadMore();
        QTRY_COMPARE(model.state(), QStringLiteral("loading_more"));
        Q_EMIT client.eventRedacted(room, QStringLiteral("$secret"));
        QCOMPARE(model.totalCount(), 3);

        client.answerServer(
            QVariantList{ resultRow(room, QStringLiteral("$secret"),
                                    QStringLiteral("secret repeat")),
                          resultRow(room, QStringLiteral("$older"),
                                    QStringLiteral("older repeat")) },
            QString(), 4);
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 2);
        QCOMPARE(model.totalCount(), 3);
    }

    void anAccountSwitchForgetsThePreviousAccountsRedactions()
    {
        ManualSearchClient first;
        ManualSearchClient second;
        QVERIFY(login(first));
        QVERIFY(login(second));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&first);
        model.setSource(QStringLiteral("server"));
        const QString room = QStringLiteral("!general:mock.local");
        model.setQuery(QStringLiteral("switch"));
        QTRY_COMPARE(model.state(), QStringLiteral("loading"));
        Q_EMIT first.eventRedacted(room, QStringLiteral("$shared"));

        model.setClient(&second);
        model.search();
        QTRY_COMPARE(model.state(), QStringLiteral("loading"));
        second.answerServer(
            QVariantList{ resultRow(room, QStringLiteral("$shared"),
                                    QStringLiteral("the next account's body")) });
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.rowAt(0).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$shared"));
    }

    void aPendingPageAfterRedactionOverflowCannotRestoreAResult()
    {
        ManualSearchClient client;
        QVERIFY(login(client));
        MessageSearchController model;
        model.setDebounceMs(0);
        model.setClient(&client);
        model.setSource(QStringLiteral("server"));
        const QString room = QStringLiteral("!general:mock.local");
        model.setQuery(QStringLiteral("overflow"));
        QTRY_COMPARE(model.state(), QStringLiteral("loading"));

        const QString secret = QStringLiteral("$secret");
        for (int i = 0; i < 5000; ++i) {
            Q_EMIT client.eventRedacted(
                room, i == 0 ? secret : QStringLiteral("$r%1").arg(i));
        }
        client.answerServer(
            QVariantList{ resultRow(room, secret,
                                    QStringLiteral("secret overflow")),
                          resultRow(room, QStringLiteral("$keep"),
                                    QStringLiteral("keep overflow")) });
        QTRY_COMPARE(model.state(), QStringLiteral("results"));
        QCOMPARE(model.rowCount(), 1);
        QCOMPARE(model.rowAt(0).value(QStringLiteral("eventId")).toString(),
                 QStringLiteral("$keep"));
    }
};

QTEST_MAIN(MessageSearchControllerTest)
#include "MessageSearchControllerTest.moc"
