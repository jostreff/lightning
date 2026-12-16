
#include "app/SettingsManager.h"
#include "matrix/EventPreview.h"
#include "matrix/TimelineEvent.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QTimeZone>
#include <QtTest>

#ifdef ENABLE_RUST_SDK_BACKEND
#include "matrix/RustSdkMatrixClient.h"
#endif

class SyncMessageRowTest : public QObject
{
    Q_OBJECT

#ifdef ENABLE_RUST_SDK_BACKEND
private:
    static QJsonObject syncedMessage(const QString &msgtype,
                                     const QString &body,
                                     const QString &mediaFilename,
                                     const QString &eventId,
                                     bool mediaSpoiler = false)
    {
        QJsonObject event;
        event.insert(QStringLiteral("event_id"), eventId);
        event.insert(QStringLiteral("sender"), QStringLiteral("@a:example.org"));
        event.insert(QStringLiteral("body"), body);
        event.insert(QStringLiteral("media_filename"), mediaFilename);
        event.insert(QStringLiteral("media_spoiler"), mediaSpoiler);
        event.insert(QStringLiteral("msgtype"), msgtype);
        event.insert(QStringLiteral("timestamp_ms"), 1700000000000.0);
        event.insert(QStringLiteral("is_encrypted"), false);
        event.insert(QStringLiteral("is_decrypted"), false);
        event.insert(QStringLiteral("undecryptable"), false);
        event.insert(QStringLiteral("mentions_me"), false);
        event.insert(QStringLiteral("mentions_room"), false);
        event.insert(QStringLiteral("thread_root_id"), QString());
        event.insert(QStringLiteral("decrypted"), false);

        QJsonObject out;
        out.insert(QStringLiteral("type"), QStringLiteral("timeline_event"));
        out.insert(QStringLiteral("room_id"), QStringLiteral("!r:example.org"));
        out.insert(QStringLiteral("event"), event);
        return out;
    }

    struct Appended {
        QList<TimelineEvent> rows;
    };

    static void watch(RustSdkMatrixClient &client, Appended &sink)
    {
        QObject::connect(&client, &MatrixClient::eventAppended,
                         [&sink](const QString &, const TimelineEvent &row) {
                             sink.rows.append(row);
                         });
    }

    static TimelineEvent rowFor(RustSdkMatrixClient &client,
                                Appended &sink,
                                const QString &msgtype,
                                const QString &body,
                                const QString &mediaFilename,
                                const QString &eventId,
                                bool mediaSpoiler = false)
    {
        sink.rows.clear();
        client.handleRustEventForTest(
            syncedMessage(msgtype, body, mediaFilename, eventId, mediaSpoiler));
        if (sink.rows.isEmpty()) {
            QTest::qFail(qPrintable(QStringLiteral(
                             "no row was appended for msgtype %1").arg(msgtype)),
                         __FILE__, __LINE__);
            return {};
        }
        return sink.rows.constLast();
    }

    static QList<QPair<QString, TimelineEvent::Type>> mediaCases()
    {
        return {
            { QStringLiteral("image"), TimelineEvent::Image },
            { QStringLiteral("video"), TimelineEvent::Video },
            { QStringLiteral("audio"), TimelineEvent::Audio },
            { QStringLiteral("file"), TimelineEvent::File },
            { QStringLiteral("location"), TimelineEvent::Location },
        };
    }
#endif

private slots:
    void aMediaRowKeepsItsKindThroughTheBridge()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Appended sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);

        int n = 0;
        for (const auto &[msgtype, expected] : mediaCases()) {
            const bool carriesAFile = expected != TimelineEvent::Location;
            const TimelineEvent row =
                rowFor(client, sink, msgtype,
                       QStringLiteral("Big Ben, London"),
                       carriesAFile ? QStringLiteral("cat.png") : QString(),
                       QStringLiteral("$media%1").arg(++n));
            QVERIFY2(row.type == expected,
                     qPrintable(QStringLiteral("msgtype %1 became type %2")
                                    .arg(msgtype)
                                    .arg(int(row.type))));
        }
#endif
    }

    void everyNewRowKindStillProducesAPreviewLine()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Appended sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);

        struct Case {
            QString msgtype;
            QString body;
            QString filename;
        };
        const QList<Case> cases{
            { QStringLiteral("image"), QStringLiteral("cat.png"),
              QStringLiteral("cat.png") },
            { QStringLiteral("video"), QStringLiteral("clip.mp4"),
              QStringLiteral("clip.mp4") },
            { QStringLiteral("audio"), QStringLiteral("song.ogg"),
              QStringLiteral("song.ogg") },
            { QStringLiteral("file"), QStringLiteral("here you go"),
              QStringLiteral("report.pdf") },
            { QStringLiteral("location"), QStringLiteral("Big Ben, London"),
              QString() },
        };

        int n = 0;
        for (const Case &c : cases) {
            const TimelineEvent row =
                rowFor(client, sink, c.msgtype, c.body, c.filename,
                       QStringLiteral("$preview%1").arg(++n));
            const QString summary = matrix::preview::oneLineSummary(row);
            QVERIFY2(!summary.isEmpty(),
                     qPrintable(QStringLiteral("%1 produced an empty preview")
                                    .arg(c.msgtype)));
        }

        const TimelineEvent file =
            rowFor(client, sink, QStringLiteral("file"),
                   QStringLiteral("here you go"),
                   QStringLiteral("report.pdf"), QStringLiteral("$f1"));
        QCOMPARE(matrix::preview::oneLineSummary(file),
                 QStringLiteral("here you go"));

        const TimelineEvent plainFile =
            rowFor(client, sink, QStringLiteral("file"),
                   QStringLiteral("report.pdf"),
                   QStringLiteral("report.pdf"), QStringLiteral("$f2"));
        QVERIFY(matrix::preview::oneLineSummary(plainFile).contains(
            QStringLiteral("report.pdf")));

        const QString longName = QString(300, QLatin1Char('a'))
            + QStringLiteral(".pdf");
        const TimelineEvent longFile =
            rowFor(client, sink, QStringLiteral("file"), longName, longName,
                   QStringLiteral("$f3"));
        QCOMPARE(matrix::preview::oneLineSummary(longFile),
                 QStringLiteral("File: ") + QString(119, QLatin1Char('a'))
                     + QChar(0x2026));

        const TimelineEvent spoilerFile =
            rowFor(client, sink, QStringLiteral("file"),
                   QStringLiteral("hidden caption"),
                   QStringLiteral("report.pdf"), QStringLiteral("$f4"), true);
        QCOMPARE(matrix::preview::oneLineSummary(spoilerFile),
                 QStringLiteral("File"));

        const TimelineEvent spoilerImage =
            rowFor(client, sink, QStringLiteral("image"),
                   QStringLiteral("hidden caption"),
                   QStringLiteral("photo.png"), QStringLiteral("$f5"), true);
        QCOMPARE(matrix::preview::oneLineSummary(spoilerImage),
                 QStringLiteral("Image"));

        const TimelineEvent place =
            rowFor(client, sink, QStringLiteral("location"),
                   QStringLiteral("Big Ben, London"), QString(),
                   QStringLiteral("$l1"));
        QCOMPARE(matrix::preview::oneLineSummary(place),
                 QStringLiteral("Big Ben, London"));
        QCOMPARE(place.body, QStringLiteral("Big Ben, London"));
#endif
    }

    void textLikeRowsAreUnchanged()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Appended sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);

        const TimelineEvent text =
            rowFor(client, sink, QStringLiteral("text"),
                   QStringLiteral("hello"), QString(), QStringLiteral("$t1"));
        QCOMPARE(text.type, TimelineEvent::TextMessage);
        QCOMPARE(text.body, QStringLiteral("hello"));

        const TimelineEvent notice =
            rowFor(client, sink, QStringLiteral("notice"),
                   QStringLiteral("beep"), QString(), QStringLiteral("$t2"));
        QCOMPARE(notice.type, TimelineEvent::Notice);

        const TimelineEvent emote =
            rowFor(client, sink, QStringLiteral("emote"),
                   QStringLiteral("waves"), QString(), QStringLiteral("$t3"));
        QCOMPARE(emote.type, TimelineEvent::Emote);
#endif
    }

    void anUnknownKindIsStillAPlainMessageOnThisPath()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Appended sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);

        const TimelineEvent row =
            rowFor(client, sink, QStringLiteral("com.example.custom"),
                   QStringLiteral("fallback text"), QString(),
                   QStringLiteral("$u1"));
        QCOMPARE(row.type, TimelineEvent::TextMessage);
        QCOMPARE(row.body, QStringLiteral("fallback text"));
#endif
    }

    void theEncryptedKindMapsToANoticeOnItsOwn()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Appended sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);

        const TimelineEvent row =
            rowFor(client, sink, QStringLiteral("encrypted"),
                   QStringLiteral("placeholder words"), QString(),
                   QStringLiteral("$e0"));
        QCOMPARE(row.type, TimelineEvent::Notice);
        QVERIFY(!row.undecryptable);
#endif
    }

    void anUndecryptableEventStillReadsAsAPlaceholderNotice()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Appended sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);

        QJsonObject out = syncedMessage(QStringLiteral("encrypted"), QString(),
                                        QString(), QStringLiteral("$e1"));
        QJsonObject event = out.value(QStringLiteral("event")).toObject();
        event.insert(QStringLiteral("is_encrypted"), true);
        event.insert(QStringLiteral("undecryptable"), true);
        event.insert(QStringLiteral("error_kind"), QStringLiteral("no_key"));
        out.insert(QStringLiteral("event"), event);
        client.handleRustEventForTest(out);

        QCOMPARE(sink.rows.size(), 1);
        const TimelineEvent row = sink.rows.constFirst();
        QCOMPARE(row.type, TimelineEvent::Notice);
        QVERIFY(row.undecryptable);
        QVERIFY(!row.body.isEmpty());
#endif
    }

    void aSyncedMessageCarriesItsPushVerdict()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Appended sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);

        const auto sendWith = [&](const QString &eventId,
                                  const QJsonObject &verdict) {
            QJsonObject out = syncedMessage(QStringLiteral("text"),
                                            QStringLiteral("hello"), QString(),
                                            eventId);
            QJsonObject event = out.value(QStringLiteral("event")).toObject();
            for (auto it = verdict.constBegin(); it != verdict.constEnd(); ++it)
                event.insert(it.key(), it.value());
            out.insert(QStringLiteral("event"), event);
            sink.rows.clear();
            client.handleRustEventForTest(out);
        };

        sendWith(QStringLiteral("$pv1"),
                 QJsonObject{{QStringLiteral("push_notify"), false},
                             {QStringLiteral("push_highlight"), false}});
        QCOMPARE(sink.rows.size(), 1);
        QVERIFY2(sink.rows.constFirst().pushVerdict
                     == TimelineEvent::PushVerdict::Quiet,
                 "a quiet verdict was lost on the unopened-room path");

        sendWith(QStringLiteral("$pv2"),
                 QJsonObject{{QStringLiteral("push_notify"), true},
                             {QStringLiteral("push_highlight"), true}});
        QCOMPARE(sink.rows.size(), 1);
        QVERIFY(sink.rows.constFirst().pushVerdict
                == TimelineEvent::PushVerdict::Notify);
        QVERIFY(sink.rows.constFirst().pushHighlight);

        sendWith(QStringLiteral("$pv3"), QJsonObject{});
        QCOMPARE(sink.rows.size(), 1);
        QVERIFY(sink.rows.constFirst().pushVerdict
                == TimelineEvent::PushVerdict::Unknown);
#endif
    }

    void anEditIsNotANewMessage()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Appended sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);

        const QString room = QStringLiteral("!r:example.org");
        QJsonObject listed;
        listed.insert(QStringLiteral("id"), room);
        listed.insert(QStringLiteral("name"), QStringLiteral("r"));
        QJsonObject snapshot;
        snapshot.insert(QStringLiteral("type"), QStringLiteral("room_snapshot"));
        snapshot.insert(QStringLiteral("rooms"), QJsonArray{ listed });
        client.handleRustEventForTest(snapshot);
        QCOMPARE(client.roomInfo(room).id, room);

        rowFor(client, sink, QStringLiteral("text"), QStringLiteral("hello"),
               QString(), QStringLiteral("$original"));
        QCOMPARE(client.roomInfo(room).lastMessagePreview, QStringLiteral("hello"));
        const QDateTime activity = client.roomInfo(room).lastActivity;
        QCOMPARE(client.timeline(room).size(), 1);

        QJsonObject out = syncedMessage(QStringLiteral("text"),
                                        QStringLiteral("* hello again"),
                                        QString(), QStringLiteral("$edit"));
        QJsonObject edit = out.value(QStringLiteral("event")).toObject();
        edit.insert(QStringLiteral("replaces_event_id"), QStringLiteral("$original"));
        edit.insert(QStringLiteral("timestamp_ms"), 1700000060000.0);
        out.insert(QStringLiteral("event"), edit);
        sink.rows.clear();
        client.handleRustEventForTest(out);

        QCOMPARE(sink.rows.size(), 1);
        QCOMPARE(client.roomInfo(room).lastMessagePreview, QStringLiteral("hello"));
        QCOMPARE(client.roomInfo(room).lastActivity, activity);
        QCOMPARE(client.timeline(room).size(), 0);

        client.m_timelineTrackers[room].request(room);
        edit.insert(QStringLiteral("event_id"), QStringLiteral("$edit2"));
        out.insert(QStringLiteral("event"), edit);
        client.handleRustEventForTest(out);
        QCOMPARE(client.roomInfo(room).lastMessagePreview, QStringLiteral("hello"));
        QCOMPARE(client.roomInfo(room).lastActivity, activity);
        client.handleRustEventForTest(syncedMessage(
            QStringLiteral("text"), QStringLiteral("fresh"), QString(),
            QStringLiteral("$fresh")));
        QCOMPARE(client.roomInfo(room).lastMessagePreview, QStringLiteral("fresh"));
#endif
    }

    void anIgnoreChangeBlanksOnlyTheRefreshedRoomsUntilTheBackfillRefillsThem()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        const QString touched = QStringLiteral("!touched:example.org");
        const QString other = QStringLiteral("!other:example.org");
        QJsonArray rooms;
        for (const QString &id : { touched, other }) {
            QJsonObject listed;
            listed.insert(QStringLiteral("id"), id);
            listed.insert(QStringLiteral("name"), id);
            listed.insert(QStringLiteral("last_message_preview"), QStringLiteral("from bob"));
            listed.insert(QStringLiteral("last_activity_ms"), 1700000000000.0);
            rooms.append(listed);
        }
        QJsonObject snapshot;
        snapshot.insert(QStringLiteral("type"), QStringLiteral("room_snapshot"));
        snapshot.insert(QStringLiteral("rooms"), rooms);
        client.handleRustEventForTest(snapshot);
        QCOMPARE(client.roomInfo(touched).lastMessagePreview, QStringLiteral("from bob"));

        QJsonObject changed;
        changed.insert(QStringLiteral("type"), QStringLiteral("ignored_users_changed"));
        changed.insert(QStringLiteral("users"), QJsonArray{ QStringLiteral("@bob:example.org") });
        changed.insert(QStringLiteral("previews_refreshed_rooms"), QJsonArray{ touched });
        client.handleRustEventForTest(changed);
        QVERIFY2(client.roomInfo(touched).lastMessagePreview.isEmpty(),
                 "an ignored user's text stayed on a refreshed room");
        QCOMPARE(client.roomInfo(other).lastMessagePreview, QStringLiteral("from bob"));
        QCOMPARE(client.roomInfo(touched).lastActivity,
                 QDateTime::fromMSecsSinceEpoch(1700000000000, QTimeZone::UTC));

        QJsonObject backfill;
        backfill.insert(QStringLiteral("type"), QStringLiteral("room_preview_backfill"));
        backfill.insert(QStringLiteral("room_id"), touched);
        backfill.insert(QStringLiteral("preview"), QStringLiteral("from alice"));
        backfill.insert(QStringLiteral("last_activity_ms"), 1690000000000.0);
        client.handleRustEventForTest(backfill);
        QCOMPARE(client.roomInfo(touched).lastMessagePreview, QStringLiteral("from alice"));
#endif
    }

    void aPreviewOnlyEventFromAnIgnoredSenderDoesNotRefillThePreview()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Appended sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        const QString room = QStringLiteral("!r:example.org");
        QJsonObject listed;
        listed.insert(QStringLiteral("id"), room);
        listed.insert(QStringLiteral("name"), QStringLiteral("r"));
        listed.insert(QStringLiteral("last_message_preview"), QStringLiteral("from bob"));
        listed.insert(QStringLiteral("last_activity_ms"), 1700000000000.0);
        QJsonObject snapshot;
        snapshot.insert(QStringLiteral("type"), QStringLiteral("room_snapshot"));
        snapshot.insert(QStringLiteral("rooms"), QJsonArray{ listed });
        client.handleRustEventForTest(snapshot);

        QJsonObject changed;
        changed.insert(QStringLiteral("type"), QStringLiteral("ignored_users_changed"));
        changed.insert(QStringLiteral("users"), QJsonArray{ QStringLiteral("@bob:example.org") });
        changed.insert(QStringLiteral("previews_refreshed_rooms"), QJsonArray{ room });
        client.handleRustEventForTest(changed);
        QVERIFY(client.roomInfo(room).lastMessagePreview.isEmpty());

        client.m_timelineTrackers[room].request(room);
        const auto countInTimeline = [&client, &room](const QString &id) {
            int n = 0;
            for (const auto &row : client.timeline(room)) {
                if (row.eventId == id)
                    ++n;
            }
            return n;
        };
        QJsonObject fromBob = syncedMessage(QStringLiteral("text"),
                                            QStringLiteral("bob again"), QString(),
                                            QStringLiteral("$bob-ignored"));
        QJsonObject bobEvent = fromBob.value(QStringLiteral("event")).toObject();
        bobEvent.insert(QStringLiteral("sender"), QStringLiteral("@bob:example.org"));
        fromBob.insert(QStringLiteral("event"), bobEvent);
        client.handleRustEventForTest(fromBob);
        QCOMPARE(sink.rows.size(), 1);
        QCOMPARE(sink.rows.first().eventId, QStringLiteral("$bob-ignored"));
        QCOMPARE(sink.rows.first().body, QStringLiteral("bob again"));
        QCOMPARE(countInTimeline(QStringLiteral("$bob-ignored")), 1);
        QVERIFY2(client.roomInfo(room).lastMessagePreview.isEmpty(),
                 "an ignored sender refilled the preview on the PreviewOnly path");

        sink.rows.clear();
        client.handleRustEventForTest(syncedMessage(QStringLiteral("text"),
                                                     QStringLiteral("from alice"), QString(),
                                                     QStringLiteral("$alice-preview")));
        QCOMPARE(sink.rows.size(), 1);
        QCOMPARE(sink.rows.first().eventId, QStringLiteral("$alice-preview"));
        QCOMPARE(countInTimeline(QStringLiteral("$bob-ignored")), 1);
        QCOMPARE(countInTimeline(QStringLiteral("$alice-preview")), 1);
        QCOMPARE(client.roomInfo(room).lastMessagePreview, QStringLiteral("from alice"));
#endif
    }

    void aMirrorEventFromAnIgnoredSenderDoesNotRefillThePreview()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Appended sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        const QString room = QStringLiteral("!r:example.org");
        QJsonObject listed;
        listed.insert(QStringLiteral("id"), room);
        listed.insert(QStringLiteral("name"), QStringLiteral("r"));
        listed.insert(QStringLiteral("last_message_preview"), QStringLiteral("from bob"));
        listed.insert(QStringLiteral("last_activity_ms"), 1700000000000.0);
        QJsonObject snapshot;
        snapshot.insert(QStringLiteral("type"), QStringLiteral("room_snapshot"));
        snapshot.insert(QStringLiteral("rooms"), QJsonArray{ listed });
        client.handleRustEventForTest(snapshot);

        QJsonObject changed;
        changed.insert(QStringLiteral("type"), QStringLiteral("ignored_users_changed"));
        changed.insert(QStringLiteral("users"), QJsonArray{ QStringLiteral("@bob:example.org") });
        changed.insert(QStringLiteral("previews_refreshed_rooms"), QJsonArray{ room });
        client.handleRustEventForTest(changed);
        QVERIFY(client.roomInfo(room).lastMessagePreview.isEmpty());

        QJsonObject fromBob = syncedMessage(QStringLiteral("text"),
                                            QStringLiteral("bob again"), QString(),
                                            QStringLiteral("$bob-mirror"));
        QJsonObject bobEvent = fromBob.value(QStringLiteral("event")).toObject();
        bobEvent.insert(QStringLiteral("sender"), QStringLiteral("@bob:example.org"));
        fromBob.insert(QStringLiteral("event"), bobEvent);
        client.handleRustEventForTest(fromBob);
        QCOMPARE(sink.rows.size(), 1);
        QVERIFY2(client.roomInfo(room).lastMessagePreview.isEmpty(),
                 "an ignored sender refilled the preview on the mirror path");

        client.handleRustEventForTest(syncedMessage(QStringLiteral("text"),
                                                    QStringLiteral("from alice"), QString(),
                                                    QStringLiteral("$alice-mirror")));
        QCOMPARE(client.roomInfo(room).lastMessagePreview, QStringLiteral("from alice"));
#endif
    }

    void aFetchedEventFromAnIgnoredSenderDoesNotRefillThePreview()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Appended sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        const QString room = QStringLiteral("!r:example.org");
        QJsonObject listed;
        listed.insert(QStringLiteral("id"), room);
        listed.insert(QStringLiteral("name"), QStringLiteral("r"));
        listed.insert(QStringLiteral("last_message_preview"), QStringLiteral("from bob"));
        listed.insert(QStringLiteral("last_activity_ms"), 1700000000000.0);
        QJsonObject snapshot;
        snapshot.insert(QStringLiteral("type"), QStringLiteral("room_snapshot"));
        snapshot.insert(QStringLiteral("rooms"), QJsonArray{ listed });
        client.handleRustEventForTest(snapshot);

        QJsonObject changed;
        changed.insert(QStringLiteral("type"), QStringLiteral("ignored_users_changed"));
        changed.insert(QStringLiteral("users"), QJsonArray{ QStringLiteral("@bob:example.org") });
        changed.insert(QStringLiteral("previews_refreshed_rooms"), QJsonArray{ room });
        client.handleRustEventForTest(changed);
        QVERIFY(client.roomInfo(room).lastMessagePreview.isEmpty());

        const auto fetchedFrom = [&client](const QString &sender, const QString &body,
                                           const QString &eventId, double timestampMs) {
            QJsonObject out = syncedMessage(QStringLiteral("text"), body, QString(), eventId);
            QJsonObject event = out.value(QStringLiteral("event")).toObject();
            event.insert(QStringLiteral("sender"), sender);
            event.insert(QStringLiteral("fetched"), true);
            event.insert(QStringLiteral("timestamp_ms"), timestampMs);
            out.insert(QStringLiteral("event"), event);
            client.handleRustEventForTest(out);
        };
        fetchedFrom(QStringLiteral("@bob:example.org"), QStringLiteral("bob fetched"),
                    QStringLiteral("$bob-fetched"), 1700000060000.0);
        QVERIFY2(client.roomInfo(room).lastMessagePreview.isEmpty(),
                 "an ignored sender refilled the preview on the fetched path");
        QCOMPARE(client.roomInfo(room).lastActivity,
                 QDateTime::fromMSecsSinceEpoch(1700000060000, QTimeZone::UTC));

        fetchedFrom(QStringLiteral("@a:example.org"), QStringLiteral("alice fetched"),
                    QStringLiteral("$alice-fetched"), 1700000120000.0);
        QCOMPARE(client.roomInfo(room).lastMessagePreview, QStringLiteral("alice fetched"));
#endif
    }

    void anIgnoredUsersListSeedsThePreviewGuard()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Appended sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        const QString room = QStringLiteral("!r:example.org");
        QJsonObject listed;
        listed.insert(QStringLiteral("id"), room);
        listed.insert(QStringLiteral("name"), QStringLiteral("r"));
        listed.insert(QStringLiteral("last_activity_ms"), 1700000000000.0);
        QJsonObject snapshot;
        snapshot.insert(QStringLiteral("type"), QStringLiteral("room_snapshot"));
        snapshot.insert(QStringLiteral("rooms"), QJsonArray{ listed });
        client.handleRustEventForTest(snapshot);
        QVERIFY(client.roomInfo(room).lastMessagePreview.isEmpty());

        const auto listEvent = [&client](bool ok, const QJsonArray &users) {
            QJsonObject listedUsers;
            listedUsers.insert(QStringLiteral("type"), QStringLiteral("ignored_users_list"));
            listedUsers.insert(QStringLiteral("ok"), ok);
            listedUsers.insert(QStringLiteral("users"), users);
            client.handleRustEventForTest(listedUsers);
        };
        listEvent(true, QJsonArray{ QStringLiteral("@bob:example.org") });

        client.m_timelineTrackers[room].request(room);
        const auto previewOnlyFrom = [&client](const QString &sender,
                                               const QString &body,
                                               const QString &eventId) {
            QJsonObject out = syncedMessage(QStringLiteral("text"), body, QString(), eventId);
            QJsonObject event = out.value(QStringLiteral("event")).toObject();
            event.insert(QStringLiteral("sender"), sender);
            out.insert(QStringLiteral("event"), event);
            client.handleRustEventForTest(out);
        };
        previewOnlyFrom(QStringLiteral("@bob:example.org"), QStringLiteral("bob again"),
                        QStringLiteral("$bob-listed"));
        QVERIFY2(client.roomInfo(room).lastMessagePreview.isEmpty(),
                 "a list-seeded ignored sender refilled the preview");

        previewOnlyFrom(QStringLiteral("@a:example.org"), QStringLiteral("from alice"),
                        QStringLiteral("$alice-listed"));
        QCOMPARE(client.roomInfo(room).lastMessagePreview, QStringLiteral("from alice"));

        listEvent(false, QJsonArray());
        previewOnlyFrom(QStringLiteral("@bob:example.org"), QStringLiteral("bob again"),
                        QStringLiteral("$bob-after-failed-list"));
        QVERIFY2(client.roomInfo(room).lastMessagePreview
                     == QStringLiteral("from alice"),
                 "a failed list answer changed the ignored-sender guard");
#endif
    }

    void aRedeliveredEditIsForwardedOnce()
    {
#ifndef ENABLE_RUST_SDK_BACKEND
        QSKIP("needs the Rust backend");
#else
        Appended sink;
        SettingsManager settings;
        RustSdkMatrixClient client(&settings);
        watch(client, sink);
        const QString room = QStringLiteral("!r:example.org");

        rowFor(client, sink, QStringLiteral("text"), QStringLiteral("hello"),
               QString(), QStringLiteral("$original"));
        const auto editOf = [&](const QString &eventId, bool undecryptable) {
            QJsonObject out = syncedMessage(
                undecryptable ? QStringLiteral("encrypted") : QStringLiteral("text"),
                undecryptable ? QString() : QStringLiteral("* hello again"),
                QString(), eventId);
            QJsonObject edit = out.value(QStringLiteral("event")).toObject();
            edit.insert(QStringLiteral("replaces_event_id"), QStringLiteral("$original"));
            if (undecryptable) {
                edit.insert(QStringLiteral("is_encrypted"), true);
                edit.insert(QStringLiteral("undecryptable"), true);
                edit.insert(QStringLiteral("error_kind"), QStringLiteral("no_key"));
            }
            out.insert(QStringLiteral("event"), edit);
            return out;
        };

        int checked = 0;
        for (const bool undecryptable : { false, true }) {
            const QString id = undecryptable ? QStringLiteral("$utd-edit")
                                             : QStringLiteral("$edit");
            sink.rows.clear();
            client.handleRustEventForTest(editOf(id, undecryptable));
            QCOMPARE(sink.rows.size(), 1);
            client.handleRustEventForTest(editOf(id, undecryptable));
            QVERIFY2(sink.rows.size() == 1,
                     qPrintable(QStringLiteral("%1 was forwarded %2 times")
                                    .arg(id).arg(sink.rows.size())));
            QCOMPARE(client.timeline(room).size(), 0);
            ++checked;
        }
        QCOMPARE(checked, 2);

        sink.rows.clear();
        client.handleRustEventForTest(editOf(QStringLiteral("$edit-next"), false));
        QCOMPARE(sink.rows.size(), 1);
#endif
    }
};

QTEST_MAIN(SyncMessageRowTest)
#include "SyncMessageRowTest.moc"
