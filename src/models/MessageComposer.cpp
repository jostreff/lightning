#include "models/MessageComposer.h"

#include <QScopedValueRollback>

#include <utility>

#include <algorithm>

#include <QRegularExpression>
#include <QSet>

#include "app/DraftStore.h"
#include "app/JoinErrorText.h"
#include "matrix/MatrixClient.h"
#include "media/ImageMetadata.h"
#include "models/MarkdownFormat.h"
#include "models/RichComposition.h"

#include <QBuffer>
#include <QClipboard>
#include <QFutureWatcher>
#include <QPromise>
#include <QRunnable>
#include <QThreadPool>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QMimeData>

Q_LOGGING_CATEGORY(lcComposer, "matrix.composer")

namespace {
// The SDK advertises a four-second typing timeout and suppresses redundant
// calls itself; renew just before expiry. Text is never forwarded.
constexpr int kTypingRefreshMs = 3000;
constexpr int kTypingTimeoutMs = 4000;
constexpr int kDraftSaveMs = 1000;
// A Matrix event is capped at 65,536 bytes of canonical JSON (the server answers
// M_TOO_LARGE); the envelope (sender, room, hashes, signatures, auth and prev
// events) takes roughly 1.5 KB of it, so the content gets a little less.
constexpr qsizetype kMaxEventContentBytes = 64000;
}

MessageComposer::MessageComposer(QObject *parent)
    : QObject(parent)
    , m_attachments(new AttachmentQueueModel(this))
    , m_vim(new VimKeymap(this))
    , m_threadVim(new VimKeymap(this))
{
    m_typingRefresh.setInterval(kTypingRefreshMs);
    connect(&m_typingRefresh, &QTimer::timeout, this, [this] {
        if (m_client && !m_roomId.isEmpty() && m_typingActive
            && m_typingEnabled)
            m_client->sendTyping(m_roomId, true, kTypingTimeoutMs);
    });
    connect(m_attachments, &AttachmentQueueModel::countChanged, this, [this] {
        Q_EMIT attachmentsChanged();
        updateCanSend();
    });
    connect(m_attachments, &AttachmentQueueModel::entryPrepared,
            this, &MessageComposer::pumpAttachments);
    m_attachments->setTakenEntryLookup(
        [this](const QString &tag) -> AttachmentQueueModel::Entry * {
            for (auto &entries : m_parkedAttachments)
                for (auto &entry : entries)
                    if (entry.posterTag == tag || entry.variantTag == tag)
                        return &entry;
            return nullptr;
        });
    m_attachments->setTakenArtifactLookup(
        [this](const QString &id) -> AttachmentQueueModel::Entry * {
            for (auto &entries : m_parkedAttachments)
                for (auto &entry : entries)
                    if (entry.artifactId == id
                        || entry.preVariantArtifactId == id)
                        return &entry;
            return nullptr;
        });
    connect(m_attachments, &AttachmentQueueModel::takenEntryPrepared, this, [this] {
        const QStringList keys = m_parkedAttachments.keys();
        for (const QString &key : keys)
            pumpParked(key);
    });
    m_draftDebounce.setSingleShot(true);
    m_draftDebounce.setInterval(kDraftSaveMs);
    connect(&m_draftDebounce, &QTimer::timeout, this,
            [this] { saveDraftNow(); });
    m_undoTimer.setSingleShot(true);
    connect(&m_undoTimer, &QTimer::timeout, this,
            &MessageComposer::dispatchHeldSend);
    m_undoTick.setInterval(200);
    connect(&m_undoTick, &QTimer::timeout, this,
            &MessageComposer::undoCountdownChanged);
}

void MessageComposer::saveDraftNow()
{
    if (!m_drafts || m_roomId.isEmpty() || m_restoringDraft)
        return;
    if (!m_editingEventId.isEmpty())
        return;
    const QVariantMap draft = currentDraft();
    m_drafts->save(draftKey(), m_roomId, draft);
}

QVariantMap MessageComposer::currentDraft() const
{
    QVariantMap draft;
    draft.insert(QStringLiteral("text"), m_text);
    if (!m_replyingToEventId.isEmpty()) {
        draft.insert(QStringLiteral("replyToEventId"), m_replyingToEventId);
        draft.insert(QStringLiteral("replyToSender"), m_replyingToSender);
        draft.insert(QStringLiteral("replyToPreview"), m_replyingToPreview);
        if (!m_replyingToMediaKey.isEmpty())
            draft.insert(QStringLiteral("replyToMediaKey"),
                         m_replyingToMediaKey);
        // A reply to a thread event is an m.thread reply; without this the
        // restored draft would send it as an ordinary room reply.
        if (!m_replyThreadRootId.isEmpty())
            draft.insert(QStringLiteral("replyThreadRootId"),
                         m_replyThreadRootId);
    }
    if (!m_mentionRefs.isEmpty()) {
        QVariantList refs;
        for (const mention::MentionRef &ref : m_mentionRefs) {
            refs.append(QVariantMap{
                { QStringLiteral("userId"), ref.userId },
                { QStringLiteral("displayText"), ref.displayText },
                { QStringLiteral("start"), ref.start },
                { QStringLiteral("length"), ref.length },
            });
        }
        draft.insert(QStringLiteral("mentions"), refs);
    }
    return draft;
}

QString MessageComposer::draftKey() const
{
    if (m_roomId.isEmpty())
        return {};
    if (m_threadTargetRootId.isEmpty())
        return m_roomId;
    return MatrixClient::threadTimelineId(m_roomId, m_threadTargetRootId);
}

void MessageComposer::parkEmoticonRefs()
{
    const QString key = draftKey();
    if (!key.isEmpty() && !m_emoticonRefs.isEmpty())
        m_emoticonRefsByKey.insert(key, m_emoticonRefs);
    m_emoticonRefs.clear();
}

void MessageComposer::restoreDraft()
{
    m_emoticonRefs.clear();
    const QList<EmoticonRef> parked = m_emoticonRefsByKey.take(draftKey());
    if (!m_drafts || m_roomId.isEmpty())
        return;
    const QVariantMap draft = m_drafts->load(draftKey());
    if (DraftStore::draftIsEmpty(draft))
        return;
    m_restoringDraft = true;
    m_text = draft.value(QStringLiteral("text")).toString();
    m_mentionRefs.clear();
    for (const EmoticonRef &ref : parked) {
        if (ref.start >= 0 && ref.start + ref.length <= m_text.size()
            && m_text.mid(ref.start, ref.length) == ref.displayText)
            m_emoticonRefs.append(ref);
    }
    const QVariantList refs = draft.value(QStringLiteral("mentions")).toList();
    for (const QVariant &value : refs) {
        const QVariantMap map = value.toMap();
        mention::MentionRef ref;
        ref.userId = map.value(QStringLiteral("userId")).toString();
        ref.displayText = map.value(QStringLiteral("displayText")).toString();
        ref.start = map.value(QStringLiteral("start")).toInt();
        ref.length = map.value(QStringLiteral("length")).toInt();
        if (!ref.userId.isEmpty() && ref.start >= 0 && ref.length > 0
            && ref.start + ref.length <= m_text.size()
            && m_text.mid(ref.start, ref.length) == ref.displayText) {
            m_mentionRefs.append(ref);
        }
    }
    m_replyingToEventId =
        draft.value(QStringLiteral("replyToEventId")).toString();
    m_replyingToSender =
        draft.value(QStringLiteral("replyToSender")).toString();
    m_replyingToPreview =
        draft.value(QStringLiteral("replyToPreview")).toString();
    m_replyingToMediaKey =
        draft.value(QStringLiteral("replyToMediaKey")).toString();
    const QString replyRoot = m_replyingToEventId.isEmpty()
        ? QString()
        : draft.value(QStringLiteral("replyThreadRootId")).toString();
    const bool replyRootChanged = replyRoot != m_replyThreadRootId;
    m_replyThreadRootId = replyRoot;
    m_restoringDraft = false;
    Q_EMIT textChanged();
    Q_EMIT mentionRangesChanged();
    Q_EMIT replyStateChanged();
    if (replyRootChanged)
        Q_EMIT threadStateChanged();
    updateCanSend();
}

void MessageComposer::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client) {
        m_client->disconnect(this);
        returnHeldSendToDraft();
        discardAllAttachments();
    }
    m_client = client;
    m_slashJoinOp = 0;
    m_pendingPollVotes.clear();
    if (std::exchange(m_pendingPollOp, 0) != 0) {
        const QString transactionId = std::exchange(m_pendingPollTransactionId, QString());
        Q_EMIT pollCreateFinished(false, transactionId);
    }
    ++m_dropGeneration;
    m_attachments->setClient(client);
    if (m_client) {
        connect(m_client, &MatrixClient::roomJoinFinished, this,
                [this](quint64 opId, bool ok, const QString &,
                       const QString &category) {
                    if (opId == 0 || opId != m_slashJoinOp)
                        return;
                    m_slashJoinOp = 0;
                    if (!ok) {
                        setCommandError(
                            joinerror::describe(category));
                    }
                });
        connect(m_client, &MatrixClient::attachmentQueueFinished,
                this, &MessageComposer::onAttachmentQueueFinished);
        connect(m_client, &MatrixClient::pollCreateQueued, this,
                [this](quint64 opId, const QString &transactionId) {
                    if (opId != 0 && opId == m_pendingPollOp)
                        m_pendingPollTransactionId = transactionId;
                });
        connect(m_client, &MatrixClient::roomSendFinished, this,
                [this](quint64 opId, const QString &, bool ok, const QString &category) {
                    if (opId == 0)
                        return;
                    const auto vote = m_pendingPollVotes.constFind(opId);
                    if (vote != m_pendingPollVotes.cend()) {
                        const QString pollEventId = vote.value();
                        // Admission keeps the op mapped: the definitive send
                        // result still has to arrive for it.
                        if (category != QLatin1String("queued"))
                            m_pendingPollVotes.remove(opId);
                        Q_EMIT pollVoteFinished(opId, pollEventId, ok, category);
                        return;
                    }
                    if (opId != m_pendingPollOp)
                        return;
                    m_pendingPollOp = 0;
                    Q_EMIT pollCreateFinished(
                        ok, std::exchange(m_pendingPollTransactionId, QString()));
                });
        connect(m_client, &MatrixClient::sendsAbandoned, this, [this] {
            if (std::exchange(m_pendingPollOp, 0) != 0) {
                const QString transactionId =
                    std::exchange(m_pendingPollTransactionId, QString());
                Q_EMIT pollCreateFinished(false, transactionId);
            }
            const auto votes = m_pendingPollVotes;
            m_pendingPollVotes.clear();
            for (auto it = votes.cbegin(); it != votes.cend(); ++it)
                Q_EMIT pollVoteFinished(it.key(), it.value(), false,
                                        QStringLiteral("abandoned"));
            // UI detach only: the retired backend may still read the artifact.
            const quint64 generation = m_client->sessionGeneration();
            int held = m_attachments->detachInFlight(generation);
            for (auto it = m_parkedAttachments.begin();
                 it != m_parkedAttachments.end(); ++it) {
                for (auto &entry : it.value()) {
                    if (entry.state != QLatin1String("dispatching")
                        || entry.sessionGeneration != generation)
                        continue;
                    m_attachments->detachEntry(entry);
                    if (entry.state == QLatin1String("unresolved"))
                        ++held;
                }
            }
            if (held > 0)
                qCInfo(lcComposer) << "attachment sends detached"
                                   << "pending=" << held
                                   << "state=unresolved"
                                   << "generation=" << generation;
        });
        connect(m_client, &MatrixClient::roomsChanged, this, [this] {
            if (!m_heldSend.valid || !m_heldSend.persistable)
                return;
            const RoomInfo info = m_client->roomInfo(m_heldSend.roomId);
            if (!info.id.isEmpty() && info.encryptionKnown && info.encrypted)
                m_heldSend.persistable = false;
        });
        connect(m_client, &MatrixClient::messageEditsRemoved, this,
                [this](const QString &roomId, const QString &eventId, bool ok,
                       int removed, int failed, bool truncated) {
                    if (roomId != m_roomId)
                        return;
                    Q_EMIT editsRemoved(eventId, ok, removed, failed,
                                        truncated);
                });
        connect(m_client, &MatrixClient::loggedOut, this, [this] {
            returnHeldSendToDraft();
            ++m_dropGeneration;
            m_pendingPollVotes.clear();
            if (std::exchange(m_pendingPollOp, 0) != 0) {
                m_pendingPollTransactionId.clear();
                Q_EMIT pollCreateFinished(false, QString());
            }
            discardAllAttachments();
            // Unresolved voice recordings must not outlive the session on disk.
            for (const VoiceOp &op : std::as_const(m_voiceOps))
                QFile::remove(op.localPath);
            m_voiceOps.clear();
            // A pending draft save must die with the session: firing after
            // DraftStore's loggedOut wipe would re-insert the signed-out
            // account's plaintext. The text goes too.
            m_draftDebounce.stop();
            m_roomId.clear();
            if (!m_threadTargetRootId.isEmpty()) {
                m_threadTargetRootId.clear();
                Q_EMIT threadStateChanged();
            }
            cancelReplyOrEdit();
            m_draftDebounce.stop();
            if (!m_text.isEmpty()) {
                m_text.clear();
                Q_EMIT textChanged();
            }
            m_mentionRefs.clear();
            m_emoticonRefs.clear();
            m_emoticonRefsByKey.clear();
            m_threadEmoticonChoices.clear();
            Q_EMIT mentionRangesChanged();
            Q_EMIT roomIdChanged();
            updateCanSend();
        });
        connect(m_client, &MatrixClient::eventRedacted, this,
                &MessageComposer::onEventRedacted);
        // A redaction may also arrive as an in-place rewrite of the same id.
        connect(m_client, &MatrixClient::eventChangedAt, this,
                [this](const QString &, int, const TimelineEvent &event) {
                    if (event.redacted)
                        dropRemovedTarget(event.eventId);
                });
    }
    updateCanSend();
}

void MessageComposer::onEventRedacted(const QString &roomId,
                                      const QString &eventId)
{
    if (eventId.isEmpty() || roomId != m_roomId)
        return;
    dropRemovedTarget(eventId);
}

void MessageComposer::dropRemovedTarget(const QString &eventId)
{
    if (eventId.isEmpty())
        return;
    if (m_editingEventId == eventId) {
        // Cancelling restores the pre-edit draft, so the redacted text is not
        // left in the editor either. That draft may itself reply to the
        // removed event; the checks below run on the restored state.
        cancelReplyOrEdit();
    }
    if (m_replyingToEventId == eventId) {
        clearReplyTarget();
        // The durable draft must not keep the removed excerpt.
        saveDraftNow();
    }
    if (m_threadRootId == eventId && !m_threadPreview.isEmpty()) {
        m_threadPreview.clear();
        Q_EMIT threadStateChanged();
    }
}

bool MessageComposer::attachmentsSupported() const
{
    return m_client && m_client->supportsAttachmentSend() && !m_roomId.isEmpty();
}

void MessageComposer::addAttachment(const QUrl &fileUrl)
{
    if (!attachmentsSupported()) {
        Q_EMIT attachmentRejected(
            tr("Attachments are not supported on this backend."));
        return;
    }
    const QString reason = m_attachments->addFile(fileUrl);
    if (!reason.isEmpty())
        Q_EMIT attachmentRejected(reason);
}

void MessageComposer::addAttachments(const QVariantList &fileUrls)
{
    if (!attachmentsSupported()) {
        Q_EMIT attachmentRejected(
            tr("Attachments are not supported on this backend."));
        return;
    }
    // Rows land at once; each file copy runs on the artifact worker, so a
    // multi-file pick does not read and hash every file on the GUI thread.
    for (const QVariant &value : fileUrls) {
        const QUrl url = value.toUrl();
        if (!url.isValid())
            continue;
        const QString reason = m_attachments->addFile(url, true);
        if (!reason.isEmpty())
            Q_EMIT attachmentRejected(reason);
    }
}

void MessageComposer::addDroppedAttachments(const QList<QUrl> &urls,
                                            const QString &portalKey)
{
    if (!attachmentsSupported()) {
        Q_EMIT attachmentRejected(
            tr("Attachments are not supported on this backend."));
        return;
    }
    // The room id alone is not enough: room A, sign-out, the next account
    // opens room A. Session, client and account must all still match.
    const QString roomId = m_roomId;
    const quint64 generation = m_dropGeneration;
    const MatrixClient *client = m_client;
    const QString userId = m_client->currentUserId();
    AttachmentQueueModel::resolveDroppedUrls(
        urls, portalKey, this,
        [this, roomId, generation, client, userId](
            const QList<QUrl> &resolved) {
            if (m_roomId != roomId || m_dropGeneration != generation
                || m_client != client || !m_client
                || m_client->currentUserId() != userId)
                return;
            if (resolved.isEmpty()) {
                Q_EMIT attachmentRejected(tr("That file cannot be read."));
                return;
            }
            for (const QUrl &url : resolved) {
                const QString reason = m_attachments->addFile(url, true);
                if (!reason.isEmpty())
                    Q_EMIT attachmentRejected(reason);
            }
            Q_EMIT droppedAttachmentsResolved();
        });
}

bool MessageComposer::pasteFromClipboard()
{
    if (!attachmentsSupported())
        return false;
    const QClipboard *clipboard = QGuiApplication::clipboard();
    const QMimeData *mime = clipboard ? clipboard->mimeData() : nullptr;
    if (!mime)
        return false;

    if (mime->hasUrls()) {
        QList<QUrl> local;
        const auto urls = mime->urls();
        for (const QUrl &url : urls) {
            if (url.isLocalFile())
                local.append(url);
        }
        if (!local.isEmpty()) {
            addDroppedAttachments(
                local, AttachmentQueueModel::portalKeyFromMimeData(mime));
            return true;
        }
    }

    if (QImage image = AttachmentQueueModel::clipboardImage(mime);
        !image.isNull()) {
        if (qint64(image.width()) * image.height()
            > AttachmentQueueModel::kAsyncPastePixels) {
            const QString roomId = m_roomId;
            const quint64 generation = m_dropGeneration;
            const MatrixClient *client = m_client;
            const QString userId = m_client->currentUserId();
            const QSize scaledSize =
                (image.width() > AttachmentQueueModel::kPasteMaxEdge
                 || image.height() > AttachmentQueueModel::kPasteMaxEdge)
                ? QSize(image.width(), image.height()).scaled(
                      AttachmentQueueModel::kPasteMaxEdge,
                      AttachmentQueueModel::kPasteMaxEdge,
                      Qt::KeepAspectRatio)
                : image.size();
            ++m_pasteEncodePending;
            auto *watcher = new QFutureWatcher<QByteArray>(this);
            connect(watcher, &QFutureWatcher<QByteArray>::finished, this,
                    [this, watcher, roomId, generation, client, userId,
                     scaledSize]() {
                        const QByteArray bytes = watcher->result();
                        watcher->deleteLater();
                        --m_pasteEncodePending;
                        const bool drained = m_pasteEncodePending == 0;
                        const bool sendPending = m_pasteSendPending;
                        const QString replyTo = m_pasteReplyToEventId;
                        const QString threadRoot = m_pasteThreadRootId;
                        if (drained)
                            clearPasteSendPending();
                        if (m_roomId != roomId
                            || m_dropGeneration != generation
                            || m_client != client || !m_client
                            || m_client->currentUserId() != userId)
                            return;
                        if (bytes.isEmpty()) {
                            Q_EMIT attachmentRejected(
                                tr("The clipboard image could not be read."));
                            return;
                        }
                        const QString reason = m_attachments->addImageData(
                            bytes, QStringLiteral("image/png"),
                            scaledSize.width(), scaledSize.height(), true);
                        if (!reason.isEmpty()) {
                            Q_EMIT attachmentRejected(reason);
                            return;
                        }
                        // A Send pressed while this encode ran owns the row,
                        // with the target that send captured.
                        if (sendPending) {
                            auto &entries = m_attachments->entries();
                            if (!entries.isEmpty()) {
                                entries.last().sendRequested = true;
                                if (!threadRoot.isEmpty())
                                    entries.last().threadRootId = threadRoot;
                                if (!replyTo.isEmpty())
                                    entries.last().replyToEventId = replyTo;
                                m_attachments->prioritizeSendPreparation(
                                    entries.last());
                            }
                            pumpAttachments();
                        }
                    });
            auto *encode = new PasteEncodeRunnable();
            encode->image = image;
            watcher->setFuture(encode->promise.future());
            QThreadPool::globalInstance()->start(encode);
            return true;
        }
        if (image.width() > AttachmentQueueModel::kPasteMaxEdge
            || image.height() > AttachmentQueueModel::kPasteMaxEdge)
            image = image.scaled(AttachmentQueueModel::kPasteMaxEdge,
                                 AttachmentQueueModel::kPasteMaxEdge,
                                 Qt::KeepAspectRatio,
                                 Qt::SmoothTransformation);
        QByteArray bytes;
        QBuffer buffer(&bytes);
        buffer.open(QIODevice::WriteOnly);
        if (!image.save(&buffer, "PNG")) {
            Q_EMIT attachmentRejected(tr("The clipboard image could not be read."));
            return true;
        }
        const QString reason = m_attachments->addImageData(
            bytes, QStringLiteral("image/png"), image.width(), image.height());
        if (!reason.isEmpty())
            Q_EMIT attachmentRejected(reason);
        return true;
    }

    return false;
}

void MessageComposer::setSendTextAsCaption(bool on)
{
    if (m_sendTextAsCaption == on) return;
    m_sendTextAsCaption = on;
    Q_EMIT sendTextAsCaptionChanged();
}

void MessageComposer::setImageMetadataMode(const QString &mode)
{
    const QString normalized =
        imagemeta::modeToString(imagemeta::modeFromString(mode));
    if (m_imageMetadataMode == normalized)
        return;
    m_imageMetadataMode = normalized;
    Q_EMIT imageMetadataModeChanged();
}

void MessageComposer::setUndoSendSeconds(int seconds)
{
    const int value = qBound(0, seconds, 15);
    if (m_undoSendSeconds == value)
        return;
    m_undoSendSeconds = value;
    Q_EMIT undoSendSecondsChanged();
}

int MessageComposer::undoRemainingMs() const
{
    if (!m_heldSend.valid)
        return 0;
    return static_cast<int>(qMax<qint64>(
        0, m_undoSendAtMs - QDateTime::currentMSecsSinceEpoch()));
}

void MessageComposer::beginHeldSend(const QString &body,
                                    const QStringList &mentionIds,
                                    const QVariantMap &bodySpec,
                                    bool finalize)
{
    // A second Send while one is held is the user accepting the first now.
    if (m_heldSend.valid)
        dispatchHeldSend();
    else
        clearHeldSend();
    QString outBody = body;
    QVariantMap outSpec = bodySpec;
    if (finalize)
        prepareOutgoing(outBody, outSpec);
    m_heldSend.valid = true;
    m_heldSend.roomId = m_roomId;
    m_heldSend.threadRootId = m_threadRootId;
    m_heldSend.threadRoot = sendThreadRootId();
    m_heldSend.replyToEventId = m_replyingToEventId;
    m_heldSend.body = outBody;
    m_heldSend.mentionIds = mentionIds;
    m_heldSend.bodySpec = outSpec;
    m_heldSend.accountId = m_client ? m_client->currentUserId() : QString();
    const RoomInfo info = m_client ? m_client->roomInfo(m_roomId) : RoomInfo{};
    m_heldSend.persistable = !m_roomId.isEmpty() && info.encryptionKnown
        && !info.encrypted;
    m_heldSend.draft = currentDraft();
    m_heldSend.draftKey = draftKey();
    m_heldSend.text = m_text;
    m_heldSend.mentionRefs = m_mentionRefs;
    m_heldSend.emoticonRefs = m_emoticonRefs;
    m_heldSend.replySender = m_replyingToSender;
    m_heldSend.replyPreview = m_replyingToPreview;
    m_heldSend.replyMediaKey = m_replyingToMediaKey;
    m_heldSend.replyThreadRootId = m_replyThreadRootId;
    m_heldSend.threadPreview = m_threadPreview;
    m_heldSend.threadTargetRootId = m_threadTargetRootId;
    m_undoSendAtMs = QDateTime::currentMSecsSinceEpoch()
        + qint64(m_undoSendSeconds) * 1000;
    m_undoTimer.start(static_cast<int>(m_undoSendSeconds) * 1000);
    m_undoTick.start();
    Q_EMIT undoStateChanged();
}

void MessageComposer::dispatchHeldSend()
{
    if (!m_heldSend.valid)
        return;
    const HeldSend held = m_heldSend;
    clearHeldSend();
    if (!m_client || held.body.isEmpty())
        return;
    sendComposedTo(held.roomId, held.threadRootId, held.threadRoot,
                   held.replyToEventId, held.body, held.mentionIds,
                   held.bodySpec);
    Q_EMIT ownMessageSent();
}

void MessageComposer::sendPendingNow()
{
    if (!m_heldSend.valid)
        return;
    m_undoTimer.stop();
    dispatchHeldSend();
}

void MessageComposer::undoPendingSend()
{
    if (!m_heldSend.valid)
        return;
    const HeldSend held = m_heldSend;
    clearHeldSend();
    const bool sameConversation = held.roomId == m_roomId
        && held.draftKey == draftKey();
    if (sameConversation && (!m_text.isEmpty() || !m_replyingToEventId.isEmpty()
                             || !m_threadRootId.isEmpty()
                             || !m_replyThreadRootId.isEmpty()
                             || !m_editingEventId.isEmpty()))
        saveDraftNow();
    if (m_drafts && !held.draftKey.isEmpty())
        m_drafts->save(held.draftKey, held.roomId, held.draft);
    if (!sameConversation)
        return;
    if (!m_editingEventId.isEmpty())
        cancelReplyOrEdit();
    m_text = held.text;
    m_mentionRefs = held.mentionRefs;
    m_emoticonRefs = held.emoticonRefs;
    m_replyingToEventId = held.replyToEventId;
    m_replyingToSender = held.replySender;
    m_replyingToPreview = held.replyPreview;
    m_replyingToMediaKey = held.replyMediaKey;
    m_replyThreadRootId = held.replyThreadRootId;
    m_threadRootId = held.threadRootId;
    m_threadPreview = held.threadPreview;
    m_threadTargetRootId = held.threadTargetRootId;
    Q_EMIT textChanged();
    Q_EMIT mentionRangesChanged();
    Q_EMIT replyStateChanged();
    Q_EMIT threadStateChanged();
    updateCanSend();
    refreshTypingState();
}

void MessageComposer::returnHeldSendToDraft()
{
    if (!m_heldSend.valid)
        return;
    if (m_heldSend.persistable && m_client) {
        const RoomInfo info = m_client->roomInfo(m_heldSend.roomId);
        if (!info.id.isEmpty() && info.encryptionKnown && info.encrypted)
            m_heldSend.persistable = false;
    }
    if (m_drafts && !m_heldSend.draftKey.isEmpty())
        m_drafts->saveOnLogout(m_heldSend.draftKey, m_heldSend.roomId,
                               m_heldSend.draft, m_heldSend.accountId,
                               m_heldSend.persistable);
    clearHeldSend();
}

void MessageComposer::clearHeldSend()
{
    m_undoTimer.stop();
    m_undoTick.stop();
    m_undoSendAtMs = 0;
    m_heldSend = HeldSend{};
    Q_EMIT undoStateChanged();
}

bool MessageComposer::takeTextAsCaption(const QString &body,
                                        const QStringList &mentionIds)
{
    // @room is carried by the caption's own m.mentions.room; a user mention
    // still needs a separate message, as the attachment path carries no ids.
    const bool hasUserMention =
        std::any_of(mentionIds.cbegin(), mentionIds.cend(),
                    [](const QString &id) {
                        return id != QLatin1String("@room");
                    });
    if (!m_sendTextAsCaption || body.isEmpty() || hasUserMention
        || !m_attachments)
        return false;
    const bool thread = !sendThreadRootId().isEmpty();
    auto &entries = m_attachments->entries();
    for (int row = 0; row < entries.size(); ++row) {
        auto &entry = entries[row];
        // sendRequested: already queued behind an earlier Send, so not this
        // message's; a schedule also leaves a poster-pending row behind.
        if (entry.state != QLatin1String("queued") || entry.sendRequested
            || entry.isSvg
            || (m_preparingForSchedule
                && (entry.posterPending || entry.variantApplyRequest != 0)))
            continue;
        // File, spoiler and scheduled sends take a caption with any relation.
        // Raw bytes need the captioned bytes send for a reply or a thread; the
        // room-scoped send takes a caption but no relation.
        const bool related = thread || !m_replyingToEventId.isEmpty();
        if (entry.localPath.isEmpty() && !entry.spoiler && !m_preparingForSchedule
            && (!m_client
                || (related ? !m_client->supportsCaptionedAttachmentBytes()
                            : !m_client->supportsRoomScopedAttachmentSend())))
            continue;
        entry.caption = body;
        return true;
    }
    return false;
}

// {thread root, reply target}: a reply to the root itself is just the thread.
QPair<QString, QString> MessageComposer::sendTarget() const
{
    const QString root = sendThreadRootId();
    return { root, !root.isEmpty() && m_replyingToEventId == root
                       ? QString() : m_replyingToEventId };
}

void MessageComposer::captureSendTarget(AttachmentQueueModel::Entry &entry) const
{
    // The thread is captured with the reply: a row must not move between
    // the room and a thread if the filter changes before it is sent.
    if (!m_replyingToEventId.isEmpty())
        entry.replyToEventId = m_replyingToEventId;
    const QString root = sendThreadRootId();
    if (!root.isEmpty()) {
        entry.threadRootId = root;
        if (entry.replyToEventId == root)
            entry.replyToEventId.clear();
    }
}

void MessageComposer::dispatchAttachments()
{
    if (!m_client || m_roomId.isEmpty())
        return;
    auto &entries = m_attachments->entries();
    for (int row = 0; row < entries.size(); ++row) {
        if (entries[row].state != QLatin1String("queued"))
            continue;
        entries[row].sendRequested = true;
        captureSendTarget(entries[row]);
        m_attachments->prioritizeSendPreparation(entries[row]);
    }
    pumpAttachments();
}

QVariantMap MessageComposer::prepareAttachmentsForSchedule(
    const QString &roomId, const QString &captionBody,
    const QStringList &mentionIds, const QString &threadRootId,
    const QString &replyToEventId)
{
    QVariantList media;
    bool captioned = false;
    bool captionDispatched = false;
    const auto incomplete = [&media] {
        return QVariantMap{
            { QStringLiteral("ready"), false },
            { QStringLiteral("captioned"), false },
            { QStringLiteral("media"), media },
        };
    };
    // The dialog snapshot names the room; the composer may have moved since.
    if (!m_client || m_roomId.isEmpty() || roomId != m_roomId)
        return incomplete();
    if (m_pasteEncodePending > 0)
        return incomplete();
    // Decide before uploading anything: a row still preparing, a failed row,
    // or a changed source keeps the whole tray and draft for the user.
    const auto refused = [&media](const QString &error) {
        return QVariantMap{
            { QStringLiteral("ready"), false },
            { QStringLiteral("error"), error },
            { QStringLiteral("captioned"), false },
            { QStringLiteral("media"), media },
        };
    };
    for (const auto &entry : std::as_const(m_attachments->entries())) {
        if (entry.sendRequested)
            continue;
        if (entry.variantApplyRequest != 0)
            return refused(tr(
                "An attachment is still preparing a smaller copy. "
                "Wait for it to finish, then schedule again."));
        if (entry.artifactPending || entry.posterPending
            || entry.state != QLatin1String("queued"))
            return incomplete();
        if (m_attachments->sourceChangedSinceAttach(entry))
            return refused(tr(
                "The file changed since it was attached. Remove it "
                "and attach the current version again."));
    }
    {
        const QString caption = captionBody.trimmed();
        m_preparingForSchedule = true;
        captioned = takeTextAsCaption(caption, mentionIds);
        auto &entries = m_attachments->entries();
        for (int row = 0; row < entries.size(); ++row) {
            auto &entry = entries[row];
            // sendRequested: already queued behind an earlier Send.
            if (entry.state != QLatin1String("queued") || entry.posterPending
                || entry.artifactPending || entry.sendRequested)
                continue;
            entry.sendRequested = true;
            entry.threadRootId = threadRootId;
            entry.replyToEventId = replyToEventId;
            dispatchAttachment(row);
            if (entry.state != QLatin1String("dispatching")) {
                // Never left for the pump: it would send it now.
                entry.sendRequested = false;
                if (captioned && entry.caption == caption)
                    entry.caption.clear();
                continue;
            }
            if (captioned && entry.caption == caption)
                captionDispatched = true;
            media.append(QVariantMap{
                { QStringLiteral("op"), entry.opId },
                { QStringLiteral("fileName"), entry.fileName.isEmpty()
                      ? QFileInfo(entry.localPath).fileName() : entry.fileName },
                { QStringLiteral("threadRootId"), entry.threadRootId },
                { QStringLiteral("replyToEventId"), entry.replyToEventId },
                { QStringLiteral("caption"),
                  entry.caption.isEmpty() && !entry.altDescription.isEmpty()
                      ? entry.altDescription : entry.caption },
            });
        }
        m_preparingForSchedule = false;
    }
    return QVariantMap{
        { QStringLiteral("ready"), true },
        { QStringLiteral("captioned"), captionDispatched },
        { QStringLiteral("media"), media },
    };
}

// The send queue fixes its order when a file has been read and cached, which
// takes as long as the file is big, so dispatching every row at once lands
// them in completion order (a 20 MB file behind a 20 KB one arrives second).
// Rows go one at a time in tray order instead: the next one starts only when
// the previous result is back (it resolves once the SDK has queued the
// event), and a video still waiting for its poster holds the rows behind it.
void MessageComposer::pumpAttachments()
{
    if (!m_client || m_roomId.isEmpty())
        return;
    auto &entries = m_attachments->entries();
    for (int row = 0; row < entries.size(); ++row) {
        const QString state = entries[row].state;
        if (state == QLatin1String("dispatching"))
            return;
        if (state != QLatin1String("queued") || !entries[row].sendRequested)
            continue;
        if (entries[row].posterPending || entries[row].artifactPending
            || entries[row].variantApplyRequest != 0)
            return;
        dispatchAttachment(row);
        if (entries[row].state == QLatin1String("dispatching")
            || entries[row].posterPending || entries[row].artifactPending
            || entries[row].variantApplyRequest != 0)
            return;
    }
}

void MessageComposer::dispatchAttachment(int row)
{
    if (!m_client || m_roomId.isEmpty())
        return;
    auto &entries = m_attachments->entries();
    if (row < 0 || row >= entries.size())
        return;
    dispatchEntry(entries[row], m_roomId);
    m_attachments->updateEntry(row);
}

// Room-addressed, not view-addressed: a parked row is sent to the room it was
// sent from.
void MessageComposer::dispatchEntry(AttachmentQueueModel::Entry &entry,
                                    const QString &roomId)
{
    if (!m_client || roomId.isEmpty())
        return;
    if (entry.state != QLatin1String("queued") || !entry.sendRequested
        || entry.posterPending || entry.artifactPending
        || entry.variantApplyRequest != 0)
        return;
    // An authored accessible description travels as the caption when the
    // composer carries no text of its own; the filename is never replaced.
    const QString caption =
        entry.caption.isEmpty() && !entry.altDescription.isEmpty()
            ? entry.altDescription : entry.caption;
    quint64 opId = 0;
    QString sendPath;
    QByteArray sendData;
    QString strippedSub;
    // A scheduled send must answer with its op now, so it strips inline.
    const auto prepared = m_attachments->prepareImageForSend(
        entry, m_imagePrep, m_imageMetadataMode, !m_preparingForSchedule,
        sendPath, sendData, strippedSub);
    if (prepared == AttachmentQueueModel::SendImage::Deferred)
        return;
    if (prepared == AttachmentQueueModel::SendImage::Refused) {
        entry.state = QStringLiteral("failed");
        entry.error = tr("Photo details could not be removed from this image, "
                         "so it was not sent. You can change this under "
                         "Settings, Privacy.");
        return;
    }
    if (prepared == AttachmentQueueModel::SendImage::Stale) {
        entry.state = QStringLiteral("failed");
        entry.error = tr("The file changed since it was attached. Remove it "
                         "and attach the current version again.");
        return;
    }
    if (m_preparingForSchedule) {
        opId = entry.isSvg ? 0 : m_client->prepareScheduledMedia(
            roomId, entry.threadRootId,
            entry.localPath.isEmpty() ? QString() : sendPath, sendData,
            entry.fileName.isEmpty() ? QFileInfo(entry.localPath).fileName()
                                     : entry.fileName,
            entry.mime, caption, entry.width, entry.height, entry.durationMs,
            entry.animated, entry.spoiler, entry.poster, entry.posterWidth,
            entry.posterHeight, entry.replyToEventId);
    } else if (entry.spoiler) {
        opId = entry.isSvg ? 0 : m_client->sendSpoilerMedia(
            roomId, entry.threadRootId,
            entry.localPath.isEmpty() ? QString() : sendPath, sendData,
            entry.fileName, entry.mime, caption, entry.width, entry.height,
            entry.durationMs, entry.animated, entry.poster, entry.posterWidth,
            entry.posterHeight, entry.replyToEventId);
    } else if (!entry.threadRootId.isEmpty()) {
        // Inline thread style: the SDK thread send path, never the room one
        // (CLAUDE.md §8). An SVG never reaches here converted or not (below).
        const QString &root = entry.threadRootId;
        if (entry.isSvg)
            opId = 0;
        else if (entry.localPath.isEmpty() && !caption.isEmpty())
            opId = m_client->sendCaptionedAttachmentBytes(
                roomId, root, sendData, entry.fileName, entry.mime, caption,
                entry.width, entry.height, entry.replyToEventId);
        else if (entry.localPath.isEmpty())
            opId = m_client->sendThreadAttachmentBytes(
                roomId, root, sendData, entry.fileName, entry.mime,
                entry.width, entry.height, entry.replyToEventId);
        else if (entry.isVideo)
            opId = m_client->sendThreadVideo(
                roomId, root, sendPath, AttachmentQueueModel::outgoingName(entry, sendPath),
                entry.mime, caption, entry.width, entry.height,
                entry.durationMs, entry.poster, entry.posterWidth,
                entry.posterHeight, entry.replyToEventId);
        else
            opId = m_client->sendThreadAttachment(
                roomId, root, sendPath, AttachmentQueueModel::outgoingName(entry, sendPath),
                entry.mime, caption, entry.width, entry.height,
                entry.animated, entry.durationMs, entry.replyToEventId);
    } else if (entry.localPath.isEmpty() && !caption.isEmpty()
               && !entry.replyToEventId.isEmpty()) {
        opId = m_client->sendCaptionedAttachmentBytes(
            roomId, QString(), sendData, entry.fileName, entry.mime, caption,
            entry.width, entry.height, entry.replyToEventId);
    } else if (entry.localPath.isEmpty() && !caption.isEmpty()) {
        opId = m_client->sendAttachmentBytesToRoom(
            roomId, sendData, entry.fileName, entry.mime, caption,
            entry.width, entry.height);
    } else if (entry.localPath.isEmpty()) {
        opId = m_client->sendAttachmentBytes(roomId, sendData,
                                             entry.fileName, entry.mime,
                                             entry.width, entry.height,
                                             entry.replyToEventId);
    } else if (entry.isVideo) {
        opId = m_client->sendVideo(roomId, sendPath,
                                   AttachmentQueueModel::outgoingName(entry, sendPath), entry.mime,
                                   caption, entry.width, entry.height,
                                   entry.durationMs, entry.poster,
                                   entry.posterWidth, entry.posterHeight,
                                   entry.replyToEventId);
    } else if (entry.isSvg) {
        opId = 0;
    } else {
        opId = m_client->sendAttachment(roomId, sendPath,
                                        AttachmentQueueModel::outgoingName(entry, sendPath),
                                        entry.mime, caption, entry.width,
                                        entry.height, entry.animated,
                                        entry.durationMs,
                                        entry.replyToEventId);
    }
    if (opId == 0) {
        ImageSendPrep::discard(strippedSub);
        entry.state = QStringLiteral("failed");
        entry.error = tr("The attachment could not be queued.");
    } else {
        entry.state = QStringLiteral("dispatching");
        entry.opId = opId;
        entry.sessionGeneration = m_client->sessionGeneration();
        m_attachments->retainDispatchSource(entry, sendPath, m_imagePrep, strippedSub);
    }
}

void MessageComposer::sendVoiceMessage(const QString &localPath,
                                       const QString &mime,
                                       qreal durationMs,
                                       const QVariantList &waveform)
{
    if (!m_client || m_roomId.isEmpty() || localPath.isEmpty()
        || mime.isEmpty() || durationMs <= 0) {
        QFile::remove(localPath);
        Q_EMIT attachmentRejected(tr("The voice message could not be sent."));
        return;
    }
    const qint64 recordedBytes = QFileInfo(localPath).size();
    if (m_attachments && m_attachments->exceedsUploadLimit(recordedBytes)) {
        QFile::remove(localPath);
        Q_EMIT attachmentRejected(
            tr("The voice message is larger than the server's upload "
               "limit (%1).")
                .arg(AttachmentQueueModel::humanSize(
                    m_attachments->uploadLimit())));
        return;
    }
    QList<int> amplitudes;
    amplitudes.reserve(waveform.size());
    for (const QVariant &value : waveform)
        amplitudes.append(value.toInt());
    const QString targetRoom = m_roomId;
    const QString threadRoot = sendThreadRootId();
    const QString replyTo =
        m_replyingToEventId == threadRoot ? QString() : m_replyingToEventId;
    const quint64 opId = threadRoot.isEmpty()
        ? m_client->sendVoiceMessage(
              targetRoom, localPath, mime, static_cast<qint64>(durationMs),
              amplitudes, m_replyingToEventId)
        : m_client->sendThreadVoiceMessage(
              targetRoom, threadRoot, localPath, mime,
              static_cast<qint64>(durationMs), amplitudes, replyTo);
    if (opId == 0) {
        QFile::remove(localPath);
        Q_EMIT attachmentRejected(tr("The voice message could not be sent."));
        return;
    }
    m_voiceOps.insert(opId, VoiceOp{localPath, targetRoom});
    clearReplyTarget();
}

void MessageComposer::clearReplyTarget()
{
    if (m_replyingToEventId.isEmpty())
        return;
    m_replyingToEventId.clear();
    m_replyingToSender.clear();
    m_replyingToPreview.clear();
    m_replyingToMediaKey.clear();
    Q_EMIT replyStateChanged();
    if (!m_replyThreadRootId.isEmpty()) {
        m_replyThreadRootId.clear();
        Q_EMIT threadStateChanged();
    }
    if (m_drafts && !m_restoringDraft && !m_roomId.isEmpty())
        m_draftDebounce.start();
}

void MessageComposer::setThreadTargetRootId(const QString &rootEventId)
{
    if (m_threadTargetRootId == rootEventId)
        return;
    m_draftDebounce.stop();
    if (!m_editingEventId.isEmpty())
        cancelReplyOrEdit();
    m_draftDebounce.stop();
    saveDraftNow();
    const bool hadReply = !m_replyingToEventId.isEmpty();
    m_replyingToEventId.clear();
    m_replyingToSender.clear();
    m_replyingToPreview.clear();
    m_replyingToMediaKey.clear();
    m_replyThreadRootId.clear();
    parkAttachments();
    parkEmoticonRefs();
    m_threadTargetRootId = rootEventId;
    m_slashJoinOp = 0;
    m_text.clear();
    m_mentionRefs.clear();
    restoreDraft();
    unparkAttachments();
    setCommandError(QString());
    if (hadReply || !m_replyingToEventId.isEmpty())
        Q_EMIT replyStateChanged();
    Q_EMIT threadStateChanged();
    Q_EMIT commandCompletionsChanged();
    Q_EMIT textChanged();
    Q_EMIT mentionRangesChanged();
    updateCanSend();
    refreshTypingState();
}

QString MessageComposer::sendThreadRootId() const
{
    if (!m_threadRootId.isEmpty())
        return m_threadRootId;
    if (!m_replyingToEventId.isEmpty() && !m_replyThreadRootId.isEmpty())
        return m_replyThreadRootId;
    return m_threadTargetRootId;
}

void MessageComposer::onAttachmentQueueFinished(quint64 opId,
                                                const QString &roomId,
                                                bool ok,
                                                const QString &category,
                                                bool accepted,
                                                const QString &transactionId)
{
    Q_UNUSED(category);
    if (!m_client || opId == 0)
        return;
    // An accepted job belongs to the SDK's outbox now; settlement here only
    // removes the composer row it took over from. A result that is neither
    // keeps the row for a retry.
    const bool settled = ok || accepted;
    if (accepted && !transactionId.isEmpty()) {
        for (auto &entry : m_attachments->entries()) {
            if (entry.opId == opId
                && entry.sessionGeneration == m_client->sessionGeneration())
                entry.sdkTransactionId = transactionId;
        }
        for (auto it = m_parkedAttachments.begin();
             it != m_parkedAttachments.end(); ++it) {
            for (auto &entry : it.value()) {
                if (entry.opId == opId
                    && entry.sessionGeneration == m_client->sessionGeneration())
                    entry.sdkTransactionId = transactionId;
            }
        }
    }
    if (const auto voiceIt = m_voiceOps.constFind(opId);
        voiceIt != m_voiceOps.constEnd()) {
        const VoiceOp op = voiceIt.value();
        QFile::remove(op.localPath);
        m_voiceOps.erase(voiceIt);
        if (!settled && op.roomId == m_roomId)
            Q_EMIT attachmentRejected(
                tr("The voice message could not be sent."));
        return;
    }
    if (!roomId.isEmpty() && roomId != m_roomId) {
        finishParkedAttachment(opId, settled);
        return;
    }
    auto &entries = m_attachments->entries();
    for (int row = 0; row < entries.size(); ++row) {
        if (entries[row].opId != opId
            || entries[row].sessionGeneration != m_client->sessionGeneration())
            continue;
        if (entries[row].state == QLatin1String("unresolved")) {
            // A terminal arrived after detach: acceptance is final, failure
            // cannot distinguish refusal from a lost answer.
            if (settled) {
                entries[row].state = QStringLiteral("sent");
                m_attachments->removeAt(row);
            }
            pumpAttachments();
            return;
        }
        if (settled) {
            entries[row].state = QStringLiteral("sent");
            m_attachments->removeAt(row);
        } else {
            entries[row].state = QStringLiteral("failed");
            entries[row].error = tr("Upload failed. Retry or remove.");
            entries[row].opId = 0;
            m_attachments->updateEntry(row);
        }
        pumpAttachments();
        return;
    }
    finishParkedAttachment(opId, settled);
}

void MessageComposer::parkAttachments()
{
    // Rows already sent go now, to the room they were sent from.
    if (m_client && !m_roomId.isEmpty()) {
        auto &pending = m_attachments->entries();
        for (int row = 0; row < pending.size(); ++row) {
            if (pending[row].state == QLatin1String("queued")
                && pending[row].sendRequested)
                dispatchAttachment(row);
            // A row still preparing holds the rows behind it; pumpParked
            // sends them once it lands.
            if ((pending[row].posterPending || pending[row].artifactPending
                 || pending[row].variantApplyRequest != 0)
                && pending[row].sendRequested)
                break;
        }
    }
    const QList<AttachmentQueueModel::Entry> entries = m_attachments->takeAll();
    const QString key = draftKey();
    if (key.isEmpty()) {
        m_attachments->discardEntries(entries);
    } else if (!entries.isEmpty()) {
        m_parkedAttachments[key].append(entries);
        m_parkedRooms.insert(key, m_roomId);
    }
}

void MessageComposer::pumpParked(const QString &key)
{
    const auto it = m_parkedAttachments.find(key);
    const QString roomId = m_parkedRooms.value(key);
    if (it == m_parkedAttachments.end() || roomId.isEmpty())
        return;
    for (auto &entry : it.value()) {
        if (entry.posterPending || entry.artifactPending
            || entry.variantApplyRequest != 0)
            return;
        if (entry.state != QLatin1String("queued") || !entry.sendRequested)
            continue;
        dispatchEntry(entry, roomId);
        if (entry.posterPending || entry.artifactPending
            || entry.variantApplyRequest != 0)
            return;
    }
}

void MessageComposer::unparkAttachments()
{
    const QString key = draftKey();
    if (key.isEmpty())
        return;
    m_attachments->restoreEntries(m_parkedAttachments.take(key));
    m_parkedRooms.remove(key);
    pumpAttachments();
}

bool MessageComposer::finishParkedAttachment(quint64 opId, bool settled)
{
    for (auto it = m_parkedAttachments.begin(); it != m_parkedAttachments.end();
         ++it) {
        auto &entries = it.value();
        for (int row = 0; row < entries.size(); ++row) {
            auto &entry = entries[row];
            if (entry.opId != opId
                || entry.sessionGeneration != m_client->sessionGeneration())
                continue;
            if (entry.state == QLatin1String("unresolved")) {
                if (settled) {
                    m_attachments->discardEntries({entry});
                    entries.removeAt(row);
                    if (entries.isEmpty())
                        m_parkedAttachments.erase(it);
                }
                return true;
            }
            if (settled) {
                m_attachments->discardEntries({entry});
                entries.removeAt(row);
                if (entries.isEmpty())
                    m_parkedAttachments.erase(it);
            } else {
                entry.state = QStringLiteral("failed");
                entry.error = tr("Upload failed. Retry or remove.");
                entry.opId = 0;
            }
            return true;
        }
    }
    return false;
}

void MessageComposer::discardAllAttachments()
{
    ++m_dropGeneration;
    clearPasteSendPending();
    m_attachments->clearAll();
    for (const auto &entries : std::as_const(m_parkedAttachments))
        m_attachments->discardEntries(entries);
    m_parkedAttachments.clear();
    m_parkedRooms.clear();
}

void MessageComposer::setText(const QString &t)
{
    // While an edit is seeded, an editor echoing its previous text back must
    // not overwrite the message being loaded.
    if (m_text == t)
        return;
    if (m_seedingEdit) {
        m_seedEchoSwallowed = true;
        return;
    }
    const QVariantList oldRanges = mentionRanges();
    const QVariantList oldCompletions = commandCompletions();
    m_mentionRefs = mention::shiftRefs(m_mentionRefs, m_text, t);
    m_emoticonRefs = shiftEmoticonRefs(m_emoticonRefs, m_text, t);
    m_text = t;
    Q_EMIT textChanged();
    if (mentionRanges() != oldRanges)
        Q_EMIT mentionRangesChanged();
    setCommandError(QString());
    if (commandCompletions() != oldCompletions)
        Q_EMIT commandCompletionsChanged();
    updateCanSend();
    refreshTypingState();
    if (m_drafts && !m_restoringDraft && !m_roomId.isEmpty())
        m_draftDebounce.start();
}

void MessageComposer::setRoomId(const QString &r)
{
    if (m_roomId == r)
        return;
    m_draftDebounce.stop();
    saveDraftNow();
    if (!m_roomId.isEmpty()) stopTyping();
    cancelReplyOrEdit();
    m_vim->enterInsert();
    m_threadVim->enterInsert();
    parkAttachments();
    parkEmoticonRefs();
    if (!m_threadTargetRootId.isEmpty()) {
        m_threadTargetRootId.clear();
        Q_EMIT threadStateChanged();
    }
    m_draftDebounce.stop();
    m_roomId = r;
    m_slashJoinOp = 0;
    // A pending poll keeps its op: it is queued in the room it was made in and
    // the dialog waits for that answer.
    m_text.clear();
    m_mentionRefs.clear();
    restoreDraft();
    unparkAttachments();
    setCommandError(QString());
    Q_EMIT commandCompletionsChanged();
    Q_EMIT textChanged();
    Q_EMIT mentionRangesChanged();
    Q_EMIT roomIdChanged();
    updateCanSend();
}

bool MessageComposer::canSend() const
{
    return m_canSend;
}

void MessageComposer::send()
{
    sendInternal(true);
}

void MessageComposer::sendBypassingCommands()
{
    sendInternal(false);
}

QString MessageComposer::emptyEditError() const
{
    return tr("An edit cannot be empty. Delete the message instead.");
}

void MessageComposer::sendInternal(bool allowCommands)
{
    if (!m_editingEventId.isEmpty() && m_text.trimmed().isEmpty()) {
        setCommandError(emptyEditError());
        return;
    }
    if (!m_canSend || !m_client) return;
    if (!m_editingEventId.isEmpty() && m_text == m_editSeedText) {
        finishSuccessfulSend();
        return;
    }
    const mention::Expansion expansion =
        mention::expand(m_text, m_mentionRefs, m_roomMentionAllowed);
    QString body = expansion.body.trimmed();
    if (m_emojiAutoConvert
        && !(allowCommands && m_editingEventId.isEmpty() && isPlainCommand(body)))
        body = convertUnicodeShortcodesForSend(body);
    const QStringList mentionIds = expansion.userIds;

    if (allowCommands && m_editingEventId.isEmpty()) {
        const SlashCommands::Parse parsed = SlashCommands::parse(body);
        switch (parsed.kind) {
        case SlashCommands::Parse::NotACommand:
            break;
        case SlashCommands::Parse::Escaped:
            body = parsed.literalText.trimmed();
            break;
        case SlashCommands::Parse::Unknown:
            break;
        case SlashCommands::Parse::Known:
            if (executeCommand(parsed, mentionIds))
                return;
            break;
        }
    }

    if (refuseIfTooLarge(body, QString()))
        return;
    if (!m_editingEventId.isEmpty()) {
        if (body.isEmpty()) {
            setCommandError(emptyEditError());
            return;
        }
        const SlashCommands::Parse parsed = SlashCommands::parse(body);
        if (parsed.kind == SlashCommands::Parse::Known
            && parsed.name == QLatin1String("spoiler")) {
            SlashCommands::Actions actions;
            actions.send = [this](const QString &b, const QStringList &ids,
                                  const QVariantMap &spec) {
                QString editBody = b;
                QVariantMap editSpec = spec;
                applyOutgoingEmojiWith(editBody, editSpec, selectedEmoticonMap());
                m_client->editMessage(editTargetTimelineId(), m_editingEventId,
                                      editBody, ids, editSpec);
            };
            const SlashCommands::Outcome outcome =
                SlashCommands::execute(parsed, mentionIds, actions);
            if (!outcome.error.isEmpty()) {
                setCommandError(outcome.error);
                return;
            }
            finishSuccessfulSend();
            return;
        }
        QString editBody = body;
        QVariantMap editSpec;
        applyOutgoingEmojiWith(editBody, editSpec, selectedEmoticonMap());
        if (editSpec.isEmpty())
            m_client->editMessage(editTargetTimelineId(), m_editingEventId, body,
                                  mentionIds);
        else
            m_client->editMessage(editTargetTimelineId(), m_editingEventId,
                                  editBody, mentionIds, editSpec);
    } else {
        const bool captioned = takeTextAsCaption(body, mentionIds);
        recordPasteSendPending();
        const bool hold = m_undoSendSeconds > 0 && !captioned
            && !body.isEmpty() && !hasAttachments()
            && m_pasteEncodePending == 0;
        if (!hold)
            dispatchAttachments();
        if (!body.isEmpty() && !captioned) {
            if (hold) {
                beginHeldSend(body, mentionIds, QVariantMap(), true);
                finishSuccessfulSend();
                return;
            }
            sendComposed(body, mentionIds, QVariantMap());
        }
        Q_EMIT ownMessageSent();
    }
    finishSuccessfulSend();
}

void MessageComposer::sendPrepared(const QString &body, const QString &html,
                                   const QStringList &mentionUserIds)
{
    if (!m_client || m_roomId.isEmpty())
        return;
    if (body.trimmed().isEmpty()) {
        if (!m_editingEventId.isEmpty())
            setCommandError(emptyEditError());
        return;
    }
    if (!m_editingEventId.isEmpty()
        && m_text.trimmed() == m_editSeedText.trimmed()) {
        finishSuccessfulSend();
        return;
    }
    if (refuseIfTooLarge(body, html))
        return;
    const QVariantMap spec = html.isEmpty()
        ? QVariantMap{ { QStringLiteral("format"), QStringLiteral("plain") } }
        : QVariantMap{ { QStringLiteral("format"), QStringLiteral("html") },
                       { QStringLiteral("html"), html } };
    if (!m_editingEventId.isEmpty()) {
        m_client->editMessage(editTargetTimelineId(), m_editingEventId, body,
                              mentionUserIds, spec);
    } else {
        recordPasteSendPending();
        if (m_undoSendSeconds > 0 && !hasAttachments()
            && m_pasteEncodePending == 0) {
            beginHeldSend(body, mentionUserIds, spec, true);
            finishSuccessfulSend();
            return;
        }
        dispatchAttachments();
        sendComposed(body, mentionUserIds, spec);
        Q_EMIT ownMessageSent();
    }
    finishSuccessfulSend();
}

void MessageComposer::setEmoticonResolver(
    std::function<QString(const QString &)> resolve)
{
    m_emoticonResolver = std::move(resolve);
}

namespace {
QVariantMap resolveShortcodes(
    const QString &body,
    const std::function<QString(const QString &)> &resolve)
{
    QVariantMap found;
    if (!resolve || !body.contains(QLatin1Char(':')))
        return found;
    static const QRegularExpression re(
        QStringLiteral(":([a-zA-Z0-9_+-]{1,100}):"));
    auto it = re.globalMatch(body);
    while (it.hasNext()) {
        const auto m = it.next();
        const QString code = m.captured(0);
        if (found.contains(code))
            continue;
        const QString mxc = resolve(m.captured(1));
        if (mxc.startsWith(QLatin1String("mxc://")))
            found.insert(code, mxc);
    }
    return found;
}
bool insideCode(const QString &text, int at, bool openToEnd);
}

QVariantMap MessageComposer::composedMessage() const
{
    const mention::Expansion expansion =
        mention::expand(m_text, m_mentionRefs, m_roomMentionAllowed);
    QString body = expansion.body.trimmed();
    if (m_emojiAutoConvert)
        body = convertUnicodeShortcodesForSend(body);
    const auto target = sendTarget();
    return QVariantMap{
        { QStringLiteral("body"), body },
        { QStringLiteral("mentionIds"), expansion.userIds },
        { QStringLiteral("bodySpec"), QVariantMap() },
        { QStringLiteral("roomId"), m_roomId },
        { QStringLiteral("threadRootId"), target.first },
        { QStringLiteral("replyToEventId"), target.second },
    };
}

QString MessageComposer::convertUnicodeShortcodesForSend(const QString &text) const
{
    if (!m_unicodeShortcodeResolver || !text.contains(QLatin1Char(':')))
        return text;
    static const QRegularExpression re(
        QStringLiteral(":([a-zA-Z0-9_+-]{1,100}):"));
    QString out;
    out.reserve(text.size());
    int last = 0;
    auto it = re.globalMatch(text);
    while (it.hasNext()) {
        const auto m = it.next();
        const int start = m.capturedStart(0);
        if (start < last)
            continue;
        out += text.mid(last, start - last);
        const QString code = m.captured(1);
        QString emoji;
        const bool shadowedByCustomPack = customShortcodeExists(code);
        if (!shadowedByCustomPack && !insideCode(text, start, false)
            && !m_literalShortcodes.contains(code.toCaseFolded()))
            emoji = m_unicodeShortcodeResolver(code);
        if (!emoji.isEmpty()) {
            out += emoji;
            if (m_unicodeEmojiUseRecorder)
                m_unicodeEmojiUseRecorder(emoji);
        } else {
            out += m.captured(0);
        }
        last = m.capturedEnd(0);
    }
    out += text.mid(last);
    return out;
}

void MessageComposer::prepareOutgoing(QString &body, QVariantMap &bodySpec)
{
    applyOutgoingEmojiWith(body, bodySpec, selectedEmoticonMap());
    if (!m_customEmojiUseRecorder)
        return;
    QSet<QString> recorded;
    for (const EmoticonRef &ref : std::as_const(m_emoticonRefs)) {
        if (recorded.contains(ref.url) || !body.contains(ref.displayText))
            continue;
        recorded.insert(ref.url);
        m_customEmojiUseRecorder(QVariantMap{
            { QStringLiteral("url"), ref.url },
            { QStringLiteral("key"), ref.key },
            { QStringLiteral("shortcode"), ref.key },
            { QStringLiteral("body"), ref.body },
            { QStringLiteral("isEmoticon"), true },
        });
    }
}

void MessageComposer::sendComposed(const QString &body,
                                   const QStringList &mentionIds,
                                   const QVariantMap &bodySpecIn)
{
    if (!m_client || body.isEmpty())
        return;
    QString outBody = body;
    QVariantMap bodySpec = bodySpecIn;
    prepareOutgoing(outBody, bodySpec);
    sendComposedTo(m_roomId, m_threadRootId, sendThreadRootId(),
                   m_replyingToEventId, outBody, mentionIds, bodySpec);
}

void MessageComposer::sendComposedTo(const QString &roomId,
                                     const QString &threadRootId,
                                     const QString &threadRoot,
                                     const QString &replyToEventId,
                                     const QString &body,
                                     const QStringList &mentionIds,
                                     const QVariantMap &bodySpec)
{
    if (!m_client || body.isEmpty())
        return;
    if (!threadRootId.isEmpty()) {
        m_client->sendThreadReplyTo(roomId, threadRootId, QString(), body,
                                    mentionIds, bodySpec);
    } else if (!threadRoot.isEmpty()) {
        const QString inReplyTo =
            replyToEventId == threadRoot ? QString() : replyToEventId;
        m_client->sendThreadReplyTo(roomId, threadRoot, inReplyTo, body,
                                    mentionIds, bodySpec);
    } else if (!replyToEventId.isEmpty()) {
        m_client->sendReply(roomId, replyToEventId, body, mentionIds, bodySpec);
    } else {
        m_client->sendTextMessage(roomId, body, mentionIds, bodySpec);
    }
}

// The size the event's content would serialize to, measured on real JSON and
// not on the character count (multi-byte text and escapes both widen it). An
// edit carries the text twice, as the fallback body and inside m.new_content.
qsizetype MessageComposer::serializedContentBytes(const QString &body,
                                                  const QString &html,
                                                  bool edit)
{
    QJsonObject content{ { QStringLiteral("msgtype"), QStringLiteral("m.text") },
                         { QStringLiteral("body"), body } };
    if (!html.isEmpty()) {
        content.insert(QStringLiteral("format"),
                       QStringLiteral("org.matrix.custom.html"));
        content.insert(QStringLiteral("formatted_body"), html);
    }
    const qsizetype once =
        QJsonDocument(content).toJson(QJsonDocument::Compact).size();
    return edit ? once * 2 : once;
}

// Refuses a message the server would reject, before anything is sent or
// cleared: the text stays in the composer with the reason beside it, where a
// failed echo would only offer Retry and Cancel and Cancel loses the text.
bool MessageComposer::refuseIfTooLarge(const QString &body, const QString &html)
{
    const qsizetype bytes = serializedContentBytes(
        body, html, !m_editingEventId.isEmpty());
    if (bytes <= kMaxEventContentBytes)
        return false;
    setCommandError(
        tr("This message is too long to send (%1 KB; the limit is about %2 KB). "
           "Shorten it or split it into several messages.")
            .arg((bytes + 1023) / 1024)
            .arg(kMaxEventContentBytes / 1024));
    return true;
}

void MessageComposer::finishSuccessfulSend()
{
    const bool wasEditing = !m_editingEventId.isEmpty();
    stopTyping();
    cancelReplyOrEdit();
    if (!wasEditing)
        clear();
}

bool MessageComposer::executeCommand(const SlashCommands::Parse &parsed,
                                     const QStringList &mentionIds)
{
    SlashCommands::Actions actions;
    actions.send = [this](const QString &body, const QStringList &ids,
                          const QVariantMap &spec) {
        sendComposed(body, ids, spec);
        Q_EMIT ownMessageSent();
    };
    actions.join = [this](const QString &target) {
        m_slashJoinOp = m_client->joinRoomByIdOrAlias(target, QStringList());
        if (m_slashJoinOp == 0) {
            setCommandError(joinerror::describe(
                m_client->supportsJoinByAddress() ? QStringLiteral("network")
                                                  : QStringLiteral("unsupported")));
        }
    };
    actions.invite = [this](const QString &userId) {
        m_client->inviteUsers(m_roomId, { userId });
    };
    actions.kick = [this](const QString &userId, const QString &reason) {
        m_client->kickUser(m_roomId, userId, reason);
    };
    actions.ban = [this](const QString &userId, const QString &reason) {
        m_client->banUser(m_roomId, userId, reason);
    };
    actions.unban = [this](const QString &userId, const QString &reason) {
        m_client->unbanUser(m_roomId, userId, reason);
    };
    actions.setTopic = [this](const QString &topic) {
        m_client->setRoomTopic(m_roomId, topic);
    };
    actions.setRoomName = [this](const QString &name) {
        m_client->setRoomName(m_roomId, name);
    };
    actions.setDisplayName = [this](const QString &name) {
        Q_EMIT displayNameChangeRequested(name);
    };
    actions.toggleComposerMode = [this] {
        Q_EMIT composerModeToggleRequested();
        clear();
    };
    actions.clearComposer = [this] {
        ++m_dropGeneration;
        clearPasteSendPending();
        if (m_attachments)
            m_attachments->clearAll();
        stopTyping();
        cancelReplyOrEdit();
        clear();
    };

    const SlashCommands::Outcome outcome =
        SlashCommands::execute(parsed, mentionIds, actions);
    if (!outcome.error.isEmpty()) {
        setCommandError(outcome.error,true);
        return true;
    }
    if (outcome.retireDraft)
        finishSuccessfulSend();
    return true;
}

QVariantList MessageComposer::commandCompletions() const
{
    QVariantList out;
    if (!m_editingEventId.isEmpty())
        return out;
    const QList<SlashCommands::Command> matches =
        SlashCommands::completions(m_text);
    for (const SlashCommands::Command &command : matches) {
        const bool enabled = command.permissionKey.isEmpty()
            || m_commandPermissions.value(command.permissionKey, true).toBool();
        out.append(QVariantMap{
            { QStringLiteral("name"), command.name },
            { QStringLiteral("argsHint"), command.argsHint },
            { QStringLiteral("description"), command.description },
            { QStringLiteral("enabled"), enabled },
            { QStringLiteral("requiresArgs"), command.requiresArgs },
            { QStringLiteral("exact"),
              m_text.mid(1).compare(command.name, Qt::CaseInsensitive) == 0 },
        });
    }
    return out;
}

void MessageComposer::setCommandPermissions(const QVariantMap &permissions)
{
    if (m_commandPermissions == permissions)
        return;
    m_commandPermissions = permissions;
    Q_EMIT commandPermissionsChanged();
    Q_EMIT commandCompletionsChanged();
}

void MessageComposer::setCommandError(const QString &error, bool bypassable)
{
    if (m_commandError == error && m_commandErrorBypassable == bypassable)
        return;
    m_commandError = error;
    m_commandErrorBypassable = bypassable;
    Q_EMIT commandErrorChanged();
}

void MessageComposer::setEmoticonSearch(
    std::function<QVariantList(const QString &, int)> search)
{
    m_emoticonSearch = std::move(search);
}

void MessageComposer::setUnicodeEmojiSearch(
    std::function<QVariantList(const QString &, int)> search)
{
    m_unicodeEmojiSearch = std::move(search);
}

void MessageComposer::setUnicodeEmojiUseRecorder(
    std::function<void(const QString &)> record)
{
    m_unicodeEmojiUseRecorder = std::move(record);
}

void MessageComposer::setUnicodeShortcodeResolver(
    std::function<QString(const QString &)> resolve)
{
    m_unicodeShortcodeResolver = std::move(resolve);
}

void MessageComposer::setEmojiAutoConvertEnabled(bool enabled)
{
    m_emojiAutoConvert = enabled;
}

namespace {
QPair<int, int> emojiTokenAt(const QString &text, int cursor)
{
    if (cursor < 0 || cursor > text.size())
        return { -1, 0 };
    int i = cursor;
    while (i > 0) {
        const QChar c = text.at(i - 1);
        if (c == QLatin1Char(':'))
            break;
        if (!(c.isLetterOrNumber() || c == QLatin1Char('_')
              || c == QLatin1Char('-') || c == QLatin1Char('+')))
            return { -1, 0 };
        --i;
    }
    if (i == 0 || text.at(i - 1) != QLatin1Char(':'))
        return { -1, 0 };
    const int colon = i - 1;
    if (colon > 0) {
        const QChar before = text.at(colon - 1);
        if (!(before.isSpace() || before == QLatin1Char('(')
              || before == QLatin1Char('[') || before == QLatin1Char('{')))
            return { -1, 0 };
    }
    return { colon, cursor - colon };
}

int runLength(const QString &text, int at, int end, QChar c)
{
    int e = at;
    while (e < end && text.at(e) == c)
        ++e;
    return e - at;
}

// Fence opener per CommonMark: up to three spaces, then >= 3 backticks or
// tildes; a backtick fence's info string may not contain a backtick.
int fenceRun(const QString &text, int lineStart, int lineEnd, QChar *marker)
{
    int i = lineStart;
    while (i < lineEnd && i - lineStart < 3 && text.at(i) == QLatin1Char(' '))
        ++i;
    if (i >= lineEnd)
        return 0;
    const QChar c = text.at(i);
    if (c != QLatin1Char('`') && c != QLatin1Char('~'))
        return 0;
    const int run = runLength(text, i, lineEnd, c);
    if (run < 3)
        return 0;
    if (c == QLatin1Char('`')
        && QStringView(text).mid(i + run, lineEnd - i - run).contains(c))
        return 0;
    *marker = c;
    return run;
}

// Code spans of one paragraph: a backtick run closes only on a run of the
// same length; a backslash-escaped backtick opens nothing. With `openToEnd`
// (live typing) an unclosed run is treated as a span still being written.
void codeSpans(const QString &text, int from, int to, bool openToEnd,
               QList<QPair<int, int>> &out)
{
    int i = from;
    while (i < to) {
        const QChar c = text.at(i);
        if (c == QLatin1Char('\\')) {
            i += 2;
            continue;
        }
        if (c != QLatin1Char('`')) {
            ++i;
            continue;
        }
        const int len = runLength(text, i, to, c);
        int j = i + len;
        int close = -1;
        while (j < to) {
            if (text.at(j) != c) {
                ++j;
                continue;
            }
            const int run = runLength(text, j, to, c);
            if (run == len) {
                close = j + run;
                break;
            }
            j += run;
        }
        if (close < 0) {
            if (openToEnd) {
                out.append({ i, to });
                return;
            }
            i += len;
            continue;
        }
        out.append({ i, close });
        i = close;
    }
}

// What a Markdown renderer shows verbatim: fenced blocks (an unclosed one runs
// to the end) and code spans, which never cross a fence or a blank line.
QList<QPair<int, int>> codeRanges(const QString &text, bool openToEnd)
{
    QList<QPair<int, int>> out;
    const int n = text.size();
    int inlineStart = 0;
    int line = 0;
    while (line <= n) {
        int eol = text.indexOf(QLatin1Char('\n'), line);
        if (eol < 0)
            eol = n;
        QChar marker;
        const int open = fenceRun(text, line, eol, &marker);
        if (open > 0) {
            codeSpans(text, inlineStart, line, openToEnd, out);
            int end = n;
            for (int next = eol + 1; next <= n;) {
                int nextEol = text.indexOf(QLatin1Char('\n'), next);
                if (nextEol < 0)
                    nextEol = n;
                QChar closeMarker;
                const int close = fenceRun(text, next, nextEol, &closeMarker);
                if (close >= open && closeMarker == marker
                    && QStringView(text).mid(next, nextEol - next).trimmed().size()
                        == close) {
                    end = nextEol;
                    break;
                }
                next = nextEol + 1;
            }
            out.append({ line, end });
            line = end + 1;
            inlineStart = line;
            continue;
        }
        if (QStringView(text).mid(line, eol - line).trimmed().isEmpty()) {
            codeSpans(text, inlineStart, line, openToEnd, out);
            inlineStart = eol + 1;
        }
        line = eol + 1;
    }
    if (inlineStart < n)
        codeSpans(text, inlineStart, n, openToEnd, out);
    return out;
}

bool insideCode(const QString &text, int at, bool openToEnd)
{
    for (const auto &range : codeRanges(text, openToEnd)) {
        if (range.first <= at && at < range.second)
            return true;
    }
    return false;
}

QPair<int, int> completeShortcodeEndingAt(const QString &text, int end)
{
    if (end < 3 || end > text.size() || text.at(end - 1) != QLatin1Char(':'))
        return { -1, 0 };
    const int closeColon = end - 1;
    int i = closeColon;
    while (i > 0) {
        const QChar c = text.at(i - 1);
        if (c == QLatin1Char(':'))
            break;
        if (!(c.isLetterOrNumber() || c == QLatin1Char('_')
              || c == QLatin1Char('-') || c == QLatin1Char('+')))
            return { -1, 0 };
        --i;
    }
    if (i == 0 || i == closeColon || text.at(i - 1) != QLatin1Char(':'))
        return { -1, 0 };
    const int openColon = i - 1;
    if (openColon > 0) {
        const QChar before = text.at(openColon - 1);
        if (!(before.isSpace() || before == QLatin1Char('(')
              || before == QLatin1Char('[') || before == QLatin1Char('{')))
            return { -1, 0 };
    }
    return { openColon, end - openColon };
}
}

namespace {
constexpr int kUnicodeMinQueryChars = 2;
constexpr int kMaxEmojiCompletions = 12;
}

QVariantList MessageComposer::emojiCompletionsAt(int cursorPos) const
{
    return emojiCompletionsForText(m_text, cursorPos);
}

QVariantList MessageComposer::emojiCompletionsForText(const QString &text,
                                                      int cursorPos) const
{
    QVariantList out;
    if (!m_emoticonSearch && !m_unicodeEmojiSearch)
        return out;
    const auto token = emojiTokenAt(text, cursorPos);
    if (token.first < 0)
        return out;
    const QString prefix = text.mid(token.first + 1, token.second - 1);
    if (prefix.isEmpty() || insideCode(text, token.first, true))
        return out;
    if (m_emoticonSearch)
        out = m_emoticonSearch(prefix, kMaxEmojiCompletions);
    if (m_unicodeEmojiSearch && prefix.size() >= kUnicodeMinQueryChars
        && out.size() < kMaxEmojiCompletions) {
        const QVariantList unicodeMatches =
            m_unicodeEmojiSearch(prefix, kMaxEmojiCompletions - out.size());
        for (const QVariant &row : unicodeMatches)
            out.append(row);
    }
    return out;
}

QVariantMap MessageComposer::emojiCompletionEdit(const QString &text,
                                                int cursorPos,
                                                const QVariantMap &entry)
{
    const auto token = emojiTokenAt(text, cursorPos);
    const bool unicode =
        entry.value(QStringLiteral("kind")).toString() == QLatin1String("unicode");
    const QString value = unicode
        ? entry.value(QStringLiteral("emoji")).toString()
        : entry.value(QStringLiteral("shortcode")).toString();
    if (token.first < 0 || value.isEmpty())
        return {};
    const QString replacement = unicode
        ? value + QStringLiteral(" ")
        : QLatin1Char(':') + value + QStringLiteral(": ");
    if (unicode && m_unicodeEmojiUseRecorder)
        m_unicodeEmojiUseRecorder(value);
    const QString url = entry.value(QStringLiteral("url")).toString();
    if (!unicode && url.startsWith(QLatin1String("mxc://"))) {
        m_threadEmoticonChoices[m_threadDraftKey ? m_threadDraftKey() : QString()].insert(
            QLatin1Char(':') + value + QLatin1Char(':'),
            QVariantMap{ { QStringLiteral("url"), url },
                         { QStringLiteral("body"),
                           entry.value(QStringLiteral("body")).toString() } });
    }
    return QVariantMap{
        { QStringLiteral("start"), token.first },
        { QStringLiteral("length"), token.second },
        { QStringLiteral("replacement"), replacement },
        { QStringLiteral("cursor"), token.first + replacement.length() },
    };
}

QVariantMap MessageComposer::shortcodeAutoConvertEdit(const QString &text,
                                                     int cursorPos)
{
    if (!m_emojiAutoConvert || !m_unicodeShortcodeResolver)
        return {};
    if (cursorPos < 1 || cursorPos > text.size())
        return {};
    if (text.at(cursorPos - 1) != QLatin1Char(' '))
        return {};
    const auto token = completeShortcodeEndingAt(text, cursorPos - 1);
    if (token.first < 0 || insideCode(text, token.first, true))
        return {};
    const QString code = text.mid(token.first + 1, token.second - 2);
    if (customShortcodeExists(code) || m_literalShortcodes.contains(code.toCaseFolded()))
        return {};
    const QString emoji = m_unicodeShortcodeResolver(code);
    if (emoji.isEmpty())
        return {};
    if (m_unicodeEmojiUseRecorder)
        m_unicodeEmojiUseRecorder(emoji);
    return QVariantMap{
        { QStringLiteral("start"), token.first },
        { QStringLiteral("length"), token.second },
        { QStringLiteral("replacement"), emoji },
        { QStringLiteral("cursor"), token.first + emoji.length() + 1 },
    };
}

void MessageComposer::applyOutgoingEmoji(QString &body,
                                         QVariantMap &bodySpec) const
{
    applyOutgoingEmojiWith(body, bodySpec,
                           m_threadEmoticonChoices.take(
                               m_threadDraftKey ? m_threadDraftKey() : QString()));
}

void MessageComposer::applyOutgoingEmojiWith(QString &body,
                                             QVariantMap &bodySpec,
                                             const QVariantMap &selected) const
{
    if (bodySpec.remove(QStringLiteral("literal")) > 0)
        return;
    if (m_emojiAutoConvert && !bodySpec.contains(QStringLiteral("format")))
        body = convertUnicodeShortcodesForSend(body);
    QVariantMap emoticons = resolveShortcodes(body, m_emoticonResolver);
    for (auto it = selected.cbegin(); it != selected.cend(); ++it) {
        if (body.contains(it.key()))
            emoticons.insert(it.key(), it.value());
    }
    if (emoticons.isEmpty())
        return;
    if (!bodySpec.contains(QStringLiteral("format")))
        bodySpec.insert(QStringLiteral("format"), QStringLiteral("markdown"));
    bodySpec.insert(QStringLiteral("emoticons"), emoticons);
}

int MessageComposer::acceptEmojiCompletionAt(int cursorPos,
                                             const QString &shortcode)
{
    const auto token = emojiTokenAt(m_text, cursorPos);
    if (token.first < 0 || shortcode.isEmpty())
        return -1;
    const QString replacement =
        QLatin1Char(':') + shortcode + QStringLiteral(": ");
    QString next = m_text;
    next.replace(token.first, token.second, replacement);
    setText(next);
    return token.first + replacement.length();
}

int MessageComposer::acceptEmoticonCompletionAt(int cursorPos,
                                                const QVariantMap &entry)
{
    const QString key = entry.value(QStringLiteral("key"),
                                    entry.value(QStringLiteral("shortcode")))
                            .toString();
    const QString url = entry.value(QStringLiteral("url")).toString();
    const auto token = emojiTokenAt(m_text, cursorPos);
    if (token.first < 0 || key.isEmpty() || !url.startsWith(QLatin1String("mxc://")))
        return -1;
    const QString code = QLatin1Char(':') + key + QLatin1Char(':');
    QString next = m_text;
    next.replace(token.first, token.second, code + QLatin1Char(' '));
    setText(next);
    EmoticonRef ref;
    ref.displayText = code;
    ref.url = url;
    ref.body = entry.value(QStringLiteral("body")).toString();
    ref.key = key;
    ref.start = token.first;
    ref.length = code.length();
    for (EmoticonRef &existing : m_emoticonRefs) {
        if (existing.displayText == code) {
            existing.url = ref.url;
            existing.body = ref.body;
        }
    }
    m_emoticonRefs.append(ref);
    return token.first + code.length() + 1;
}

bool MessageComposer::bindEmoticonAt(int start, const QVariantMap &entry)
{
    const QString key = entry.value(QStringLiteral("key"),
                                    entry.value(QStringLiteral("shortcode")))
                            .toString();
    const QString url = entry.value(QStringLiteral("url")).toString();
    if (key.isEmpty() || !url.startsWith(QLatin1String("mxc://")))
        return false;
    const QString code = QLatin1Char(':') + key + QLatin1Char(':');
    if (start < 0 || m_text.mid(start, code.length()) != code)
        return false;
    for (EmoticonRef &existing : m_emoticonRefs) {
        if (existing.displayText == code) {
            existing.url = url;
            existing.body = entry.value(QStringLiteral("body")).toString();
        }
    }
    EmoticonRef ref;
    ref.displayText = code;
    ref.url = url;
    ref.body = entry.value(QStringLiteral("body")).toString();
    ref.key = key;
    ref.start = start;
    ref.length = code.length();
    m_emoticonRefs.append(ref);
    return true;
}

bool MessageComposer::customShortcodeExists(const QString &code) const
{
    const QString text = QLatin1Char(':') + code + QLatin1Char(':');
    for (const EmoticonRef &ref : m_emoticonRefs) {
        if (ref.displayText == text)
            return true;
    }
    if (m_emoticonResolver && !m_emoticonResolver(code).isEmpty())
        return true;
    if (m_emoticonSearch) {
        for (const QVariant &row : m_emoticonSearch(code, kMaxEmojiCompletions)) {
            const QVariantMap map = row.toMap();
            if (map.value(QStringLiteral("kind")).toString() == QLatin1String("unicode"))
                continue;
            const QString key = map.value(QStringLiteral("key"),
                                          map.value(QStringLiteral("shortcode"))).toString();
            if (key == code)
                return true;
        }
    }
    return false;
}

QVariantList MessageComposer::selectedEmoticons() const
{
    QVariantList out;
    for (const EmoticonRef &ref : m_emoticonRefs) {
        out.append(QVariantMap{
            { QStringLiteral("text"), ref.displayText },
            { QStringLiteral("url"), ref.url },
            { QStringLiteral("body"), ref.body },
            { QStringLiteral("key"), ref.key },
            { QStringLiteral("start"), ref.start },
            { QStringLiteral("length"), ref.length },
        });
    }
    return out;
}

QVariantMap MessageComposer::selectedEmoticonMap() const
{
    QVariantMap out;
    for (const EmoticonRef &ref : m_emoticonRefs) {
        out.insert(ref.displayText, QVariantMap{
            { QStringLiteral("url"), ref.url },
            { QStringLiteral("body"), ref.body },
        });
    }
    return out;
}

QList<MessageComposer::EmoticonRef>
MessageComposer::emoticonRefsFromHtml(const QString &text,
                                      const QString &sanitizedHtml)
{
    QList<EmoticonRef> refs;
    if (sanitizedHtml.isEmpty() || text.isEmpty())
        return refs;
    static const QRegularExpression img(
        QStringLiteral("<img data-mx-emoticon src=\"(mxc://[^\"]+)\"([^>]*)>"));
    static const QRegularExpression altAttr(QStringLiteral(" alt=\"([^\"]*)\""));
    static const QRegularExpression titleAttr(QStringLiteral(" title=\"([^\"]*)\""));
    const auto unescape = [](QString v) {
        v.replace(QLatin1String("&quot;"), QLatin1String("\""));
        v.replace(QLatin1String("&lt;"), QLatin1String("<"));
        v.replace(QLatin1String("&gt;"), QLatin1String(">"));
        v.replace(QLatin1String("&#39;"), QLatin1String("'"));
        v.replace(QLatin1String("&amp;"), QLatin1String("&"));
        return v;
    };
    qsizetype from = 0;
    auto it = img.globalMatch(sanitizedHtml);
    while (it.hasNext()) {
        const QRegularExpressionMatch m = it.next();
        const QString attrs = m.captured(2);
        QString key = unescape(titleAttr.match(attrs).captured(1));
        const QString alt = unescape(altAttr.match(attrs).captured(1));
        if (key.isEmpty())
            key = alt;
        if (key.size() > 2 && key.startsWith(QLatin1Char(':'))
            && key.endsWith(QLatin1Char(':')))
            key = key.mid(1, key.size() - 2);
        if (key.isEmpty())
            continue;
        const QString code = QLatin1Char(':') + key + QLatin1Char(':');
        const qsizetype at = text.indexOf(code, from);
        if (at < 0)
            continue;
        EmoticonRef ref;
        ref.displayText = code;
        ref.url = unescape(m.captured(1));
        ref.body = (alt == key) ? QString() : alt;
        ref.key = key;
        ref.start = int(at);
        ref.length = int(code.size());
        refs.append(ref);
        from = at + code.size();
    }
    return refs;
}

QList<MessageComposer::EmoticonRef>
MessageComposer::shiftEmoticonRefs(const QList<EmoticonRef> &refs,
                                   const QString &oldText,
                                   const QString &newText)
{
    if (refs.isEmpty())
        return {};
    QList<mention::MentionRef> ranges;
    ranges.reserve(refs.size());
    for (int i = 0; i < refs.size(); ++i) {
        mention::MentionRef r;
        r.userId = QString::number(i);
        r.displayText = refs.at(i).displayText;
        r.start = refs.at(i).start;
        r.length = refs.at(i).length;
        ranges.append(r);
    }
    QList<EmoticonRef> out;
    for (const mention::MentionRef &moved :
         mention::shiftRefs(ranges, oldText, newText)) {
        EmoticonRef ref = refs.at(moved.userId.toInt());
        ref.start = moved.start;
        out.append(ref);
    }
    return out;
}

int MessageComposer::acceptUnicodeEmojiCompletionAt(int cursorPos,
                                                    const QString &emoji)
{
    const auto token = emojiTokenAt(m_text, cursorPos);
    if (token.first < 0 || emoji.isEmpty())
        return -1;
    const QString replacement = emoji + QStringLiteral(" ");
    QString next = m_text;
    next.replace(token.first, token.second, replacement);
    setText(next);
    if (m_unicodeEmojiUseRecorder)
        m_unicodeEmojiUseRecorder(emoji);
    return token.first + replacement.length();
}

int MessageComposer::maybeAutoConvertShortcodeBeforeCursor(int cursorPos)
{
    if (!m_emojiAutoConvert || !m_unicodeShortcodeResolver)
        return -1;
    if (cursorPos < 1 || cursorPos > m_text.size())
        return -1;
    if (m_text.at(cursorPos - 1) != QLatin1Char(' ') || isPlainCommand(m_text))
        return -1;
    const auto token = completeShortcodeEndingAt(m_text, cursorPos - 1);
    if (token.first < 0 || insideCode(m_text, token.first, true))
        return -1;
    const QString code = m_text.mid(token.first + 1, token.second - 2);
    if (customShortcodeExists(code) || m_literalShortcodes.contains(code.toCaseFolded()))
        return -1;
    const QString emoji = m_unicodeShortcodeResolver(code);
    if (emoji.isEmpty())
        return -1;
    QString next = m_text;
    next.replace(token.first, token.second, emoji);
    setText(next);
    if (m_unicodeEmojiUseRecorder)
        m_unicodeEmojiUseRecorder(emoji);
    m_lastAutoConvert = { token.first, QLatin1Char(':') + code + QLatin1Char(':'), emoji,
                          token.first + int(emoji.length()) + 1 };
    return m_lastAutoConvert.cursor;
}

int MessageComposer::undoShortcodeAutoConvert(int cursorPos)
{
    const AutoConvert last = std::exchange(m_lastAutoConvert, AutoConvert{});
    if (last.original.isEmpty() || cursorPos != last.cursor
        || m_text.mid(last.start, last.emoji.length()) != last.emoji)
        return -1;
    keepShortcodeLiteral(last.original.mid(1, last.original.length() - 2));
    QString next = m_text;
    next.replace(last.start, last.emoji.length(), last.original);
    setText(next);
    return last.start + int(last.original.length()) + 1;
}

void MessageComposer::keepShortcodeLiteral(const QString &code)
{
    if (!code.isEmpty())
        m_literalShortcodes.insert(code.toCaseFolded());
}

bool MessageComposer::isPlainCommand(const QString &text)
{
    const SlashCommands::Parse parsed = SlashCommands::parse(text);
    return parsed.kind == SlashCommands::Parse::Known
        && parsed.name == QLatin1String("plain");
}

int MessageComposer::acceptCommandCompletion(const QString &name)
{
    if (!SlashCommands::find(name))
        return -1;
    const QString newText = QLatin1Char('/') + name + QLatin1Char(' ');
    setText(newText);
    return newText.length();
}

void MessageComposer::clear()
{
    m_draftDebounce.stop();
    if (m_drafts && !m_roomId.isEmpty())
        m_drafts->clear(draftKey());
    m_mentionRefs.clear();
    m_emoticonRefs.clear();
    m_emoticonRefsByKey.remove(draftKey());
    Q_EMIT mentionRangesChanged();
    if (m_text.isEmpty()) return;
    m_text.clear();
    Q_EMIT textChanged();
    updateCanSend();
    refreshTypingState();
}

void MessageComposer::reloadDraft()
{
    if (m_restoringDraft || m_roomId.isEmpty() || !m_drafts)
        return;
    m_draftDebounce.stop();
    m_text.clear();
    m_mentionRefs.clear();
    restoreDraft();
}

void MessageComposer::preserveDraft()
{
    if (m_roomId.isEmpty() || !m_editingEventId.isEmpty())
        return;
    m_draftDebounce.stop();
    saveDraftNow();
}

bool MessageComposer::restoreDraftVersion(const QString &draftKey,
                                          int versionIndex)
{
    if (!m_drafts)
        return false;
    if (draftKey != this->draftKey())
        return m_drafts->restoreVersion(draftKey, versionIndex);
    if (!m_editingEventId.isEmpty())
        return false;
    m_draftDebounce.stop();
    if (!m_drafts->restoreVersionPreserving(draftKey, m_roomId,
                                            currentDraft(), versionIndex))
        return false;
    reloadDraft();
    return true;
}

QVariantMap MessageComposer::mentionTokenAt(const QString &text,
                                            int cursorPos) const
{
    const mention::Token tok = mention::activeToken(text, cursorPos);
    QVariantMap out;
    if (!tok.active) {
        out.insert(QStringLiteral("active"), false);
        return out;
    }
    const int tokEnd = qBound(0, cursorPos, text.length());
    for (const mention::MentionRef &ref : m_mentionRefs) {
        const int rs = ref.start;
        const int re = ref.start + ref.length;
        if (tok.start < re && rs < tokEnd) {
            out.insert(QStringLiteral("active"), false);
            return out;
        }
    }
    out.insert(QStringLiteral("active"), true);
    out.insert(QStringLiteral("start"), tok.start);
    out.insert(QStringLiteral("query"), tok.query);
    return out;
}

int MessageComposer::insertMention(const QString &userId,
                                   const QString &displayName, int tokenStart,
                                   int cursorPos)
{
    if (userId.isEmpty())
        return cursorPos;
    const mention::InsertResult res = mention::buildInsertion(
        m_text, tokenStart, cursorPos, userId, displayName);
    m_mentionRefs = mention::shiftRefs(m_mentionRefs, m_text, res.text);
    m_mentionRefs.append(res.ref);
    m_text = res.text;
    Q_EMIT textChanged();
    Q_EMIT mentionRangesChanged();
    updateCanSend();
    refreshTypingState();
    if (m_drafts && !m_restoringDraft && !m_roomId.isEmpty())
        m_draftDebounce.start();
    return res.cursorPos;
}

void MessageComposer::requestQuote(const QString &text)
{
    if (!text.isEmpty())
        Q_EMIT quoteInsertRequested(text);
}

void MessageComposer::beginReply(const QString &eventId,
                                  const QString &sender,
                                  const QString &preview,
                                  const QString &mediaKey,
                                  const QString &threadRootId)
{
    // A reply must never adopt the edited body as its draft text.
    if (!m_editingEventId.isEmpty())
        cancelReplyOrEdit();
    m_editingEventId.clear();
    m_editSeedText.clear();
    m_editSeedHtml.clear();
    m_editPreview.clear();
    m_editingTimelineId.clear();
    Q_EMIT editStateChanged();
    m_replyingToEventId = eventId;
    m_replyingToSender  = sender;
    m_replyingToPreview = preview;
    m_replyingToMediaKey = mediaKey;
    Q_EMIT replyStateChanged();
    if (m_replyThreadRootId != threadRootId) {
        m_replyThreadRootId = threadRootId;
        Q_EMIT threadStateChanged();
    }
    if (m_drafts && !m_restoringDraft && !m_roomId.isEmpty())
        m_draftDebounce.start();
}

namespace {
// A message that is one /spoiler span reopens as "/spoiler <text>" so saving
// keeps it hidden; a partly hidden one has no editable form here.
enum class SpoilerShape { None, Whole, Partial };

SpoilerShape spoilerShapeOf(const QString &sanitizedHtml, QString *inner)
{
    static const QRegularExpression open(
        QStringLiteral("<a href=\"spoiler:toggle\"[^>]*><span[^>]*>"));
    static const QString close = QStringLiteral("</span></a>");
    const QString html = sanitizedHtml.trimmed();
    const qsizetype count = html.count(open);
    if (count == 0)
        return SpoilerShape::None;
    const QRegularExpressionMatch m = open.match(html);
    if (count > 1 || m.capturedStart() != 0)
        return SpoilerShape::Partial;
    // The spoiler's own </span> must be the one that ends the message.
    static const QRegularExpression span(QStringLiteral("<(/?)span\\b[^>]*>"));
    int depth = 1;
    auto it = span.globalMatch(html, m.capturedEnd());
    while (it.hasNext()) {
        const QRegularExpressionMatch tag = it.next();
        depth += tag.captured(1).isEmpty() ? 1 : -1;
        if (depth > 0)
            continue;
        if (tag.capturedStart() != html.size() - close.size()
            || !html.endsWith(close))
            return SpoilerShape::Partial;
        *inner = html.mid(m.capturedEnd(), tag.capturedStart() - m.capturedEnd());
        return SpoilerShape::Whole;
    }
    return SpoilerShape::Partial;
}
}

void MessageComposer::beginEdit(const QString &eventId,
                                 const QString &currentBody,
                                 const QString &sanitizedHtml,
                                 const QString &timelineId)
{
    QString spoilerInner;
    const SpoilerShape spoiler = spoilerShapeOf(sanitizedHtml, &spoilerInner);
    if (spoiler == SpoilerShape::Partial) {
        setCommandError(tr("Part of this message is hidden as a spoiler, so it "
                           "cannot be edited here."));
        return;
    }
    const bool wasEditing = !m_editingEventId.isEmpty();
    if (!wasEditing) {
        m_draftDebounce.stop();
        saveDraftNow();
    }
    m_editingTimelineId = MatrixClient::isContextTimelineId(timelineId)
        ? MatrixClient::threadTimelineRoomId(timelineId) : timelineId;
    m_replyingToEventId.clear();
    m_replyingToSender.clear();
    m_replyingToPreview.clear();
    m_replyingToMediaKey.clear();
    m_replyThreadRootId.clear();
    Q_EMIT replyStateChanged();
    m_threadRootId.clear();
    m_threadPreview.clear();
    Q_EMIT threadStateChanged();
    m_editingEventId = eventId;
    const QScopedValueRollback<bool> seeding(m_seedingEdit, true);
    // The formatted body is the message; the plain body may be a fallback
    // ("[Spoiler]", another client's summary) that would replace it.
    QString seedBody = currentBody;
    QString seedHtml = sanitizedHtml;
    QString prefix;
    if (spoiler == SpoilerShape::Whole) {
        prefix = QStringLiteral("/spoiler ");
        seedHtml = spoilerInner;
        seedBody = RichComposition::plainTextOfSanitizedHtml(spoilerInner);
    } else if (!sanitizedHtml.isEmpty()
               && !RichComposition::markdownShowsAs(currentBody, sanitizedHtml)) {
        seedBody = RichComposition::markdownOfSanitizedHtml(sanitizedHtml);
    }
    const mention::Recovery recovered = mention::recoverFromBody(seedBody);
    // A /spoiler's text is sent verbatim, so it is never seeded as Markdown.
    const QString formatted = prefix.isEmpty()
        ? RichComposition::markdownFromSanitizedHtml(seedHtml, recovered.text)
        : QString();
    m_text = formatted.isEmpty() ? recovered.text : formatted;
    m_mentionRefs = recovered.refs;
    if (m_mentionRefs.isEmpty() && !seedHtml.isEmpty())
        m_mentionRefs = mention::refsFromSanitizedHtml(m_text, seedHtml);
    m_text.prepend(prefix);
    for (mention::MentionRef &ref : m_mentionRefs)
        ref.start += prefix.size();
    m_editSeedText = m_text;
    m_editSeedHtml = sanitizedHtml;
    m_editPreview = sanitizedHtml.isEmpty()
        ? recovered.text
        : RichComposition::plainTextOfSanitizedHtml(sanitizedHtml);
    if (!wasEditing)
        parkEmoticonRefs();
    m_emoticonRefs = emoticonRefsFromHtml(m_text, seedHtml);
    Q_EMIT editStateChanged();
    // Text first: ranges announced over the editor's old text made it write
    // that text (empty) back over the seed.
    Q_EMIT textChanged();
    Q_EMIT mentionRangesChanged();
    if (std::exchange(m_seedEchoSwallowed, false))
        Q_EMIT textChanged(); // an editor that echoed during the load resyncs
    updateCanSend();
}

void MessageComposer::beginThreadReply(const QString &rootEventId,
                                        const QString &preview)
{
    if (!m_editingEventId.isEmpty())
        cancelReplyOrEdit();
    m_editingEventId.clear();
    m_editSeedText.clear();
    m_editSeedHtml.clear();
    m_editPreview.clear();
    m_editingTimelineId.clear();
    Q_EMIT editStateChanged();
    m_replyingToEventId.clear();
    m_replyingToSender.clear();
    m_replyingToPreview.clear();
    m_replyingToMediaKey.clear();
    m_replyThreadRootId.clear();
    Q_EMIT replyStateChanged();
    m_threadRootId  = rootEventId;
    m_threadPreview = preview;
    Q_EMIT threadStateChanged();
}

void MessageComposer::cancelReplyOrEdit()
{
    const bool wasReplying = !m_replyingToEventId.isEmpty();
    const bool wasEditing  = !m_editingEventId.isEmpty();
    const bool wasInThread = !m_threadRootId.isEmpty()
        || !m_replyThreadRootId.isEmpty();
    m_replyThreadRootId.clear();
    m_replyingToEventId.clear();
    m_replyingToSender.clear();
    m_replyingToPreview.clear();
    m_replyingToMediaKey.clear();
    m_editingEventId.clear();
    m_editSeedText.clear();
    m_editSeedHtml.clear();
    m_editPreview.clear();
    m_editingTimelineId.clear();
    m_threadRootId.clear();
    m_threadPreview.clear();
    if (wasEditing) {
        m_text.clear();
        m_mentionRefs.clear();
        restoreDraft();
        Q_EMIT textChanged();
        Q_EMIT mentionRangesChanged();
        updateCanSend();
    }
    if (wasReplying) Q_EMIT replyStateChanged();
    if (wasEditing)  Q_EMIT editStateChanged();
    if (wasInThread) Q_EMIT threadStateChanged();
    if ((wasReplying || wasEditing) && m_drafts && !m_restoringDraft
        && !m_roomId.isEmpty()) {
        m_draftDebounce.start();
    }
}

void MessageComposer::reactTo(const QString &targetEventId, const QString &key)
{
    if (!m_client || m_roomId.isEmpty()) return;
    m_client->toggleReaction(m_roomId, targetEventId, key);
}

void MessageComposer::redact(const QString &eventId)
{
    if (!m_client || m_roomId.isEmpty()) return;
    m_client->redactEvent(m_roomId, eventId, {});
}

bool MessageComposer::canRemoveEdits() const
{
    return m_client && m_client->supportsRemovingEdits();
}

void MessageComposer::removeEdits(const QString &eventId)
{
    if (!m_client || m_roomId.isEmpty() || eventId.isEmpty()) return;
    if (!m_client->supportsRemovingEdits()) return;
    m_client->removeMessageEdits(m_roomId, eventId);
}

bool MessageComposer::pollsSupported() const
{
    return m_client && m_client->supportsPolls();
}

quint64 MessageComposer::votePoll(const QString &pollEventId,
                                  const QStringList &answerIds,
                                  const QString &threadRootId)
{
    if (!m_client || m_roomId.isEmpty() || pollEventId.isEmpty()) return 0;
    const quint64 op = m_client->sendPollResponse(m_roomId, threadRootId,
                                                  pollEventId, answerIds);
    if (op != 0)
        m_pendingPollVotes.insert(op, pollEventId);
    return op;
}

void MessageComposer::endPoll(const QString &pollEventId,
                              const QString &threadRootId)
{
    if (!m_client || m_roomId.isEmpty() || pollEventId.isEmpty()) return;
    m_client->endPoll(m_roomId, threadRootId, pollEventId);
}

bool MessageComposer::createPoll(const QString &question,
                                 const QStringList &answers,
                                 bool undisclosed,
                                 int maxSelections)
{
    return createPollWithIds(question, answers, QStringList(), undisclosed,
                             maxSelections);
}

bool MessageComposer::createPollWithIds(const QString &question,
                                        const QStringList &answers,
                                        const QStringList &answerIds,
                                        bool undisclosed,
                                        int maxSelections)
{
    if (!m_client || m_roomId.isEmpty() || m_pendingPollOp != 0
        || (!answerIds.isEmpty() && answerIds.size() != answers.size()))
        return false;
    m_pendingPollOp = m_client->createPoll(m_roomId, sendThreadRootId(),
                                           question, answers, answerIds,
                                           undisclosed, maxSelections);
    return m_pendingPollOp != 0;
}

void MessageComposer::updateCanSend()
{
    const bool hasQueuedAttachment =
        hasAttachments() && m_editingEventId.isEmpty();
    const bool next = m_client
                      && !m_roomId.isEmpty()
                      && (!m_text.trimmed().isEmpty() || hasQueuedAttachment);
    if (next == m_canSend)
        return;
    m_canSend = next;
    Q_EMIT canSendChanged();
}

void MessageComposer::refreshTypingState()
{
    if (!m_client || m_roomId.isEmpty())
        return;
    const bool wantTyping = m_typingEnabled && !m_text.trimmed().isEmpty();
    if (wantTyping && !m_typingActive) {
        m_typingActive = true;
        m_client->sendTyping(m_roomId, true, kTypingTimeoutMs);
        m_typingRefresh.start();
    } else if (!wantTyping && m_typingActive) {
        stopTyping();
    }
}

void MessageComposer::setTypingNotificationsEnabled(bool enabled)
{
    if (m_typingEnabled == enabled)
        return;
    m_typingEnabled = enabled;
    if (!enabled)
        stopTyping();
    else
        refreshTypingState();
}

void MessageComposer::stopTyping()
{
    m_typingRefresh.stop();
    if (m_typingActive && m_client && !m_roomId.isEmpty()) {
        m_client->sendTyping(m_roomId, false, 0);
    }
    m_typingActive = false;
}

QVariantMap MessageComposer::toggleFormat(const QString &format,
                                          const QString &text,
                                          int selectionStart,
                                          int selectionEnd) const
{
    const auto result = MarkdownFormat::toggle(format, text,
                                               selectionStart, selectionEnd);
    return {
        { QStringLiteral("text"), result.text },
        { QStringLiteral("selectionStart"), result.selectionStart },
        { QStringLiteral("selectionEnd"), result.selectionEnd },
    };
}

QVariantMap MessageComposer::formatState(const QString &text,
                                         int selectionStart,
                                         int selectionEnd) const
{
    return MarkdownFormat::state(text, selectionStart, selectionEnd);
}
