#include "matrix/PreviewToken.h"
#include "matrix/RustTimelineIngest.h"

#include <QSet>

#include "matrix/EventPreview.h"
#include "matrix/PresentableName.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QLoggingCategory>
#include <QMutex>
#include <QMutexLocker>
#include <QTimeZone>

#include <algorithm>

// Receipt-movement diagnostics (off by default). Logs counts only, never
// user ids, bodies or event content, to tell a legitimate receipt move from
// one the SDK never delivered.
Q_LOGGING_CATEGORY(lcReceiptDiag, "matrix.receipts", QtWarningMsg)
Q_LOGGING_CATEGORY(lcSendError, "matrix.rust.send", QtInfoMsg)

namespace matrix::rust_timeline {

namespace {

constexpr int kMaxGalleryItems = 32;

QDateTime timestampFromMs(qint64 ms)
{
    if (ms <= 0)
        return {};
    return QDateTime::fromMSecsSinceEpoch(ms, QTimeZone::UTC);
}

// Untrusted display names, already capped at 255 code points in Rust; bound
// them here too since this is a pure translator over arbitrary JSON. Counted
// in code points so a cut never splits a surrogate pair, and so a
// bridge-bounded name is never truncated twice.
QString boundedCodePoints(const QString &name, int maxCodePoints)
{
    qsizetype units = 0;
    int points = 0;
    while (units < name.size() && points < maxCodePoints) {
        const bool pair = name.at(units).isHighSurrogate()
            && units + 1 < name.size()
            && name.at(units + 1).isLowSurrogate();
        units += pair ? 2 : 1;
        ++points;
    }
    return units >= name.size() ? name : name.left(units);
}

QString boundedProfileName(const QString &name)
{
    return boundedCodePoints(name, 255);
}

QString boundedFilename(const QString &name)
{
    // Format characters (bidi overrides) are dropped so a chip, card or saved
    // name cannot show a spoofed extension; the body is left alone.
    return boundedCodePoints(
        matrix::presentable_name::withoutFormatCharacters(name), 255);
}

QString boundedMimetype(const QString &mime)
{
    return boundedCodePoints(mime, 127);
}

bool isRemoteEvent(const TimelineEvent &e)
{
    return !e.isLocalEcho && !e.isVirtual() && !e.eventId.isEmpty();
}

int rowOfRemoteEvent(const QList<TimelineEvent> &mirror, const QString &eventId)
{
    if (eventId.isEmpty())
        return -1;
    for (int row = 0; row < mirror.size(); ++row) {
        const TimelineEvent &candidate = mirror.at(row);
        if (!candidate.isLocalEcho && !candidate.isVirtual()
            && candidate.eventId == eventId)
            return row;
    }
    return -1;
}

int rowOfAnyEvent(const QList<TimelineEvent> &mirror, const QString &eventId)
{
    if (eventId.isEmpty())
        return -1;
    for (int row = 0; row < mirror.size(); ++row) {
        if (mirror.at(row).eventId == eventId)
            return row;
    }
    return -1;
}

// Folds a diff item into the row already mirrored for its event.
bool foldIntoMirror(QList<TimelineEvent> &mirror, const TimelineEvent &item,
                    int *changedIndex)
{
    if (item.eventId.isEmpty())
        return false;
    const int remoteAt = rowOfRemoteEvent(mirror, item.eventId);
    if (remoteAt >= 0) {
        if (!item.isLocalEcho)
            mirror[remoteAt] = item;
        *changedIndex = remoteAt;
        return true;
    }
    const int anyAt = rowOfAnyEvent(mirror, item.eventId);
    if (anyAt < 0)
        return false;
    if (!item.isLocalEcho)
        mirror[anyAt] = item;
    *changedIndex = anyAt;
    return true;
}

bool replaceEchoForSyncEvent(QList<TimelineEvent> &mirror,
                             const TimelineEvent &event, int *index)
{
    if (!event.eventId.isEmpty()) {
        const int anyAt = rowOfAnyEvent(mirror, event.eventId);
        if (anyAt >= 0) {
            mirror[anyAt] = event;
            *index = anyAt;
            return true;
        }
    }
    if (event.sender.isEmpty())
        return false;
    for (int row = 0; row < mirror.size(); ++row) {
        const TimelineEvent &candidate = mirror.at(row);
        if (candidate.isLocalEcho
            && candidate.status == TimelineEvent::Sending
            && candidate.sender == event.sender
            && candidate.body == event.body) {
            mirror[row] = event;
            *index = row;
            return true;
        }
    }
    return false;
}

int insertionRowBeforeTrailingVirtuals(const QList<TimelineEvent> &mirror)
{
    int pos = mirror.size();
    while (pos > 0 && mirror.at(pos - 1).isVirtual())
        --pos;
    return pos;
}

bool isLiveRemoteInsert(const QList<TimelineEvent> &mirror, int index)
{
    if (!isRemoteEvent(mirror.at(index)))
        return false;
    for (int row = index + 1; row < mirror.size(); ++row) {
        const TimelineEvent &after = mirror.at(row);
        if (!after.isLocalEcho && !after.isVirtual())
            return false;
    }
    for (int row = 0; row < index; ++row) {
        if (isRemoteEvent(mirror.at(row)))
            return true;
    }
    return false;
}

}

TimelineEvent::Type rowTypeForMsgtype(const QString &msgtype)
{
    if (msgtype == QLatin1String("notice"))
        return TimelineEvent::Notice;
    if (msgtype == QLatin1String("emote"))
        return TimelineEvent::Emote;
    if (msgtype == QLatin1String("image"))
        return TimelineEvent::Image;
    if (msgtype == QLatin1String("file"))
        return TimelineEvent::File;
    if (msgtype == QLatin1String("video"))
        return TimelineEvent::Video;
    if (msgtype == QLatin1String("audio"))
        return TimelineEvent::Audio;
    if (msgtype == QLatin1String("sticker"))
        return TimelineEvent::Sticker;
    if (msgtype == QLatin1String("poll"))
        return TimelineEvent::Poll;
    if (msgtype == QLatin1String("state"))
        return TimelineEvent::StateChange;
    if (msgtype == QLatin1String("call"))
        return TimelineEvent::CallEvent;
    if (msgtype == QLatin1String("location"))
        return TimelineEvent::Location;
    if (msgtype == QLatin1String("text"))
        return TimelineEvent::TextMessage;
    if (msgtype == QLatin1String("encrypted") || msgtype == QLatin1String("redacted"))
        return TimelineEvent::Notice;
    return TimelineEvent::Unknown;
}

void readPushVerdict(const QJsonObject &payload, TimelineEvent &event)
{
    const QJsonValue notify = payload.value(QStringLiteral("push_notify"));
    if (!notify.isBool())
        return;
    event.pushVerdict = notify.toBool() ? TimelineEvent::PushVerdict::Notify
                                        : TimelineEvent::PushVerdict::Quiet;
    event.pushHighlight =
        payload.value(QStringLiteral("push_highlight")).toBool(false);
    event.pushSound = payload.value(QStringLiteral("push_sound")).toBool(false);
}

TimelineEvent syncEventFromPayload(const QJsonObject &obj, const QString &roomId)
{
    TimelineEvent e;
    e.eventId = obj.value(QStringLiteral("event_id")).toString();
    e.roomId = roomId;
    e.sender = obj.value(QStringLiteral("sender")).toString();
    e.body = obj.value(QStringLiteral("body")).toString();
    e.formattedBody = obj.value(QStringLiteral("formatted_body")).toString();
    e.timestamp = timestampFromMs(static_cast<qint64>(
        obj.value(QStringLiteral("timestamp_ms")).toDouble(0)));
    if (!e.timestamp.isValid())
        e.timestamp = QDateTime::currentDateTimeUtc();
    const TimelineEvent::Type type =
        rowTypeForMsgtype(obj.value(QStringLiteral("msgtype")).toString());
    e.type = type == TimelineEvent::Unknown ? TimelineEvent::TextMessage : type;
    const QString rawFilename =
        obj.value(QStringLiteral("media_filename")).toString();
    e.mediaFilename = boundedFilename(rawFilename);
    if (e.mediaFilename.size() != rawFilename.size()
        && e.body.trimmed().compare(rawFilename.trimmed(), Qt::CaseInsensitive) == 0)
        e.body = e.mediaFilename;
    e.mediaSpoiler = obj.value(QStringLiteral("media_spoiler")).toBool(false);
    if (e.mediaSpoiler)
        e.mediaSpoilerReason =
            obj.value(QStringLiteral("media_spoiler_reason")).toString();
    e.mediaIsVoice = obj.value(QStringLiteral("media_voice")).toBool(false);
    if (e.type == TimelineEvent::Poll)
        e.pollQuestion = obj.value(QStringLiteral("poll_question")).toString();
    e.status = TimelineEvent::Sent;

    e.undecryptable = obj.value(QStringLiteral("undecryptable")).toBool(false);
    e.isDecrypted = obj.value(QStringLiteral("is_decrypted"))
                        .toBool(obj.value(QStringLiteral("decrypted")).toBool(false));
    e.isEncrypted = obj.value(QStringLiteral("is_encrypted"))
                        .toBool(e.undecryptable || e.isDecrypted);
    e.errorKind = obj.value(QStringLiteral("error_kind")).toString();

    e.mentionsMe = obj.value(QStringLiteral("mentions_me")).toBool(false);
    e.mentionsRoom = obj.value(QStringLiteral("mentions_room")).toBool(false);
    e.roomMentionHighlighted =
        obj.value(QStringLiteral("room_mention_highlight")).toBool(false);
    readPushVerdict(obj, e);
    e.threadRootId = obj.value(QStringLiteral("thread_root_id")).toString();
    e.replyToEventId = obj.value(QStringLiteral("in_reply_to")).toString();
    e.backlog = obj.value(QStringLiteral("backlog")).toBool(false);

    e.replacesEventId = obj.value(QStringLiteral("replaces_event_id")).toString();
    e.isEdit = !e.replacesEventId.isEmpty();
    if (e.isEdit) {
        const auto newBody = obj.value(QStringLiteral("new_body"));
        e.editNewBodyAvailable = newBody.isString();
        e.editNewBody = newBody.toString();
    }
    return e;
}

SyncRoute syncRouteFor(bool roomHasLiveTimeline, const TimelineEvent &event)
{
    const bool threadedReply = !event.threadRootId.isEmpty()
        && event.threadRootId != event.eventId;
    if (roomHasLiveTimeline) {
        return threadedReply && !event.isEdit ? SyncRoute::ObserveOnly
                                              : SyncRoute::PreviewOnly;
    }
    if (threadedReply || event.isEdit || event.type == TimelineEvent::Poll)
        return SyncRoute::AppendUnmirrored;
    return SyncRoute::MirrorAndAppend;
}

// Re-ingest must not repeat it, but a rebuilt wedge after restart must log again.
void noteSendFailureForLog(const QString &roomId, const TimelineEvent &e)
{
    if (e.status != TimelineEvent::Failed)
        return;
    static const QSet<QString> kFixed = {
        QStringLiteral("network"),
        QStringLiteral("rejected"),
        QStringLiteral("room_gone"),
        QStringLiteral("cross_signing_missing"),
        QStringLiteral("own_session_unverified"),
        QStringLiteral("verified_identity_changed"),
        QStringLiteral("verified_user_unsigned_device"),
        QStringLiteral("cross_verification_required"),
        QStringLiteral("unsupported_encryption"),
        QStringLiteral("unknown"),
    };
    const QString category = kFixed.contains(e.sendErrorCategory)
        ? e.sendErrorCategory
        : QStringLiteral("unknown");
    const QString key = roomId + QLatin1Char('\x1f')
        + (e.transactionId.isEmpty() ? e.itemId : e.transactionId)
        + QLatin1Char('\x1f') + category;
    static QSet<QString> logged;
    static QMutex mutex;
    bool first = false;
    {
        QMutexLocker locker(&mutex);
        first = !logged.contains(key);
        if (first)
            logged.insert(key);
    }
    if (first)
        qCInfo(lcSendError) << QStringLiteral("send_error category=%1").arg(category);
}

TimelineEvent eventFromItemJson(const QJsonObject &item, const QString &roomId)
{
    TimelineEvent e;
    e.roomId = roomId;
    e.itemId = item.value(QStringLiteral("item_id")).toString();

    const QString kind = item.value(QStringLiteral("kind")).toString();
    if (kind == QLatin1String("date_divider")) {
        e.type = TimelineEvent::DateDivider;
        e.timestamp = timestampFromMs(static_cast<qint64>(
            item.value(QStringLiteral("timestamp_ms")).toDouble(0)));
        e.eventId.clear();
        return e;
    }
    if (kind == QLatin1String("read_marker")) {
        e.type = TimelineEvent::ReadMarker;
        return e;
    }
    if (kind == QLatin1String("timeline_start")) {
        e.type = TimelineEvent::TimelineStart;
        return e;
    }

    e.eventId = item.value(QStringLiteral("event_id")).toString();
    e.transactionId = item.value(QStringLiteral("transaction_id")).toString();
    e.sender = item.value(QStringLiteral("sender")).toString();
    e.senderDisplayName =
        item.value(QStringLiteral("sender_display_name")).toString().trimmed();
    e.senderAvatarUrl =
        item.value(QStringLiteral("sender_avatar_url")).toString();
    e.body = item.value(QStringLiteral("body")).toString();
    e.formattedBody = item.value(QStringLiteral("formatted_body")).toString();
    e.stateKind = item.value(QStringLiteral("state_kind")).toString();
    {
        const QString sentence =
            item.value(QStringLiteral("state_sentence")).toString();
        if (matrix::preview::isStateSentence(sentence))
            e.stateSentence = sentence;
    }
    e.membershipChange =
        item.value(QStringLiteral("membership_change")).toString();
    e.stateTarget = item.value(QStringLiteral("state_target")).toString();
    e.pollRelation = item.value(QStringLiteral("poll_relation")).toBool(false);
    e.profileNameChange =
        item.value(QStringLiteral("profile_name_change")).toString();
    e.profileNameOld = boundedProfileName(
        item.value(QStringLiteral("profile_name_old")).toString());
    e.profileNameNew = boundedProfileName(
        item.value(QStringLiteral("profile_name_new")).toString());
    e.profileAvatarChanged =
        item.value(QStringLiteral("profile_avatar_changed")).toBool(false);
    const QString callKind = item.value(QStringLiteral("call_kind")).toString();
    if (callKind == QLatin1String("invite")
        || callKind == QLatin1String("notification"))
        e.callEventKind = callKind;
    e.callIsVideo = item.value(QStringLiteral("call_video")).toBool(false);
    e.callDeclinedCount = std::max(
        0, item.value(QStringLiteral("call_declined_count")).toInt(0));
    e.timestamp = timestampFromMs(static_cast<qint64>(
        item.value(QStringLiteral("timestamp_ms")).toDouble(0)));
    if (!e.timestamp.isValid())
        e.timestamp = QDateTime::currentDateTimeUtc();
    e.type = rowTypeForMsgtype(item.value(QStringLiteral("msgtype")).toString());
    e.cardKind = item.value(QStringLiteral("card_kind")).toString();

    e.edited = item.value(QStringLiteral("edited")).toBool(false);
    e.replacementEventId =
        item.value(QStringLiteral("replacement_event_id")).toString();
    e.redacted = item.value(QStringLiteral("redacted")).toBool(false);
    e.isEncrypted = item.value(QStringLiteral("is_encrypted")).toBool(false);
    e.isDecrypted = item.value(QStringLiteral("is_decrypted")).toBool(false);
    e.undecryptable = item.value(QStringLiteral("undecryptable")).toBool(false);
    e.errorKind = item.value(QStringLiteral("error_kind")).toString();
    e.isLocalEcho = item.value(QStringLiteral("is_local_echo")).toBool(false);

    const QString sendState = item.value(QStringLiteral("send_state")).toString();
    if (sendState == QLatin1String("sending"))
        e.status = TimelineEvent::Sending;
    else if (sendState == QLatin1String("failed"))
        e.status = TimelineEvent::Failed;
    else
        e.status = TimelineEvent::Sent;
    e.sendErrorCategory = item.value(QStringLiteral("send_error")).toString();
    e.sendErrorUsers.clear();
    for (const QJsonValue &user :
         item.value(QStringLiteral("send_error_users")).toArray()) {
        if (user.isString() && !user.toString().isEmpty())
            e.sendErrorUsers.append(user.toString());
    }
    noteSendFailureForLog(roomId, e);
    e.uploadedBytes = static_cast<qint64>(
        item.value(QStringLiteral("send_upload_current")).toDouble(0));
    e.uploadTotalBytes = static_cast<qint64>(
        item.value(QStringLiteral("send_upload_total")).toDouble(0));

    e.replyToEventId = item.value(QStringLiteral("reply_to_event_id")).toString();
    e.replyToSender = item.value(QStringLiteral("reply_to_sender")).toString();
    e.replyToSenderId =
        item.value(QStringLiteral("reply_to_sender_id")).toString();
    const QString rawReplyPreview =
        item.value(QStringLiteral("reply_to_preview")).toString();
    e.replyToPreview =
        rawReplyPreview.isEmpty()
            ? rawReplyPreview
            : matrix::preview::normalizePreviewText(
                  rawReplyPreview, matrix::preview::kReplyPreviewMaxChars);
    e.replyToMediaKey =
        item.value(QStringLiteral("reply_to_media_key")).toString();
    static const QStringList kReplyKinds = {
        QStringLiteral("text"),     QStringLiteral("notice"),
        QStringLiteral("emote"),    QStringLiteral("image"),
        QStringLiteral("gif"),      QStringLiteral("video"),
        QStringLiteral("audio"),    QStringLiteral("file"),
        QStringLiteral("sticker"),  QStringLiteral("poll"),
        QStringLiteral("redacted"), QStringLiteral("encrypted"),
    };
    const QString replyKind = item.value(QStringLiteral("reply_to_kind")).toString();
    if (kReplyKinds.contains(replyKind))
        e.replyToKind = replyKind;
    e.replyToCount = std::clamp(
        item.value(QStringLiteral("reply_to_count")).toInt(0), 0,
        kMaxGalleryItems);
    e.threadRootId = item.value(QStringLiteral("thread_root_id")).toString();

    e.isThreadRoot = item.value(QStringLiteral("is_thread_root")).toBool(false);
    e.threadReplyCount = item.contains(QStringLiteral("thread_reply_count"))
        ? item.value(QStringLiteral("thread_reply_count")).toInt(-1)
        : -1;
    const QString rawThreadPreview =
        item.value(QStringLiteral("thread_latest_preview")).toString();
    e.threadLatestPreview = rawThreadPreview.isEmpty()
        ? rawThreadPreview
        : matrix::preview::normalizePreviewText(rawThreadPreview);
    e.threadLatestKind =
        item.value(QStringLiteral("thread_latest_kind")).toString();
    e.threadLatestSender =
        item.value(QStringLiteral("thread_latest_sender")).toString();
    e.threadLatestSenderDisplayName =
        item.value(QStringLiteral("thread_latest_sender_display_name")).toString().trimmed();
    e.threadLatestSenderAvatarUrl =
        item.value(QStringLiteral("thread_latest_sender_avatar_url")).toString();
    const auto latestTs = static_cast<qint64>(
        item.value(QStringLiteral("thread_latest_timestamp_ms")).toDouble(0));
    if (latestTs > 0)
        e.threadLatestTimestamp =
            QDateTime::fromMSecsSinceEpoch(latestTs, Qt::UTC);
    e.threadUnread = item.value(QStringLiteral("thread_unread")).toBool(false);
    e.mentionsMe = item.value(QStringLiteral("mentions_me")).toBool(false);
    e.mentionsRoom = item.value(QStringLiteral("mentions_room")).toBool(false);
    e.roomMentionHighlighted =
        item.value(QStringLiteral("room_mention_highlight")).toBool(false);
    readPushVerdict(item, e);
    e.backlog = item.value(QStringLiteral("backlog")).toBool(false);

    e.mediaMxcUrl = item.value(QStringLiteral("media_mxc")).toString();
    e.mediaMimetype =
        boundedMimetype(item.value(QStringLiteral("media_mimetype")).toString());
    const QString rawFilename =
        item.value(QStringLiteral("media_filename")).toString();
    e.mediaFilename = boundedFilename(rawFilename);
    // A body equal to the name must stay equal to the bounded name, or the
    // delegate would show it as a caption (mediaCaptionBody).
    if (e.mediaFilename.size() != rawFilename.size()
        && e.body.trimmed().compare(rawFilename.trimmed(), Qt::CaseInsensitive) == 0)
        e.body = e.mediaFilename;
    e.mediaSize = static_cast<qint64>(
        item.value(QStringLiteral("media_size")).toDouble(0));
    e.mediaWidth = item.value(QStringLiteral("media_width")).toInt(0);
    e.mediaHeight = item.value(QStringLiteral("media_height")).toInt(0);
    e.mediaDurationMs = static_cast<qint64>(
        item.value(QStringLiteral("media_duration_ms")).toDouble(0));
    e.mediaIsVoice = item.value(QStringLiteral("media_voice")).toBool(false);
    const QJsonArray waveform =
        item.value(QStringLiteral("media_waveform")).toArray();
    for (const auto &value : waveform) {
        const int amp = value.toInt(-1);
        if (amp >= 0 && amp <= 100 && e.mediaWaveform.size() < 96)
            e.mediaWaveform.append(amp);
    }

    e.mediaKey = item.value(QStringLiteral("media_key")).toString();
    e.mediaSourceAvailable =
        item.value(QStringLiteral("media_source_available")).toBool(false);
    e.mediaThumbAvailable =
        item.value(QStringLiteral("media_thumb_available")).toBool(false);
    e.mediaSpoiler = item.value(QStringLiteral("media_spoiler")).toBool(false);
    if (e.mediaSpoiler)
        e.mediaSpoilerReason =
            item.value(QStringLiteral("media_spoiler_reason")).toString();
    const QJsonArray galleryItems =
        item.value(QStringLiteral("gallery_items")).toArray();
    for (const auto &value : galleryItems) {
        if (e.galleryItems.size() >= kMaxGalleryItems)
            break;
        const QJsonObject obj = value.toObject();
        GalleryItem g;
        g.mediaKey = obj.value(QStringLiteral("media_key")).toString();
        g.kind = obj.value(QStringLiteral("kind")).toString();
        if (g.mediaKey.isEmpty()
            || !(g.kind == QLatin1String("image")
                 || g.kind == QLatin1String("video")
                 || g.kind == QLatin1String("audio")
                 || g.kind == QLatin1String("file")))
            continue;
        g.filename = boundedFilename(obj.value(QStringLiteral("filename")).toString());
        g.mimetype = boundedMimetype(obj.value(QStringLiteral("mimetype")).toString());
        g.size = std::max<qint64>(0, static_cast<qint64>(
            obj.value(QStringLiteral("size")).toDouble(0)));
        g.width = std::max(0, obj.value(QStringLiteral("width")).toInt(0));
        g.height = std::max(0, obj.value(QStringLiteral("height")).toInt(0));
        g.durationMs = std::max<qint64>(0, static_cast<qint64>(
            obj.value(QStringLiteral("duration_ms")).toDouble(0)));
        g.thumbAvailable =
            obj.value(QStringLiteral("thumb_available")).toBool(false);
        e.galleryItems.append(g);
    }
    if (e.galleryItems.size() < 2)
        e.galleryItems.clear();
    e.senderNameAmbiguous =
        item.value(QStringLiteral("sender_name_ambiguous")).toBool(false);

    const QJsonArray reactions = item.value(QStringLiteral("reactions")).toArray();
    for (const auto &value : reactions) {
        const QJsonObject obj = value.toObject();
        Reaction r;
        r.key = obj.value(QStringLiteral("key")).toString();
        r.count = obj.value(QStringLiteral("count")).toInt(0);
        r.byMe = obj.value(QStringLiteral("by_me")).toBool(false);
        constexpr int kMaxReactionSenders = 16;
        const QJsonArray senders = obj.value(QStringLiteral("senders")).toArray();
        r.senders.reserve(std::min<int>(senders.size(), kMaxReactionSenders));
        for (const auto &sender : senders) {
            if (r.senders.size() >= kMaxReactionSenders)
                break;
            const QString userId = sender.toString();
            if (!userId.isEmpty())
                r.senders.append(userId);
        }
        if (!r.key.isEmpty() && r.count > 0)
            e.reactions.append(r);
    }

    const QJsonArray readBy = item.value(QStringLiteral("read_by")).toArray();
    for (const auto &value : readBy) {
        const QJsonObject obj = value.toObject();
        ReadReceipt receipt;
        receipt.userId = obj.value(QStringLiteral("user_id")).toString();
        receipt.tsMs = static_cast<qint64>(
            obj.value(QStringLiteral("ts")).toDouble(0));
        if (!receipt.userId.isEmpty())
            e.readBy.append(receipt);
    }
    e.readByTotal = qMax(item.value(QStringLiteral("read_by_total")).toInt(0),
                         static_cast<int>(e.readBy.size()));

    if (e.type == TimelineEvent::Location) {
        const bool hasLat = item.contains(QStringLiteral("locationLat"));
        const bool hasLon = item.contains(QStringLiteral("locationLon"));
        e.locationHasPoint = hasLat && hasLon;
        if (e.locationHasPoint) {
            e.locationLat = item.value(QStringLiteral("locationLat")).toDouble();
            e.locationLon = item.value(QStringLiteral("locationLon")).toDouble();
        }
        e.locationUncertaintyM =
            item.value(QStringLiteral("locationUncertaintyM")).toDouble(0.0);
        e.locationDescription =
            item.value(QStringLiteral("locationDescription")).toString();
        e.locationAsset = item.value(QStringLiteral("locationAsset")).toString();
        e.locationLive =
            item.value(QStringLiteral("locationLive")).toBool(false);
        e.locationLiveActive =
            item.value(QStringLiteral("locationLiveActive")).toBool(false);
        e.locationTs = static_cast<qint64>(
            item.value(QStringLiteral("locationTs")).toDouble(0));
        e.locationLiveUntil = static_cast<qint64>(
            item.value(QStringLiteral("locationLiveUntil")).toDouble(0));
    }

    if (e.type == TimelineEvent::Poll) {
        e.pollQuestion = item.value(QStringLiteral("poll_question")).toString();
        e.pollKind = item.value(QStringLiteral("poll_kind")).toString();
        e.pollMaxSelections =
            item.value(QStringLiteral("poll_max_selections")).toInt(1);
        e.pollTotalVoters =
            item.value(QStringLiteral("poll_total_voters")).toInt(0);
        e.pollEnded = item.value(QStringLiteral("poll_ended")).toBool(false);
        const QJsonArray answers =
            item.value(QStringLiteral("poll_answers")).toArray();
        for (const auto &value : answers) {
            const QJsonObject obj = value.toObject();
            PollAnswer answer;
            answer.id = obj.value(QStringLiteral("id")).toString();
            answer.text = obj.value(QStringLiteral("text")).toString();
            answer.count = obj.value(QStringLiteral("count")).toInt(0);
            answer.byMe = obj.value(QStringLiteral("by_me")).toBool(false);
            if (!answer.id.isEmpty())
                e.pollAnswers.append(answer);
        }
    }

    if (e.undecryptable && e.body.isEmpty()) {
        e.body = QCoreApplication::translate("RustTimeline",
                                             "[unable to decrypt yet]");
        e.type = TimelineEvent::Notice;
    }

    return e;
}

QList<TimelineEvent> eventsFromItemArray(const QJsonArray &items,
                                         const QString &roomId)
{
    QList<TimelineEvent> out;
    out.reserve(items.size());
    for (const auto &value : items)
        out.append(eventFromItemJson(value.toObject(), roomId));

    QSet<QString> seenRemote;
    out.removeIf([&seenRemote](const TimelineEvent &e) {
        if (e.isLocalEcho || e.eventId.isEmpty() || e.isVirtual())
            return false;
        if (seenRemote.contains(e.eventId))
            return true;
        seenRemote.insert(e.eventId);
        return false;
    });
    QSet<QString> remoteIds;
    for (const auto &e : std::as_const(out)) {
        if (!e.isLocalEcho && !e.eventId.isEmpty())
            remoteIds.insert(e.eventId);
    }
    if (!remoteIds.isEmpty()) {
        out.removeIf([&remoteIds](const TimelineEvent &e) {
            return e.isLocalEcho && !e.eventId.isEmpty()
                   && remoteIds.contains(e.eventId);
        });
    }
    return out;
}

namespace {

SyncAppendResult insertSyncEvent(QList<TimelineEvent> &mirror,
                                 const TimelineEvent &event, int *index)
{
    const int pos = insertionRowBeforeTrailingVirtuals(mirror);
    *index = pos;
    if (pos == mirror.size()) {
        mirror.append(event);
        return SyncAppendResult::Appended;
    }
    mirror.insert(pos, event);
    return SyncAppendResult::Inserted;
}

} // namespace

SyncAppendResult appendSyncEvent(QList<TimelineEvent> &mirror,
                                 const TimelineEvent &event, int *index)
{
    int fallback = -1;
    if (!index)
        index = &fallback;
    if (!event.eventId.isEmpty()) {
        const int remoteAt = rowOfRemoteEvent(mirror, event.eventId);
        if (remoteAt >= 0) {
            *index = remoteAt;
            return SyncAppendResult::Duplicate;
        }
    }
    if (replaceEchoForSyncEvent(mirror, event, index))
        return SyncAppendResult::ReplacedEcho;
    return insertSyncEvent(mirror, event, index);
}

SyncAppendResult appendSyncEventAtTail(QList<TimelineEvent> &mirror,
                                       const TimelineEvent &event, int *index)
{
    int fallback = -1;
    if (!index)
        index = &fallback;
    if (!event.eventId.isEmpty()) {
        const int remoteAt = rowOfRemoteEvent(mirror, event.eventId);
        if (remoteAt >= 0) {
            *index = remoteAt;
            return SyncAppendResult::Duplicate;
        }
    }
    if (replaceEchoForSyncEvent(mirror, event, index))
        return SyncAppendResult::ReplacedEcho;
    for (const auto &row : std::as_const(mirror)) {
        if (!row.isLocalEcho && !row.isVirtual() && row.timestamp.isValid()
            && event.timestamp.isValid() && event.timestamp < row.timestamp) {
            *index = -1;
            return SyncAppendResult::SkippedOld;
        }
    }
    return insertSyncEvent(mirror, event, index);
}

bool shouldEmitEventEdited(const DiffOutcome &outcome)
{
    return outcome.kind == DiffOutcome::Changed && outcome.sourceEdit
        && !outcome.becameRedacted && !outcome.becameDecrypted;
}

namespace {
QString pollKey(const TimelineEvent &event)
{
    return !event.eventId.isEmpty() ? event.eventId : event.itemId;
}
}

QHash<QString, PollFlags> pollFlagsOf(const QList<TimelineEvent> &events)
{
    QHash<QString, PollFlags> flags;
    for (const TimelineEvent &event : events) {
        if (event.type != TimelineEvent::Poll)
            continue;
        const QString key = pollKey(event);
        if (!key.isEmpty())
            flags.insert(key, PollFlags{ event.pollEnded, event.redacted });
    }
    return flags;
}

bool pollDiffChangesRoomPolls(const QHash<QString, PollFlags> &before,
                              const QList<TimelineEvent> &items)
{
    for (const TimelineEvent &item : items) {
        const QString key = pollKey(item);
        const auto it = before.constFind(key);
        // A redacted poll serializes as a Notice, not a Poll row.
        if (it != before.cend() && item.redacted && !it->redacted)
            return true;
        if (item.pollRelation
            && (item.stateTarget == QLatin1String("m.poll.end")
                || item.stateTarget
                       == QLatin1String("org.matrix.msc3381.poll.end")))
            return true;
        if (item.type != TimelineEvent::Poll)
            continue;
        if (it == before.cend() || key.isEmpty())
            return true;
        if (item.pollEnded && !it->ended)
            return true;
    }
    return false;
}

DiffOutcome applyTimelineDiff(QList<TimelineEvent> &mirror,
                              const QJsonObject &diff,
                              const QString &roomId)
{
    DiffOutcome out;
    const QString op = diff.value(QStringLiteral("op")).toString();

    const auto singleItem = [&]() -> TimelineEvent {
        return eventFromItemJson(diff.value(QStringLiteral("item")).toObject(),
                                 roomId);
    };

    if (op == QLatin1String("append")) {
        const QJsonArray items = diff.value(QStringLiteral("items")).toArray();
        const QList<TimelineEvent> incoming = eventsFromItemArray(items, roomId);
        for (const auto &item : std::as_const(incoming)) {
            int at = -1;
            if (foldIntoMirror(mirror, item, &at))
                out.foldedChanges.append({ at, mirror.at(at) });
            else
                out.items.append(item);
        }
        mirror.append(out.items);
        out.kind = DiffOutcome::Appended;
        return out;
    }
    if (op == QLatin1String("push_back")) {
        if (!diff.contains(QStringLiteral("item")))
            return out;
        TimelineEvent item = singleItem();
        int changed = -1;
        if (foldIntoMirror(mirror, item, &changed)) {
            out.kind = DiffOutcome::Changed;
            out.index = changed;
            out.items.append(mirror.at(changed));
            return out;
        }
        out.items.append(item);
        mirror.append(out.items.first());
        out.kind = DiffOutcome::Appended;
        return out;
    }
    if (op == QLatin1String("push_front")) {
        if (!diff.contains(QStringLiteral("item")))
            return out;
        TimelineEvent item = singleItem();
        int changed = -1;
        if (foldIntoMirror(mirror, item, &changed)) {
            out.kind = DiffOutcome::Changed;
            out.index = changed;
            out.items.append(mirror.at(changed));
            return out;
        }
        out.items.append(item);
        mirror.prepend(out.items.first());
        out.kind = DiffOutcome::Prepended;
        return out;
    }
    if (op == QLatin1String("insert")) {
        const int index = diff.value(QStringLiteral("index")).toInt(-1);
        if (index < 0 || index > mirror.size()
            || !diff.contains(QStringLiteral("item")))
            return out;
        {
            TimelineEvent item = singleItem();
            int existing = rowOfRemoteEvent(mirror, item.eventId);
            if (existing < 0)
                existing = rowOfAnyEvent(mirror, item.eventId);
            if (existing >= 0) {
                TimelineEvent settled = item.isLocalEcho ? mirror.at(existing) : item;
                if (existing == index) {
                    mirror[existing] = settled;
                    out.kind = DiffOutcome::Changed;
                    out.index = existing;
                    out.items.append(settled);
                    return out;
                }
                mirror.removeAt(existing);
                mirror.insert(qMin(index, mirror.size()), settled);
                out.kind = DiffOutcome::Reset;
                out.items = mirror;
                return out;
            }
        }
        out.items.append(singleItem());
        mirror.insert(index, out.items.first());
        out.kind = DiffOutcome::Inserted;
        out.index = index;
        out.liveRemoteInsert = isLiveRemoteInsert(mirror, index)
            || (diff.value(QStringLiteral("live_append")).toBool(false)
                && isRemoteEvent(mirror.at(index)));
        return out;
    }
    if (op == QLatin1String("set")) {
        const int index = diff.value(QStringLiteral("index")).toInt(-1);
        if (index < 0 || index >= mirror.size()
            || !diff.contains(QStringLiteral("item")))
            return out;
        out.items.append(singleItem());
        if (Q_UNLIKELY(lcReceiptDiag().isDebugEnabled())) {
            const int before = mirror.at(index).readBy.size();
            const int after = out.items.first().readBy.size();
            if (before != after) {
                qCDebug(lcReceiptDiag)
                    << "set moved receipts index=" << index
                    << "before=" << before << "after=" << after
                    << "totalBefore=" << mirror.at(index).readByTotal
                    << "totalAfter=" << out.items.first().readByTotal;
            }
        }
        {
            const TimelineEvent &previous = mirror.at(index);
            const TimelineEvent &next = out.items.first();
            const bool sameEvent = !next.eventId.isEmpty()
                && previous.eventId == next.eventId;
            out.becameDecrypted = sameEvent && previous.undecryptable
                && !next.undecryptable && !next.redacted;
            out.becameRedacted = sameEvent && !previous.redacted && next.redacted;
            out.sourceEdit = sameEvent
                && (previous.body != next.body
                    || previous.formattedBody != next.formattedBody
                    || previous.mediaKey != next.mediaKey
                    || previous.type != next.type);
        }
        if (!out.items.first().eventId.isEmpty() && !out.items.first().isLocalEcho) {
            int existing = rowOfRemoteEvent(mirror, out.items.first().eventId);
            if (existing < 0)
                existing = rowOfAnyEvent(mirror, out.items.first().eventId);
            if (existing >= 0 && existing != index) {
                const TimelineEvent next = out.items.first();
                mirror[existing] = next;
                mirror.removeAt(index);
                out.kind = DiffOutcome::Removed;
                out.index = index;
                out.foldedChanges.append(
                    { existing > index ? existing - 1 : existing, next });
                return out;
            }
        }
        mirror[index] = out.items.first();
        out.kind = DiffOutcome::Changed;
        out.index = index;
        return out;
    }
    if (op == QLatin1String("remove")) {
        const int index = diff.value(QStringLiteral("index")).toInt(-1);
        if (index < 0 || index >= mirror.size())
            return out;
        mirror.removeAt(index);
        out.kind = DiffOutcome::Removed;
        out.index = index;
        return out;
    }
    if (op == QLatin1String("pop_front")) {
        if (mirror.isEmpty())
            return out;
        mirror.removeFirst();
        out.kind = DiffOutcome::Removed;
        out.index = 0;
        return out;
    }
    if (op == QLatin1String("pop_back")) {
        if (mirror.isEmpty())
            return out;
        out.index = mirror.size() - 1;
        mirror.removeLast();
        out.kind = DiffOutcome::Removed;
        return out;
    }
    if (op == QLatin1String("clear")) {
        mirror.clear();
        out.kind = DiffOutcome::Cleared;
        return out;
    }
    if (op == QLatin1String("truncate")) {
        const int length = diff.value(QStringLiteral("length")).toInt(-1);
        if (length < 0 || length > mirror.size())
            return out;
        while (mirror.size() > length)
            mirror.removeLast();
        out.kind = DiffOutcome::Truncated;
        out.length = length;
        return out;
    }
    if (op == QLatin1String("reset")) {
        const QJsonArray items = diff.value(QStringLiteral("items")).toArray();
        out.items = eventsFromItemArray(items, roomId);
        mirror = out.items;
        out.kind = DiffOutcome::Reset;
        return out;
    }

    return out;
}

QHash<QString, MemberInfo> membersFromPayload(const QJsonArray &rows)
{
    QHash<QString, MemberInfo> members;
    members.reserve(rows.size());
    for (const QJsonValue &value : rows) {
        const QJsonObject row = value.toObject();
        const QString userId = row.value(QStringLiteral("user_id")).toString();
        if (userId.isEmpty())
            continue;
        MemberInfo info;
        info.userId = userId;
        info.displayName =
            row.value(QStringLiteral("display_name")).toString().trimmed();
        info.avatarMxcUrl =
            row.value(QStringLiteral("avatar_url")).toString();
        members.insert(userId, info);
    }
    return members;
}


}
