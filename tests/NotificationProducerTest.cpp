
#include "app/SettingsManager.h"
#include "matrix/CallSignal.h"
#include "matrix/TimelineEvent.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QSignalSpy>
#include <QtTest>

#include <algorithm>

#ifdef ENABLE_RUST_SDK_BACKEND
#include "matrix/RustSdkMatrixClient.h"
#endif

class NotificationProducerTest : public QObject
{
    Q_OBJECT

#ifdef ENABLE_RUST_SDK_BACKEND
private:
    static inline const QString kRoom = QStringLiteral("!r:example.org");
    static inline quint64 g_generation = 0;
    static constexpr int HighlightGapWaitMs = 3000;

    struct Sink {
        QList<TimelineEvent> appended;
        QList<TimelineEvent> observed;
        QList<TimelineEvent> decrypted;
        QStringList redacted;
        QList<QPair<int, TimelineEvent>> insertedAt;
        QList<QPair<QString, int>> highlightGaps;
        QStringList receiptsAccepted;
        QStringList receiptsFailed;
        int seedFailed = 0;
        QStringList seedFailureCategories;
        QList<QPair<QString, bool>> invitesAnswered;
        QList<QVariantList> seeds;
        QList<CallSignal> calls;
        struct Reaction {
            QString id;
            bool targetIsOwn = false;
            bool backlog = false;
        };
        QList<Reaction> reactions;
    };

    static void watch(RustSdkMatrixClient &client, Sink &sink)
    {
        QObject::connect(&client, &MatrixClient::eventAppended,
                         [&sink](const QString &, const TimelineEvent &e) {
                             sink.appended.append(e);
                         });
        QObject::connect(&client, &MatrixClient::liveEventObserved,
                         [&sink](const QString &room, const TimelineEvent &e) {
                             QCOMPARE(room, e.roomId);
                             sink.observed.append(e);
                         });
        QObject::connect(&client, &MatrixClient::eventDecrypted,
                         [&sink](const QString &, const TimelineEvent &e) {
                             sink.decrypted.append(e);
                         });
        QObject::connect(&client, &MatrixClient::eventRedacted,
                         [&sink](const QString &, const QString &id) {
                             sink.redacted.append(id);
                         });
        QObject::connect(&client, &MatrixClient::eventInsertedAt,
                         [&sink](const QString &, int index, const TimelineEvent &e) {
                             sink.insertedAt.append({ index, e });
                         });
        QObject::connect(&client, &MatrixClient::roomHighlightsUnnotified,
                         [&sink](const QString &room, int count) {
                             sink.highlightGaps.append({ room, count });
                         });
        QObject::connect(&client, &MatrixClient::readReceiptAccepted,
                         [&sink](const QString &, const QString &id) {
                             sink.receiptsAccepted.append(id);
                         });
        QObject::connect(&client, &MatrixClient::readReceiptFailed,
                         [&sink](const QString &, const QString &id) {
                             sink.receiptsFailed.append(id);
                         });
        QObject::connect(&client, &MatrixClient::activitySeedFailed,
                         [&sink](const QString &category) {
                             ++sink.seedFailed;
                             sink.seedFailureCategories.append(category);
                         });
        QObject::connect(&client, &MatrixClient::inviteAnswered,
                         [&sink](const QString &room, bool accepted) {
                             sink.invitesAnswered.append({ room, accepted });
                         });
        QObject::connect(&client, &MatrixClient::activitySeedReceived,
                         [&sink](const QVariantList &entries) {
                             sink.seeds.append(entries);
                         });
        QObject::connect(&client, &MatrixClient::callSignalReceived,
                         [&sink](const CallSignal &signal) {
                             sink.calls.append(signal);
                         });
        QObject::connect(&client, &MatrixClient::reactionEventReceived,
                         [&sink](const QString &, const QString &id,
                                 const QString &, const QString &,
                                 const QString &, qint64, bool own, bool backlog) {
                             sink.reactions.append({ id, own, backlog });
                         });
    }

    static QJsonObject message(const QString &eventId, const QString &body)
    {
        QJsonObject event;
        event.insert(QStringLiteral("event_id"), eventId);
        event.insert(QStringLiteral("sender"), QStringLiteral("@bob:example.org"));
        event.insert(QStringLiteral("body"), body);
        event.insert(QStringLiteral("msgtype"), QStringLiteral("text"));
        event.insert(QStringLiteral("timestamp_ms"), 1700000000000.0);
        event.insert(QStringLiteral("is_encrypted"), false);
        event.insert(QStringLiteral("is_decrypted"), false);
        event.insert(QStringLiteral("undecryptable"), false);
        event.insert(QStringLiteral("mentions_me"), false);
        event.insert(QStringLiteral("mentions_room"), false);
        event.insert(QStringLiteral("thread_root_id"), QString());
        return event;
    }

    static QJsonObject undecryptable(const QString &eventId)
    {
        QJsonObject event = message(eventId, QString());
        event.insert(QStringLiteral("msgtype"), QStringLiteral("encrypted"));
        event.insert(QStringLiteral("is_encrypted"), true);
        event.insert(QStringLiteral("undecryptable"), true);
        return event;
    }

    static QJsonObject envelope(const QString &type, const QJsonObject &event,
                                const QString &room = kRoom)
    {
        QJsonObject out;
        out.insert(QStringLiteral("type"), type);
        out.insert(QStringLiteral("room_id"), room);
        out.insert(QStringLiteral("event"), event);
        return out;
    }

    static QJsonObject roomJson(const QString &id, int highlights, bool encrypted = false)
    {
        QJsonObject room;
        room.insert(QStringLiteral("encrypted"), encrypted);
        room.insert(QStringLiteral("encryption_known"), true);
        room.insert(QStringLiteral("id"), id);
        room.insert(QStringLiteral("name"), QStringLiteral("r"));
        room.insert(QStringLiteral("membership"), QStringLiteral("joined"));
        room.insert(QStringLiteral("unread_count"), highlights);
        room.insert(QStringLiteral("highlight_count"), highlights);
        return room;
    }

    static void listRoom(RustSdkMatrixClient &client, int highlights, bool encrypted = false)
    {
        QJsonObject snapshot;
        snapshot.insert(QStringLiteral("type"), QStringLiteral("room_snapshot"));
        snapshot.insert(QStringLiteral("rooms"),
                        QJsonArray{ roomJson(kRoom, highlights, encrypted) });
        client.handleRustEventForTest(snapshot);
    }

    static QJsonObject item(const QString &itemId, const QString &eventId,
                            const QString &body)
    {
        QJsonObject item;
        item.insert(QStringLiteral("item_id"), itemId);
        item.insert(QStringLiteral("kind"), QStringLiteral("event"));
        item.insert(QStringLiteral("event_id"), eventId);
        item.insert(QStringLiteral("sender"), QStringLiteral("@bob:example.org"));
        item.insert(QStringLiteral("msgtype"), QStringLiteral("text"));
        item.insert(QStringLiteral("body"), body);
        item.insert(QStringLiteral("timestamp_ms"), 1700000000000.0);
        return item;
    }

    static QJsonObject failedEcho(const QString &txn)
    {
        QJsonObject echo = item(txn, QString(), QStringLiteral("mine"));
        echo.remove(QStringLiteral("event_id"));
        echo.insert(QStringLiteral("transaction_id"), txn);
        echo.insert(QStringLiteral("sender"), QStringLiteral("@me:example.org"));
        echo.insert(QStringLiteral("is_local_echo"), true);
        echo.insert(QStringLiteral("send_state"), QStringLiteral("failed"));
        return echo;
    }

    static void openRoom(RustSdkMatrixClient &client, const QJsonArray &items)
    {
        const quint64 generation = ++g_generation;
        client.m_timelineTrackers[kRoom].request(kRoom);
        QJsonObject reset;
        reset.insert(QStringLiteral("type"), QStringLiteral("timeline_reset"));
        reset.insert(QStringLiteral("room_id"), kRoom);
        reset.insert(QStringLiteral("room_generation"),
                     static_cast<double>(generation));
        reset.insert(QStringLiteral("items"), items);
        client.handleRustEventForTest(reset);
        QCOMPARE(client.m_timelineTrackers.value(kRoom).activeRoom(), kRoom);
    }

    static QJsonObject diff(const QString &op, int index, const QJsonObject &item)
    {
        QJsonObject d;
        d.insert(QStringLiteral("type"), QStringLiteral("timeline_diff"));
        d.insert(QStringLiteral("room_id"), kRoom);
        d.insert(QStringLiteral("room_generation"),
                 static_cast<double>(g_generation));
        d.insert(QStringLiteral("op"), op);
        if (index >= 0)
            d.insert(QStringLiteral("index"), index);
        d.insert(QStringLiteral("item"), item);
        return d;
    }
#endif

private slots:
    void aThreadReplyInTheOpenRoomIsObservedAndNeverAppended()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        listRoom(client, 0);
        client.m_timelineTrackers[kRoom].request(kRoom);

        QJsonObject reply = message(QStringLiteral("$reply"), QStringLiteral("@me hi"));
        reply.insert(QStringLiteral("thread_root_id"), QStringLiteral("$root"));
        reply.insert(QStringLiteral("mentions_me"), true);
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), reply));

        QVERIFY2(sink.appended.isEmpty(),
                 "a thread reply reached eventAppended, i.e. the main timeline");
        QCOMPARE(sink.observed.size(), 1);
        QCOMPARE(sink.observed.first().eventId, QStringLiteral("$reply"));
        QCOMPARE(sink.observed.first().threadRootId, QStringLiteral("$root"));
        QVERIFY(sink.observed.first().mentionsMe);
        QVERIFY(client.timeline(kRoom).isEmpty());

        client.handleRustEventForTest(envelope(
            QStringLiteral("timeline_event"),
            message(QStringLiteral("$plain"), QStringLiteral("plain"))));
        QCOMPARE(sink.appended.size(), 1);
        QCOMPARE(sink.appended.first().eventId, QStringLiteral("$plain"));
        QCOMPARE(sink.observed.size(), 1);
        int plainRows = 0;
        for (const auto &row : client.timeline(kRoom)) {
            if (row.eventId == QStringLiteral("$plain"))
                ++plainRows;
        }
        QCOMPARE(plainRows, 1);
#endif
    }

    void aSyncedPeerMessageAndItsTimelineDiffReachTheMirrorExactlyOnce()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        listRoom(client, 0);
        openRoom(client, QJsonArray{ item(QStringLiteral("i0"),
                                          QStringLiteral("$seed"),
                                          QStringLiteral("seed")) });

        client.handleRustEventForTest(envelope(
            QStringLiteral("timeline_event"),
            message(QStringLiteral("$peer"), QStringLiteral("from bob"))));
        QCOMPARE(sink.appended.size(), 1);
        QCOMPARE(sink.appended.first().eventId, QStringLiteral("$peer"));

        const auto peerRows = [&client]() {
            int n = 0;
            for (const auto &row : client.timeline(kRoom)) {
                if (row.eventId == QStringLiteral("$peer"))
                    ++n;
            }
            return n;
        };
        QCOMPARE(peerRows(), 1);

        client.handleRustEventForTest(diff(
            QStringLiteral("push_back"), -1,
            item(QStringLiteral("i1"), QStringLiteral("$peer"),
                 QStringLiteral("from bob"))));
        QCOMPARE(sink.appended.size(), 1);
        QCOMPARE(peerRows(), 1);
#endif
    }

    void aPeerBeforeTheReadMarkerIsInsertedAndObservedOnce()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        listRoom(client, 0);
        QJsonObject marker;
        marker.insert(QStringLiteral("item_id"), QStringLiteral("read1"));
        marker.insert(QStringLiteral("kind"), QStringLiteral("read_marker"));
        openRoom(client, QJsonArray{ item(QStringLiteral("i0"),
                                          QStringLiteral("$seed"),
                                          QStringLiteral("seed")),
                                     marker });

        const auto rowsOf = [&client](const QString &id) {
            int n = 0;
            for (const auto &row : client.timeline(kRoom)) {
                if (row.eventId == id)
                    ++n;
            }
            return n;
        };

        client.handleRustEventForTest(envelope(
            QStringLiteral("timeline_event"),
            message(QStringLiteral("$peer"), QStringLiteral("from bob"))));
        QVERIFY(sink.appended.isEmpty());
        QCOMPARE(sink.insertedAt.size(), 1);
        QCOMPARE(sink.insertedAt.first().second.eventId, QStringLiteral("$peer"));
        QCOMPARE(sink.observed.size(), 1);
        QCOMPARE(sink.observed.first().eventId, QStringLiteral("$peer"));
        QCOMPARE(rowsOf(QStringLiteral("$peer")), 1);
        QCOMPARE(client.timeline(kRoom).size(), 3);
        QCOMPARE(client.timeline(kRoom).at(1).eventId, QStringLiteral("$peer"));
        QVERIFY(client.timeline(kRoom).at(2).isVirtual());

        sink.observed.clear();
        sink.insertedAt.clear();
        client.closeRoomTimeline();
        client.handleRustEventForTest(envelope(
            QStringLiteral("timeline_event"),
            message(QStringLiteral("$peer2"), QStringLiteral("from bob again"))));
        QVERIFY(sink.appended.isEmpty());
        QCOMPARE(sink.insertedAt.size(), 1);
        QCOMPARE(sink.insertedAt.first().second.eventId, QStringLiteral("$peer2"));
        QCOMPARE(sink.observed.size(), 1);
        QCOMPARE(sink.observed.first().eventId, QStringLiteral("$peer2"));
        QCOMPARE(rowsOf(QStringLiteral("$peer2")), 1);
        QCOMPARE(rowsOf(QStringLiteral("$peer")), 1);
#endif
    }

    void aBackgroundEditInvalidatesTheUnaggregatedMirror()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        listRoom(client, 0);
        const auto original = message(QStringLiteral("$original"), QStringLiteral("old"));
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), original));
        QCOMPARE(client.timeline(kRoom).size(), 1);
        QCOMPARE(sink.appended.size(), 1);
        auto edit = message(QStringLiteral("$edit"), QStringLiteral("* new"));
        edit.insert(QStringLiteral("replaces_event_id"), QStringLiteral("$original"));
        edit.insert(QStringLiteral("new_body"), QStringLiteral("new"));
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), edit));
        QVERIFY2(client.timeline(kRoom).isEmpty(), "cached original would flash on reopen");
        const int announced = sink.appended.size();

        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), original));
        QCOMPARE(sink.appended.size(), announced);
        QVERIFY2(client.timeline(kRoom).isEmpty(), "replayed original restored the unedited body");

        const auto second = message(QStringLiteral("$second"), QStringLiteral("old2"));
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), second));
        QCOMPARE(client.timeline(kRoom).size(), 1);
        auto lateEdit = edit;
        lateEdit.insert(QStringLiteral("event_id"), QStringLiteral("$edit2"));
        lateEdit.insert(QStringLiteral("replaces_event_id"), QStringLiteral("$second"));
        client.handleRustEventForTest(envelope(QStringLiteral("event_decrypted"), lateEdit));
        QVERIFY(client.timeline(kRoom).isEmpty());
        const int afterLate = sink.appended.size();
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), second));
        QCOMPARE(sink.appended.size(), afterLate);
        QVERIFY(client.timeline(kRoom).isEmpty());

        const auto third = message(QStringLiteral("$third"), QStringLiteral("old3"));
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), third));
        QCOMPARE(client.timeline(kRoom).size(), 1);
        QJsonObject redaction;
        redaction.insert(QStringLiteral("type"), QStringLiteral("event_redacted"));
        redaction.insert(QStringLiteral("room_id"), kRoom);
        redaction.insert(QStringLiteral("redacts"), QStringLiteral("$edit"));
        client.handleRustEventForTest(redaction);
        QVERIFY2(client.timeline(kRoom).isEmpty(), "redacted edit left a stale cached version");
        const int afterRedaction = sink.appended.size();
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), third));
        QCOMPARE(sink.appended.size(), afterRedaction);
        QVERIFY(client.timeline(kRoom).isEmpty());
#endif
    }

    void aSyncedEditCarriesItsFactsAndAReplyResolvesItsTarget()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        listRoom(client, 0);

        QJsonObject mine = message(QStringLiteral("$mine"), QStringLiteral("hello"));
        mine.insert(QStringLiteral("sender"), QStringLiteral("@me:example.org"));
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), mine));

        QJsonObject reply = message(QStringLiteral("$reply"), QStringLiteral("yes"));
        reply.insert(QStringLiteral("in_reply_to"), QStringLiteral("$mine"));
        reply.insert(QStringLiteral("backlog"), true);
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), reply));
        QCOMPARE(sink.appended.size(), 2);
        QCOMPARE(sink.appended.at(1).replyToEventId, QStringLiteral("$mine"));
        QCOMPARE(sink.appended.at(1).replyToSenderId, QStringLiteral("@me:example.org"));
        QVERIFY(sink.appended.at(1).backlog);

        QJsonObject edit = message(QStringLiteral("$edit"), QStringLiteral("* hello!"));
        edit.insert(QStringLiteral("replaces_event_id"), QStringLiteral("$mine"));
        edit.insert(QStringLiteral("new_body"), QStringLiteral("hello!"));
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), edit));
        QCOMPARE(sink.appended.size(), 3);
        QVERIFY2(sink.appended.at(2).isEdit, "an edit went out unmarked");
        QCOMPARE(sink.appended.at(2).replacesEventId, QStringLiteral("$mine"));
        QCOMPARE(sink.appended.at(2).editNewBody, QStringLiteral("hello!"));
#endif
    }

    void aSyncedPollIsForwardedOnceAndNeverMirrored()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        listRoom(client, 0);

        QJsonObject poll = message(QStringLiteral("$poll"), QStringLiteral("Lunch?"));
        poll.insert(QStringLiteral("msgtype"), QStringLiteral("poll"));
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), poll));
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), poll));
        QCOMPARE(sink.appended.size(), 1);
        QCOMPARE(sink.appended.first().type, TimelineEvent::Poll);
        QVERIFY(client.timeline(kRoom).isEmpty());
#endif
    }

    void aLateDecryptionIsAnnouncedOnceAndOnlyForWhatArrived()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        listRoom(client, 0);

        client.handleRustEventForTest(envelope(
            QStringLiteral("timeline_event"), undecryptable(QStringLiteral("$e"))));
        QCOMPARE(sink.appended.size(), 1);
        QVERIFY(sink.appended.first().undecryptable);

        QJsonObject readable = message(QStringLiteral("$e"), QStringLiteral("@me look"));
        readable.insert(QStringLiteral("is_encrypted"), true);
        readable.insert(QStringLiteral("is_decrypted"), true);
        readable.insert(QStringLiteral("mentions_me"), true);
        readable.insert(QStringLiteral("push_notify"), true);
        readable.insert(QStringLiteral("push_highlight"), true);
        client.handleRustEventForTest(envelope(QStringLiteral("event_decrypted"), readable));
        QCOMPARE(sink.decrypted.size(), 1);
        const TimelineEvent &decrypted = sink.decrypted.first();
        QCOMPARE(decrypted.eventId, QStringLiteral("$e"));
        QCOMPARE(decrypted.roomId, kRoom);
        QVERIFY(!decrypted.undecryptable);
        QVERIFY(decrypted.mentionsMe);
        QVERIFY(decrypted.pushHighlight);
        QVERIFY(!decrypted.backlog);
        QCOMPARE(client.timeline(kRoom).size(), 1);
        QVERIFY(!client.timeline(kRoom).first().undecryptable);
        client.handleRustEventForTest(envelope(QStringLiteral("event_decrypted"), readable));
        QCOMPARE(sink.decrypted.size(), 1);

        QJsonObject stranger = readable;
        stranger.insert(QStringLiteral("event_id"), QStringLiteral("$stranger"));
        client.handleRustEventForTest(envelope(QStringLiteral("event_decrypted"), stranger));
        QCOMPARE(sink.decrypted.size(), 1);

        QJsonObject old = undecryptable(QStringLiteral("$old"));
        old.insert(QStringLiteral("backlog"), true);
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), old));
        QJsonObject oldReadable = readable;
        oldReadable.insert(QStringLiteral("event_id"), QStringLiteral("$old"));
        client.handleRustEventForTest(envelope(QStringLiteral("event_decrypted"), oldReadable));
        QCOMPARE(sink.decrypted.size(), 2);
        QVERIFY(sink.decrypted.at(1).backlog);
#endif
    }

    void aRedactionIsAnnouncedWithoutGettingAheadOfTheOpenTimeline()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        listRoom(client, 0);

        client.handleRustEventForTest(envelope(
            QStringLiteral("timeline_event"),
            message(QStringLiteral("$secret"), QStringLiteral("private"))));
        QJsonObject redaction;
        redaction.insert(QStringLiteral("type"), QStringLiteral("event_redacted"));
        redaction.insert(QStringLiteral("room_id"), kRoom);
        redaction.insert(QStringLiteral("redacts"), QStringLiteral("$secret"));
        redaction.insert(QStringLiteral("redaction_event_id"), QStringLiteral("$r1"));
        client.handleRustEventForTest(redaction);
        QCOMPARE(sink.redacted, QStringList{ QStringLiteral("$secret") });
        QVERIFY(client.timeline(kRoom).first().redacted);
        QVERIFY(client.timeline(kRoom).first().body.isEmpty());

        openRoom(client, QJsonArray{ item(QStringLiteral("i0"), QStringLiteral("$row"),
                                          QStringLiteral("row")) });
        redaction.insert(QStringLiteral("redacts"), QStringLiteral("$row"));
        client.handleRustEventForTest(redaction);
        QCOMPARE(sink.redacted.size(), 2);
        QCOMPARE(sink.redacted.last(), QStringLiteral("$row"));
        QVERIFY(!client.timeline(kRoom).first().redacted);

        QJsonObject gone = item(QStringLiteral("i0"), QStringLiteral("$row"), QString());
        gone.insert(QStringLiteral("redacted"), true);
        client.handleRustEventForTest(diff(QStringLiteral("set"), 0, gone));
        QCOMPARE(sink.redacted.size(), 2);
        QVERIFY(client.timeline(kRoom).first().redacted);

        redaction.insert(QStringLiteral("redacts"), QStringLiteral("$reaction"));
        client.handleRustEventForTest(redaction);
        QCOMPARE(sink.redacted.size(), 3);
        QCOMPARE(sink.redacted.last(), QStringLiteral("$reaction"));
#endif
    }

    void theOpenTimelinesInsertsAndSetsReachTheNotificationPath()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        listRoom(client, 0);
        openRoom(client, QJsonArray{
            item(QStringLiteral("i0"), QStringLiteral("$a"), QStringLiteral("a")),
            failedEcho(QStringLiteral("txn1")),
        });

        client.handleRustEventForTest(diff(
            QStringLiteral("insert"), 1,
            item(QStringLiteral("i1"), QStringLiteral("$new"), QStringLiteral("new"))));
        QCOMPARE(sink.insertedAt.size(), 1);
        QCOMPARE(sink.insertedAt.first().first, 1);
        QVERIFY(sink.appended.isEmpty());
        QCOMPARE(sink.observed.size(), 1);
        QCOMPARE(sink.observed.first().eventId, QStringLiteral("$new"));

        QJsonObject utd = item(QStringLiteral("i2"), QStringLiteral("$utd"), QString());
        utd.insert(QStringLiteral("undecryptable"), true);
        utd.insert(QStringLiteral("is_encrypted"), true);
        client.handleRustEventForTest(diff(QStringLiteral("push_back"), -1, utd));
        QCOMPARE(sink.appended.size(), 1);
        const int row = client.timeline(kRoom).size() - 1;
        QJsonObject readable = item(QStringLiteral("i2"), QStringLiteral("$utd"),
                                    QStringLiteral("now readable"));
        readable.insert(QStringLiteral("is_encrypted"), true);
        readable.insert(QStringLiteral("is_decrypted"), true);
        client.handleRustEventForTest(diff(QStringLiteral("set"), row, readable));
        QCOMPARE(sink.decrypted.size(), 1);
        QCOMPARE(sink.decrypted.first().eventId, QStringLiteral("$utd"));
        QCOMPARE(sink.decrypted.first().roomId, kRoom);
        client.handleRustEventForTest(diff(QStringLiteral("set"), row, readable));
        QCOMPARE(sink.decrypted.size(), 1);
#endif
    }

    void aFailedSeedIsNotAnEmptySeed()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);

        QJsonObject failed;
        failed.insert(QStringLiteral("type"), QStringLiteral("activity_seed"));
        failed.insert(QStringLiteral("ok"), false);
        failed.insert(QStringLiteral("entries"), QJsonArray{});
        failed.insert(QStringLiteral("category"),
                      QStringLiteral("http_404_M_UNRECOGNIZED"));
        client.handleRustEventForTest(failed);
        QCOMPARE(sink.seedFailed, 1);
        QCOMPARE(sink.seedFailureCategories,
                 QStringList{ QStringLiteral("http_404_M_UNRECOGNIZED") });
        QVERIFY2(sink.seeds.isEmpty(), "a failed seed was reported as an empty one");

        QJsonObject entry;
        entry.insert(QStringLiteral("event_id"), QStringLiteral("$h"));
        entry.insert(QStringLiteral("room_id"), kRoom);
        entry.insert(QStringLiteral("msgtype"), QStringLiteral("m.image"));
        QJsonObject ok;
        ok.insert(QStringLiteral("type"), QStringLiteral("activity_seed"));
        ok.insert(QStringLiteral("ok"), true);
        ok.insert(QStringLiteral("entries"), QJsonArray{ entry });
        client.handleRustEventForTest(ok);
        QCOMPARE(sink.seeds.size(), 1);
        QCOMPARE(sink.seeds.first().first().toMap()
                     .value(QStringLiteral("msgtype")).toString(),
                 QStringLiteral("m.image"));
        QCOMPARE(sink.seedFailed, 1);
#endif
    }

    void aServerWithoutTheSeedEndpointIsNotAWarning()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        static QStringList seedWarnings;
        seedWarnings.clear();
        const QtMessageHandler previous = qInstallMessageHandler(
            [](QtMsgType type, const QMessageLogContext &, const QString &msg) {
                if (type == QtWarningMsg && msg.contains(QLatin1String("activity seed")))
                    seedWarnings << msg;
            });
        const auto restore = qScopeGuard([previous] { qInstallMessageHandler(previous); });
        const auto seed = [&client](bool ok, const QString &category) {
            QJsonObject event;
            event.insert(QStringLiteral("type"), QStringLiteral("activity_seed"));
            event.insert(QStringLiteral("ok"), ok);
            event.insert(QStringLiteral("entries"), QJsonArray{});
            event.insert(QStringLiteral("category"), category);
            client.handleRustEventForTest(event);
        };
        seed(true, QString());
        seed(false, QStringLiteral("http_404_M_UNRECOGNIZED"));
        QCOMPARE(seedWarnings, QStringList{});
        seed(true, QString());
        seed(false, QStringLiteral("timeout"));
        QCOMPARE(seedWarnings.size(), 1);
#endif
    }

    void anInviteAnsweredHereIsAnnouncedOnTheServersDone()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        const auto update = [&client](const QString &action, const QString &state) {
            QJsonObject event;
            event.insert(QStringLiteral("type"), QStringLiteral("invite_state_update"));
            event.insert(QStringLiteral("room_id"), kRoom);
            event.insert(QStringLiteral("action"), action);
            event.insert(QStringLiteral("state"), state);
            client.handleRustEventForTest(event);
        };
        update(QStringLiteral("reject"), QStringLiteral("pending"));
        update(QStringLiteral("reject"), QStringLiteral("failed"));
        QVERIFY(sink.invitesAnswered.isEmpty());
        update(QStringLiteral("reject"), QStringLiteral("done"));
        update(QStringLiteral("accept"), QStringLiteral("done"));
        QCOMPARE(sink.invitesAnswered.size(), 2);
        QCOMPARE(sink.invitesAnswered.at(0), qMakePair(kRoom, false));
        QCOMPARE(sink.invitesAnswered.at(1), qMakePair(kRoom, true));
#endif
    }

    void aReceiptReportsItsOwnOutcome()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);

        client.m_lastReceiptSent.insert(kRoom, QStringLiteral("$seen"));
        QJsonObject accepted;
        accepted.insert(QStringLiteral("type"), QStringLiteral("read_marker_advanced"));
        accepted.insert(QStringLiteral("room_id"), kRoom);
        client.handleRustEventForTest(accepted);
        QCOMPARE(sink.receiptsAccepted, QStringList{ QStringLiteral("$seen") });

        client.m_lastReceiptSent.insert(kRoom, QStringLiteral("$next"));
        QJsonObject failed;
        failed.insert(QStringLiteral("type"), QStringLiteral("room_action_error"));
        failed.insert(QStringLiteral("action"), QStringLiteral("read_receipt"));
        failed.insert(QStringLiteral("room_id"), kRoom);
        failed.insert(QStringLiteral("reason"), QStringLiteral("transport"));
        client.handleRustEventForTest(failed);
        QCOMPARE(sink.receiptsFailed, QStringList{ QStringLiteral("$next") });
        QVERIFY(!client.m_lastReceiptSent.contains(kRoom));

        client.sendReadReceipt(kRoom, QStringLiteral("$offline"));
        QCOMPARE(sink.receiptsFailed.size(), 1);
        QTRY_COMPARE(sink.receiptsFailed.size(), 2);
        QCOMPARE(sink.receiptsFailed.last(), QStringLiteral("$offline"));
#endif
    }

    void aCallAnnouncementCarriesItsTypeAndAddressees()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);

        QJsonObject notice;
        notice.insert(QStringLiteral("type"), QStringLiteral("call_rtc_notification"));
        notice.insert(QStringLiteral("room_id"), kRoom);
        notice.insert(QStringLiteral("event_id"), QStringLiteral("$call"));
        notice.insert(QStringLiteral("sender"), QStringLiteral("@bob:example.org"));
        notice.insert(QStringLiteral("notification_type"), QStringLiteral("ring"));
        notice.insert(QStringLiteral("mentions_user_ids"),
                      QJsonArray{ QStringLiteral("@me:example.org"),
                                  QStringLiteral("not-a-user-id") });
        notice.insert(QStringLiteral("mentions_room"), false);
        client.handleRustEventForTest(notice);
        QCOMPARE(sink.calls.size(), 1);
        QCOMPARE(sink.calls.first().notificationType, QStringLiteral("ring"));
        QCOMPARE(sink.calls.first().mentionUserIds,
                 QStringList{ QStringLiteral("@me:example.org") });
        QVERIFY(!sink.calls.first().mentionsRoom);
        QVERIFY(!sink.calls.first().mentionsMe);

        notice.insert(QStringLiteral("event_id"), QStringLiteral("$call-me"));
        notice.insert(QStringLiteral("mentions_user_ids"), QJsonArray{});
        notice.insert(QStringLiteral("mentions_me"), true);
        client.handleRustEventForTest(notice);
        QCOMPARE(sink.calls.size(), 2);
        QVERIFY(sink.calls.last().mentionsMe);
        QVERIFY(sink.calls.last().mentionUserIds.isEmpty());
        notice.remove(QStringLiteral("mentions_me"));

        notice.insert(QStringLiteral("event_id"), QStringLiteral("$call2"));
        notice.insert(QStringLiteral("notification_type"), QStringLiteral("RING!"));
        notice.insert(QStringLiteral("mentions_room"), true);
        client.handleRustEventForTest(notice);
        QCOMPARE(sink.calls.size(), 3);
        QVERIFY(sink.calls.last().notificationType.isEmpty());
        QVERIFY(sink.calls.last().mentionsRoom);
#endif
    }

    void aReactionCarriesWhetherItsTargetIsOurs()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);

        QJsonObject reaction;
        reaction.insert(QStringLiteral("type"), QStringLiteral("reaction_event"));
        reaction.insert(QStringLiteral("room_id"), kRoom);
        reaction.insert(QStringLiteral("event_id"), QStringLiteral("$like"));
        reaction.insert(QStringLiteral("target_event_id"), QStringLiteral("$old"));
        reaction.insert(QStringLiteral("sender"), QStringLiteral("@bob:example.org"));
        reaction.insert(QStringLiteral("key"), QStringLiteral("+1"));
        reaction.insert(QStringLiteral("timestamp_ms"), 1700000000000.0);
        reaction.insert(QStringLiteral("target_is_own"), true);
        reaction.insert(QStringLiteral("backlog"), true);
        client.handleRustEventForTest(reaction);
        QCOMPARE(sink.reactions.size(), 1);
        QVERIFY(sink.reactions.first().targetIsOwn);
        QVERIFY(sink.reactions.first().backlog);

        reaction.remove(QStringLiteral("target_is_own"));
        reaction.remove(QStringLiteral("backlog"));
        client.handleRustEventForTest(reaction);
        QVERIFY(!sink.reactions.last().targetIsOwn);
        QVERIFY(!sink.reactions.last().backlog);
#endif
    }

    void aHighlightNobodyWasToldAboutIsReportedOnce()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        listRoom(client, 0);
        QJsonObject done;
        done.insert(QStringLiteral("type"), QStringLiteral("initial_sync_done"));
        client.handleRustEventForTest(done);
        QVERIFY(client.initialSyncDone());

        listRoom(client, 1);
        QTRY_COMPARE_WITH_TIMEOUT(sink.highlightGaps.size(), 1, 5000);
        QCOMPARE(sink.highlightGaps.first().first, kRoom);
        QCOMPARE(sink.highlightGaps.first().second, 1);

        QJsonObject mention = message(QStringLiteral("$m"), QStringLiteral("@me"));
        mention.insert(QStringLiteral("push_notify"), true);
        mention.insert(QStringLiteral("push_highlight"), true);
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), mention));
        listRoom(client, 2);
        QTest::qWait(3000);
        QCOMPARE(sink.highlightGaps.size(), 1);
#endif
    }

    static void startLive(RustSdkMatrixClient &client, bool encrypted)
    {
        listRoom(client, 0, encrypted);
        QJsonObject done;
        done.insert(QStringLiteral("type"), QStringLiteral("initial_sync_done"));
        client.handleRustEventForTest(done);
        QVERIFY(client.initialSyncDone());
    }

    void anEncryptedRoomsUndeliveredHighlightMovesTheBadgeOnly()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        startLive(client, true);

        listRoom(client, 1, true);
        QCOMPARE(client.roomInfo(kRoom).highlightCount, 1);
        QTest::qWait(HighlightGapWaitMs);
        QVERIFY(sink.highlightGaps.isEmpty());
#endif
    }

    void anEncryptedRoomOfUnknownEncryptionFailsClosed()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        startLive(client, false);

        QJsonObject room = roomJson(kRoom, 1);
        room.insert(QStringLiteral("encryption_known"), false);
        QJsonObject snapshot;
        snapshot.insert(QStringLiteral("type"), QStringLiteral("room_snapshot"));
        snapshot.insert(QStringLiteral("rooms"), QJsonArray{ room });
        client.handleRustEventForTest(snapshot);
        QTest::qWait(HighlightGapWaitMs);
        QVERIFY(sink.highlightGaps.isEmpty());
#endif
    }

    void aDecryptedMentionInAnEncryptedRoomStillReachesTheNotificationPath()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        startLive(client, true);

        QJsonObject mention = message(QStringLiteral("$enc"), QStringLiteral("@me"));
        mention.insert(QStringLiteral("is_encrypted"), true);
        mention.insert(QStringLiteral("is_decrypted"), true);
        mention.insert(QStringLiteral("push_notify"), true);
        mention.insert(QStringLiteral("push_highlight"), true);
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), mention));
        listRoom(client, 1, true);
        const auto it = std::find_if(sink.appended.cbegin(), sink.appended.cend(),
                                     [](const TimelineEvent &e) {
                                         return e.eventId == QStringLiteral("$enc");
                                     });
        QVERIFY(it != sink.appended.cend());
        QVERIFY(it->pushHighlight);
        QVERIFY(!it->backlog);
        QTest::qWait(HighlightGapWaitMs);
        QVERIFY(sink.highlightGaps.isEmpty());
#endif
    }

    static QJsonObject fetched(QJsonObject event, bool highlight)
    {
        event.insert(QStringLiteral("fetched"), true);
        event.insert(QStringLiteral("backlog"), true);
        event.insert(QStringLiteral("push_notify"), highlight);
        event.insert(QStringLiteral("push_highlight"), highlight);
        return event;
    }

    static QJsonObject decryptedMention(const QString &eventId)
    {
        QJsonObject event = message(eventId, QStringLiteral("@me"));
        event.insert(QStringLiteral("is_encrypted"), true);
        event.insert(QStringLiteral("is_decrypted"), true);
        return event;
    }

    static QJsonObject roomEvent(const char *type)
    {
        QJsonObject event;
        event.insert(QStringLiteral("type"), QLatin1String(type));
        event.insert(QStringLiteral("room_id"), kRoom);
        return event;
    }

    static void fetch(RustSdkMatrixClient &client, const QString &eventId, bool highlight,
                      bool notify = false)
    {
        QJsonObject event = fetched(decryptedMention(eventId), highlight);
        if (notify)
            event.insert(QStringLiteral("push_notify"), true);
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), event));
    }

    void anEncryptedRoomsMissedMentionsCardOnceWhenTheFetchEnds()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        startLive(client, true);

        listRoom(client, 1, true);
        QTest::qWait(HighlightGapWaitMs);
        QVERIFY(sink.highlightGaps.isEmpty());

        fetch(client, QStringLiteral("$x"), true);
        fetch(client, QStringLiteral("$y"), true);
        QVERIFY(sink.highlightGaps.isEmpty());
        client.handleRustEventForTest(roomEvent("unread_fetch_done"));
        QCOMPARE(sink.highlightGaps.size(), 1);
        QCOMPARE(sink.highlightGaps.first().first, kRoom);
        QCOMPARE(sink.highlightGaps.first().second, 2);
#endif
    }

    void aLimitedSyncGapCardsOnceWithEveryAdmittedMention()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        startLive(client, true);

        client.handleRustEventForTest(roomEvent("room_gap"));
        for (int i = 0; i < 40; ++i)
            fetch(client, QStringLiteral("$g%1").arg(i), i == 3 || i == 35, true);
        QVERIFY(sink.highlightGaps.isEmpty());
        client.handleRustEventForTest(roomEvent("unread_fetch_done"));
        QCOMPARE(sink.highlightGaps.size(), 1);
        QCOMPARE(sink.highlightGaps.first().first, kRoom);
        QCOMPARE(sink.highlightGaps.first().second, 2);

        QCOMPARE(sink.observed.size(), 40);
        QVERIFY(sink.appended.isEmpty());
        for (const TimelineEvent &e : std::as_const(sink.observed)) {
            QVERIFY(e.backlog);
            QCOMPARE(e.pushHighlight,
                     e.eventId == QStringLiteral("$g3") || e.eventId == QStringLiteral("$g35"));
        }

        client.handleRustEventForTest(roomEvent("unread_fetch_done"));
        QCOMPARE(sink.highlightGaps.size(), 1);
        QCOMPARE(client.roomInfo(kRoom).highlightCount, 0);
#endif
    }

    void aGapThatHidNoMentionCardsNothing()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        startLive(client, true);

        client.handleRustEventForTest(roomEvent("room_gap"));
        for (int i = 0; i < 36; ++i)
            fetch(client, QStringLiteral("$g%1").arg(i), false);
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"),
                                               fetched(undecryptable(QStringLiteral("$utd")), true)));
        client.handleRustEventForTest(roomEvent("unread_fetch_done"));
        QVERIFY(sink.highlightGaps.isEmpty());
        QCOMPARE(sink.observed.size(), 37);
#endif
    }

    void aGapInADirectRoomWhereEveryMessageNotifiesCardsNothing()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        QJsonObject room = roomJson(kRoom, 0, true);
        room.insert(QStringLiteral("is_direct"), true);
        QJsonObject snapshot;
        snapshot.insert(QStringLiteral("type"), QStringLiteral("room_snapshot"));
        snapshot.insert(QStringLiteral("rooms"), QJsonArray{ room });
        client.handleRustEventForTest(snapshot);
        client.handleRustEventForTest(roomEvent("initial_sync_done"));
        QVERIFY(client.roomInfo(kRoom).isDirect);

        client.handleRustEventForTest(roomEvent("room_gap"));
        for (int i = 0; i < 36; ++i)
            fetch(client, QStringLiteral("$g%1").arg(i), false, true);
        client.handleRustEventForTest(roomEvent("unread_fetch_done"));
        QVERIFY(sink.highlightGaps.isEmpty());
        QCOMPARE(sink.observed.size(), 36);
        for (const TimelineEvent &e : std::as_const(sink.observed))
            QVERIFY(e.backlog);
#endif
    }

    void aMentionAlreadyNotifiedLiveIsNotCountedInTheGap()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        startLive(client, true);

        QJsonObject live = decryptedMention(QStringLiteral("$m"));
        live.insert(QStringLiteral("push_notify"), true);
        live.insert(QStringLiteral("push_highlight"), true);
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), live));

        client.handleRustEventForTest(roomEvent("room_gap"));
        fetch(client, QStringLiteral("$m"), true);
        fetch(client, QStringLiteral("$x"), true);
        client.handleRustEventForTest(roomEvent("unread_fetch_done"));
        QCOMPARE(sink.highlightGaps.size(), 1);
        QCOMPARE(sink.highlightGaps.first().second, 1);

        client.handleRustEventForTest(roomEvent("room_gap"));
        fetch(client, QStringLiteral("$x"), true);
        client.handleRustEventForTest(roomEvent("unread_fetch_done"));
        QCOMPARE(sink.highlightGaps.size(), 1);

        client.handleRustEventForTest(roomEvent("room_gap"));
        fetch(client, QStringLiteral("$x"), true);
        fetch(client, QStringLiteral("$z"), true);
        client.handleRustEventForTest(roomEvent("unread_fetch_done"));
        QCOMPARE(sink.highlightGaps.size(), 2);
        QCOMPARE(sink.highlightGaps.last().second, 1);
#endif
    }

    void aGapFoundAtStartupCardsOnceTheInitialSyncIsDone()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        listRoom(client, 0, true);
        QVERIFY(!client.initialSyncDone());

        client.handleRustEventForTest(roomEvent("room_gap"));
        fetch(client, QStringLiteral("$a"), true);
        fetch(client, QStringLiteral("$b"), false, true);
        fetch(client, QStringLiteral("$c"), true);
        client.handleRustEventForTest(roomEvent("unread_fetch_done"));
        QVERIFY(sink.highlightGaps.isEmpty());

        client.handleRustEventForTest(roomEvent("initial_sync_done"));
        QVERIFY(client.initialSyncDone());
        QCOMPARE(sink.highlightGaps.size(), 1);
        QCOMPARE(sink.highlightGaps.first().first, kRoom);
        QCOMPARE(sink.highlightGaps.first().second, 2);
#endif
    }

    void aFetchedMentionWithNoGapOrRiseBehindItCardsNothing()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        startLive(client, true);

        fetch(client, QStringLiteral("$x"), true);
        client.handleRustEventForTest(roomEvent("unread_fetch_done"));
        QVERIFY(sink.highlightGaps.isEmpty());
#endif
    }

    void anEncryptedRoomsEvidenceWindowCloses()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        startLive(client, true);

        listRoom(client, 1, true);
        QTest::qWait(HighlightGapWaitMs + 31000);
        fetch(client, QStringLiteral("$late"), true);
        client.handleRustEventForTest(roomEvent("unread_fetch_done"));
        QVERIFY(sink.highlightGaps.isEmpty());
        QCOMPARE(client.roomInfo(kRoom).highlightCount, 1);
#endif
    }

    void aPlainRoomRiseExplainedOnlyByARejectedEditIsNotReported()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        startLive(client, false);

        QJsonObject rejected;
        rejected.insert(QStringLiteral("type"), QStringLiteral("rejected_edit_highlight"));
        rejected.insert(QStringLiteral("room_id"), kRoom);
        client.handleRustEventForTest(rejected);
        listRoom(client, 1);
        QTest::qWait(HighlightGapWaitMs);
        QVERIFY(sink.highlightGaps.isEmpty());

        listRoom(client, 2);
        QTRY_COMPARE_WITH_TIMEOUT(sink.highlightGaps.size(), 1, 5000);
        QCOMPARE(sink.highlightGaps.first().second, 1);
#endif
    }

    void fetchedHistoryReachesActivityOnlyAndHidesNoLaterGap()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Sink sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        listRoom(client, 0);
        QJsonObject done;
        done.insert(QStringLiteral("type"), QStringLiteral("initial_sync_done"));
        client.handleRustEventForTest(done);

        listRoom(client, 1);
        QTRY_COMPARE_WITH_TIMEOUT(sink.highlightGaps.size(), 1, 5000);

        QJsonObject newest = message(QStringLiteral("$new"), QStringLiteral("newest"));
        newest.insert(QStringLiteral("timestamp_ms"), 1700000009000.0);
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), newest));
        const QString preview = client.roomInfo(kRoom).lastMessagePreview;
        QVERIFY(preview.contains(QStringLiteral("newest")));

        QJsonObject old = message(QStringLiteral("$old"), QStringLiteral("older mention"));
        old.insert(QStringLiteral("backlog"), true);
        old.insert(QStringLiteral("fetched"), true);
        old.insert(QStringLiteral("push_highlight"), true);
        client.handleRustEventForTest(envelope(QStringLiteral("timeline_event"), old));
        QVERIFY(std::any_of(sink.observed.cbegin(), sink.observed.cend(),
                            [](const TimelineEvent &e) { return e.eventId == QStringLiteral("$old"); }));
        QCOMPARE(client.roomInfo(kRoom).lastMessagePreview, preview);
        for (const TimelineEvent &e : client.timeline(kRoom))
            QVERIFY2(e.eventId != QStringLiteral("$old"), "fetched history entered the mirror");

        listRoom(client, 2);
        QTRY_COMPARE_WITH_TIMEOUT(sink.highlightGaps.size(), 2, 5000);
#endif
    }

    void roomPollsPokeFiresOnlyForNewEndedOrRedactedPolls()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        listRoom(client, 0);
        const auto poll = [](const QString &itemId, const QString &eventId) {
            QJsonObject itemJson = item(itemId, eventId,
                                        QStringLiteral("Favourite colour?"));
            itemJson.insert(QStringLiteral("msgtype"), QStringLiteral("poll"));
            itemJson.insert(QStringLiteral("poll_question"),
                            QStringLiteral("Favourite colour?"));
            itemJson.insert(QStringLiteral("poll_kind"),
                            QStringLiteral("disclosed"));
            itemJson.insert(QStringLiteral("poll_max_selections"), 1);
            itemJson.insert(QStringLiteral("poll_total_voters"), 3);
            itemJson.insert(QStringLiteral("poll_ended"), false);
            QJsonArray answers;
            QJsonObject a1;
            a1.insert(QStringLiteral("id"), QStringLiteral("a1"));
            a1.insert(QStringLiteral("text"), QStringLiteral("Blue"));
            a1.insert(QStringLiteral("count"), 2);
            a1.insert(QStringLiteral("by_me"), false);
            answers.append(a1);
            itemJson.insert(QStringLiteral("poll_answers"), answers);
            return itemJson;
        };
        openRoom(client, QJsonArray{ poll(QStringLiteral("ip"),
                                          QStringLiteral("$poll")) });

        QSignalSpy pokes(&client, &MatrixClient::roomPollsChanged);

        QJsonObject tally = poll(QStringLiteral("ip"),
                                 QStringLiteral("$poll"));
        tally.insert(QStringLiteral("poll_total_voters"), 4);
        client.handleRustEventForTest(diff(QStringLiteral("set"), 0, tally));
        QCOMPARE(pokes.size(), 0);

        client.handleRustEventForTest(diff(
            QStringLiteral("push_back"), -1,
            poll(QStringLiteral("ip2"), QStringLiteral("$poll2"))));
        QCOMPARE(pokes.size(), 1);
        QCOMPARE(pokes.last().at(0).toString(), kRoom);

        QJsonObject ended = tally;
        ended.insert(QStringLiteral("poll_ended"), true);
        client.handleRustEventForTest(diff(QStringLiteral("set"), 0, ended));
        QCOMPARE(pokes.size(), 2);
        QCOMPARE(pokes.last().at(0).toString(), kRoom);

        QJsonObject redacted = poll(QStringLiteral("ip2"),
                                    QStringLiteral("$poll2"));
        for (const QString &key : { QStringLiteral("poll_question"),
                                    QStringLiteral("poll_kind"),
                                    QStringLiteral("poll_max_selections"),
                                    QStringLiteral("poll_total_voters"),
                                    QStringLiteral("poll_ended"),
                                    QStringLiteral("poll_answers") })
            redacted.remove(key);
        redacted.insert(QStringLiteral("msgtype"),
                        QStringLiteral("redacted"));
        redacted.insert(QStringLiteral("redacted"), true);
        redacted.insert(QStringLiteral("body"), QStringLiteral(""));
        client.handleRustEventForTest(
            diff(QStringLiteral("set"), 1, redacted));
        QCOMPARE(pokes.size(), 3);
        QCOMPARE(pokes.last().at(0).toString(), kRoom);

        const auto hidden = [](const QString &itemId, const QString &eventId,
                               const QString &target) {
            QJsonObject hiddenItem = item(itemId, eventId, QString());
            hiddenItem.insert(QStringLiteral("msgtype"),
                              QStringLiteral("state"));
            hiddenItem.insert(QStringLiteral("state_kind"),
                              QStringLiteral("hidden_event"));
            hiddenItem.insert(QStringLiteral("state_sentence"),
                              QStringLiteral("unsupported_event"));
            hiddenItem.insert(QStringLiteral("state_target"), target);
            hiddenItem.insert(QStringLiteral("poll_relation"), true);
            return hiddenItem;
        };
        client.handleRustEventForTest(diff(
            QStringLiteral("push_back"), -1,
            hidden(QStringLiteral("ie"), QStringLiteral("$end"),
                   QStringLiteral("m.poll.end"))));
        QCOMPARE(pokes.size(), 4);
        QCOMPARE(pokes.last().at(0).toString(), kRoom);

        client.handleRustEventForTest(diff(
            QStringLiteral("push_back"), -1,
            hidden(QStringLiteral("ir"), QStringLiteral("$resp"),
                   QStringLiteral("m.poll.response"))));
        QCOMPARE(pokes.size(), 4);
#endif
    }
};

QTEST_MAIN(NotificationProducerTest)
#include "NotificationProducerTest.moc"
