#pragma once

#include <functional>

#include "media/ImageSendPrep.h"
#include "models/AttachmentQueueModel.h"
#include "models/MentionTokenizer.h"
#include "models/SlashCommands.h"
#include "models/VimKeymap.h"

#include <QList>
#include <QPair>
#include <QObject>
#include <QHash>
#include <QSet>
#include <QString>
#include <QTimer>
#include <QUrl>
#include <QTemporaryDir>
#include <memory>
#include <QVariantList>
#include <QVariantMap>

class MatrixClient;

class MessageComposer : public QObject
{
    Q_OBJECT

    Q_PROPERTY(QString text READ text WRITE setText NOTIFY textChanged)
    Q_PROPERTY(QString roomId READ roomId WRITE setRoomId NOTIFY roomIdChanged)
    Q_PROPERTY(bool canSend READ canSend NOTIFY canSendChanged)
    Q_PROPERTY(QString replyingToEventId READ replyingToEventId NOTIFY replyStateChanged)
    Q_PROPERTY(QString replyingToSender READ replyingToSender NOTIFY replyStateChanged)
    Q_PROPERTY(QString replyingToPreview READ replyingToPreview NOTIFY replyStateChanged)
    Q_PROPERTY(QString replyingToMediaKey READ replyingToMediaKey NOTIFY replyStateChanged)
    Q_PROPERTY(QString editingEventId READ editingEventId NOTIFY editStateChanged)
    Q_PROPERTY(QString editOriginalText READ editOriginalText NOTIFY editStateChanged)
    Q_PROPERTY(bool isReplying READ isReplying NOTIFY replyStateChanged)
    Q_PROPERTY(bool isEditing READ isEditing NOTIFY editStateChanged)
    Q_PROPERTY(QString threadRootId READ threadRootId NOTIFY threadStateChanged)
    Q_PROPERTY(QString threadPreview READ threadPreview NOTIFY threadStateChanged)
    Q_PROPERTY(bool inThread READ inThread NOTIFY threadStateChanged)
    // Inline style: persistent send destination, independent of the timeline
    // filter unless narrowed. Replies to inline replies retain their own root.
    Q_PROPERTY(QString threadTargetRootId READ threadTargetRootId
                   WRITE setThreadTargetRootId NOTIFY threadStateChanged)
    Q_PROPERTY(QString sendThreadRootId READ sendThreadRootId
                   NOTIFY threadStateChanged)
    Q_PROPERTY(AttachmentQueueModel* attachments READ attachments CONSTANT)
    Q_PROPERTY(VimKeymap* vim READ vim CONSTANT)
    // The thread panel's composer has its own mode and register.
    Q_PROPERTY(VimKeymap* threadVim READ threadVim CONSTANT)
    Q_PROPERTY(bool hasAttachments READ hasAttachments NOTIFY attachmentsChanged)
    Q_PROPERTY(bool attachmentsSupported READ attachmentsSupported NOTIFY roomIdChanged)
    Q_PROPERTY(bool sendTextAsCaption READ sendTextAsCaption
                   WRITE setSendTextAsCaption NOTIFY sendTextAsCaptionChanged)
    // Photo metadata policy pushed in from QML (qml/Main.qml): "location"
    // (default) removes GPS from images before upload, "all" removes every
    // Exif / XMP / text block, "keep" sends the file as is. Applied to every
    // image that leaves the tray (picker, paste, drop); never to GIF (the GIF
    // provider path does not use the tray).
    Q_PROPERTY(QString imageMetadataMode READ imageMetadataMode
                   WRITE setImageMetadataMode NOTIFY imageMetadataModeChanged)
    Q_PROPERTY(QVariantList mentionRanges READ mentionRanges
                   NOTIFY mentionRangesChanged)
    // A local grace period before a plain text send leaves; Undo keeps the
    // text, Send now dispatches it. This is not a recall of a delivered event.
    Q_PROPERTY(int undoSendSeconds READ undoSendSeconds
                   WRITE setUndoSendSeconds NOTIFY undoSendSecondsChanged)
    Q_PROPERTY(bool undoPending READ undoPending NOTIFY undoStateChanged)
    Q_PROPERTY(int undoRemainingMs READ undoRemainingMs
                   NOTIFY undoCountdownChanged)
    Q_PROPERTY(qint64 undoSendAtMs READ undoSendAtMs NOTIFY undoStateChanged)
    Q_PROPERTY(QString undoRoomId READ undoRoomId NOTIFY undoStateChanged)
    Q_PROPERTY(QString commandError READ commandError
                   NOTIFY commandErrorChanged)
    Q_PROPERTY(bool commandErrorBypassable READ commandErrorBypassable
                   NOTIFY commandErrorChanged)
    Q_PROPERTY(QVariantList commandCompletions READ commandCompletions
                   NOTIFY commandCompletionsChanged)
    Q_PROPERTY(QVariantMap commandPermissions READ commandPermissions
                   WRITE setCommandPermissions NOTIFY commandPermissionsChanged)

public:
    explicit MessageComposer(QObject *parent = nullptr);

    void setClient(MatrixClient *client);
    // Injected by AppController. Without a store the composer wipes text on a
    // room switch.
    void setDraftStore(class DraftStore *store) { m_drafts = store; }

    QString text() const { return m_text; }
    void setText(const QString &t);

    QString roomId() const { return m_roomId; }
    void setRoomId(const QString &r);

    QString replyingToEventId() const { return m_replyingToEventId; }
    QString replyingToSender()  const { return m_replyingToSender; }
    QString replyingToPreview() const { return m_replyingToPreview; }
    QString replyingToMediaKey() const { return m_replyingToMediaKey; }
    QString editingEventId()    const { return m_editingEventId; }
    QString threadRootId()      const { return m_threadRootId; }
    QString threadPreview()     const { return m_threadPreview; }
    QString editOriginalText() const { return m_editPreview; }
    bool isReplying() const { return !m_replyingToEventId.isEmpty(); }
    bool isEditing()  const { return !m_editingEventId.isEmpty(); }
    bool inThread()   const { return !m_threadRootId.isEmpty(); }
    QString threadTargetRootId() const { return m_threadTargetRootId; }
    void setThreadTargetRootId(const QString &rootEventId);
    QString draftKey() const;
    QString sendThreadRootId() const;

    bool canSend() const;

    int undoSendSeconds() const { return m_undoSendSeconds; }
    void setUndoSendSeconds(int seconds);
    bool undoPending() const { return m_heldSend.valid; }
    int undoRemainingMs() const;
    qint64 undoSendAtMs() const { return m_undoSendAtMs; }
    QString undoRoomId() const { return m_heldSend.roomId; }
    Q_INVOKABLE void undoPendingSend();
    Q_INVOKABLE void sendPendingNow();

    bool sendTextAsCaption() const { return m_sendTextAsCaption; }
    void setSendTextAsCaption(bool on);
    bool roomMentionAllowed() const { return m_roomMentionAllowed; }
    void setRoomMentionAllowed(bool allowed) { m_roomMentionAllowed = allowed; }

    QString imageMetadataMode() const { return m_imageMetadataMode; }
    void setImageMetadataMode(const QString &mode);

    // Highlight ranges, each checked against the text it claims to cover.
    // MentionHighlighter paints whatever offsets it gets, and a ref can go
    // stale (beginEdit, draft restore, edits in front of a mention), so a range
    // is offered only while its slice still equals the mention's display text.
    // Presentation only: sending reads m_mentionRefs directly.
    QVariantList mentionRanges() const
    {
        QVariantList out;
        for (const mention::MentionRef &ref : m_mentionRefs) {
            if (ref.start < 0 || ref.length <= 0)
                continue;
            if (ref.start + ref.length > m_text.length())
                continue;
            if (m_text.mid(ref.start, ref.length) != ref.displayText)
                continue;
            out.append(QVariantMap{
                { QStringLiteral("start"), ref.start },
                { QStringLiteral("length"), ref.length },
            });
        }
        return out;
    }

    Q_INVOKABLE void send();
    Q_INVOKABLE void sendBypassingCommands();
    Q_INVOKABLE QVariantMap composedMessage() const;
    // Uploads the queued attachments for "Send later" to the target the
    // composedMessage() snapshot named; rows leave the tray once uploaded.
    // {captioned, media: [{op, fileName, threadRootId, replyToEventId}]},
    // ops answered on scheduledMediaPrepared.
    Q_INVOKABLE QVariantMap prepareAttachmentsForSchedule(
        const QString &roomId, const QString &captionBody,
        const QStringList &mentionIds, const QString &threadRootId = QString(),
        const QString &replyToEventId = QString());

    void setCustomEmojiUseRecorder(std::function<void(const QVariantMap &)> record)
    {
        m_customEmojiUseRecorder = std::move(record);
    }
    // Keys popup choices by thread draft; ThreadPanel types every thread through this composer.
    void setThreadDraftKey(std::function<QString()> key)
    {
        m_threadDraftKey = std::move(key);
    }
    void setEmoticonResolver(
        std::function<QString(const QString &shortcode)> resolve);
    Q_INVOKABLE void sendPrepared(const QString &body, const QString &html,
                                  const QStringList &mentionUserIds);
    Q_INVOKABLE int acceptCommandCompletion(const QString &name);

    Q_INVOKABLE QVariantList emojiCompletionsAt(int cursorPos) const;
    Q_INVOKABLE int acceptEmojiCompletionAt(int cursorPos,
                                            const QString &shortcode);
    Q_INVOKABLE int acceptEmoticonCompletionAt(int cursorPos,
                                               const QVariantMap &entry);
    Q_INVOKABLE bool bindEmoticonAt(int start, const QVariantMap &entry);
    Q_INVOKABLE QVariantList selectedEmoticons() const;
    Q_INVOKABLE int acceptUnicodeEmojiCompletionAt(int cursorPos,
                                                   const QString &emoji);
    Q_INVOKABLE QVariantList emojiCompletionsForText(const QString &text,
                                                     int cursorPos) const;
    Q_INVOKABLE QVariantMap emojiCompletionEdit(const QString &text,
                                                int cursorPos,
                                                const QVariantMap &entry);
    Q_INVOKABLE QVariantMap shortcodeAutoConvertEdit(const QString &text,
                                                     int cursorPos);
    void applyOutgoingEmoji(QString &body, QVariantMap &bodySpec) const;
    void setEmoticonSearch(
        std::function<QVariantList(const QString &prefix, int limit)> search);
    void setUnicodeEmojiSearch(
        std::function<QVariantList(const QString &prefix, int limit)> search);
    void setUnicodeEmojiUseRecorder(
        std::function<void(const QString &emoji)> record);
    void setUnicodeShortcodeResolver(
        std::function<QString(const QString &code)> resolve);

    Q_INVOKABLE int maybeAutoConvertShortcodeBeforeCursor(int cursorPos);
    // Puts back the shortcode the last auto-conversion replaced, if the caret is
    // still right after it; the new caret, or -1. That code then stays literal.
    Q_INVOKABLE int undoShortcodeAutoConvert(int cursorPos);
    // For this session the code is neither auto-converted nor converted at send.
    Q_INVOKABLE void keepShortcodeLiteral(const QString &code);
    void setEmojiAutoConvertEnabled(bool enabled);
    bool emojiAutoConvertEnabled() const { return m_emojiAutoConvert; }
    Q_INVOKABLE void clear();
    // Re-reads the stored draft for the current target, after the draft shelf
    // restored a version behind the composer.
    Q_INVOKABLE void reloadDraft();
    Q_INVOKABLE void preserveDraft();
    // Restores a stored revision; the open composer is refreshed only when the
    // key is its own target.
    Q_INVOKABLE bool restoreDraftVersion(const QString &draftKey,
                                         int versionIndex);
    Q_INVOKABLE void beginReply(const QString &eventId,
                                const QString &sender,
                                const QString &preview,
                                const QString &mediaKey = QString(),
                                const QString &threadRootId = QString());
    Q_INVOKABLE void beginEdit(const QString &eventId,
                               const QString &currentBody,
                               const QString &sanitizedHtml = QString(),
                               const QString &timelineId = QString());
    Q_INVOKABLE void beginThreadReply(const QString &rootEventId,
                                      const QString &preview);
    Q_INVOKABLE void cancelReplyOrEdit();
    Q_INVOKABLE void clearReplyTarget();
    Q_INVOKABLE void reactTo(const QString &targetEventId, const QString &key);
    Q_INVOKABLE void redact(const QString &eventId);
    Q_INVOKABLE bool canRemoveEdits() const;
    Q_INVOKABLE void removeEdits(const QString &eventId);

    Q_INVOKABLE QVariantMap mentionTokenAt(const QString &text,
                                           int cursorPos) const;
    Q_INVOKABLE int insertMention(const QString &userId,
                                  const QString &displayName,
                                  int tokenStart, int cursorPos);
    Q_INVOKABLE void requestQuote(const QString &text);

    Q_INVOKABLE bool pollsSupported() const;
    // 0 when refused; pollVoteFinished reports queue admission ("queued") and
    // then the definitive result for this op.
    Q_INVOKABLE quint64 votePoll(const QString &pollEventId,
                                 const QStringList &answerIds,
                                 const QString &threadRootId = QString());
    Q_INVOKABLE void endPoll(const QString &pollEventId,
                             const QString &threadRootId = QString());
    // True once the backend took the request; pollCreateFinished then says
    // whether its send queue holds the poll.
    Q_INVOKABLE bool createPoll(const QString &question,
                                const QStringList &answers,
                                bool undisclosed,
                                int maxSelections);
    Q_INVOKABLE bool createPollWithIds(const QString &question,
                                       const QStringList &answers,
                                       const QStringList &answerIds,
                                       bool undisclosed,
                                       int maxSelections);
    Q_INVOKABLE void sendVoiceMessage(const QString &localPath,
                                      const QString &mime,
                                      qreal durationMs,
                                      const QVariantList &waveform);

    AttachmentQueueModel *attachments() const { return m_attachments; }
    VimKeymap *vim() const { return m_vim; }
    VimKeymap *threadVim() const { return m_threadVim; }
    bool hasAttachments() const { return m_attachments && !m_attachments->isEmpty(); }
    bool attachmentsSupported() const;
    Q_INVOKABLE void addAttachment(const QUrl &fileUrl);
    Q_INVOKABLE void addAttachments(const QVariantList &fileUrls);
    Q_INVOKABLE void addDroppedAttachments(const QList<QUrl> &urls,
                                           const QString &portalKey);
    Q_INVOKABLE bool pasteFromClipboard();
    // Drops the tray and every room's kept tray (account switch, sign-out).
    void discardAllAttachments();

    Q_INVOKABLE QVariantMap toggleFormat(const QString &format,
                                         const QString &text,
                                         int selectionStart,
                                         int selectionEnd) const;
    Q_INVOKABLE QVariantMap formatState(const QString &text,
                                        int selectionStart,
                                        int selectionEnd) const;

    QString commandError() const { return m_commandError; }
    bool commandErrorBypassable() const
    {
        return !m_commandError.isEmpty() && m_commandErrorBypassable;
    }
    QVariantList commandCompletions() const;
    QVariantMap commandPermissions() const { return m_commandPermissions; }
    void setCommandPermissions(const QVariantMap &permissions);

Q_SIGNALS:
    void textChanged();
    void mentionRangesChanged();
    void quoteInsertRequested(const QString &text);
    void roomIdChanged();
    void canSendChanged();
    void commandErrorChanged();
    void commandCompletionsChanged();
    void commandPermissionsChanged();
    void composerModeToggleRequested();
    void displayNameChangeRequested(const QString &name);
    void replyStateChanged();
    void editStateChanged();
    void threadStateChanged();
    void attachmentsChanged();
    void sendTextAsCaptionChanged();
    void imageMetadataModeChanged();
    void undoSendSecondsChanged();
    void undoStateChanged();
    void undoCountdownChanged();
    void editsRemoved(const QString &eventId, bool ok, int removed,
                      int failed, bool truncated);
    void attachmentRejected(const QString &reason);
    void droppedAttachmentsResolved();
    void ownMessageSent();
    void pollCreateFinished(bool ok, const QString &transactionId);
    void pollVoteFinished(quint64 opId, const QString &pollEventId, bool ok,
                          const QString &category);

public:
    void setTypingNotificationsEnabled(bool enabled);
    bool typingNotificationsEnabled() const { return m_typingEnabled; }

private Q_SLOTS:
    void onAttachmentQueueFinished(quint64 opId, const QString &roomId,
                                   bool ok, const QString &category,
                                   bool accepted, const QString &transactionId);

private:
    friend class AttachmentQueueTest;
    void onEventRedacted(const QString &roomId, const QString &eventId);
    void dropRemovedTarget(const QString &eventId);
    void updateCanSend();
    void refreshTypingState();
    void stopTyping();
    void sendInternal(bool allowCommands);
    void sendComposed(const QString &body, const QStringList &mentionIds,
                      const QVariantMap &bodySpec);
    void sendComposedTo(const QString &roomId, const QString &threadRootId,
                        const QString &threadRoot,
                        const QString &replyToEventId,
                        const QString &body, const QStringList &mentionIds,
                        const QVariantMap &bodySpec);
    void prepareOutgoing(QString &body, QVariantMap &bodySpec);
    bool executeCommand(const SlashCommands::Parse &parsed,
                        const QStringList &mentionIds);
    QString convertUnicodeShortcodesForSend(const QString &text) const;
    void setCommandError(const QString &error, bool bypassable = false);
    void finishSuccessfulSend();
    bool refuseIfTooLarge(const QString &body, const QString &html);
    static qsizetype serializedContentBytes(const QString &body,
                                            const QString &html, bool edit);
    void dispatchAttachments();
    void captureSendTarget(AttachmentQueueModel::Entry &entry) const;
    QPair<QString, QString> sendTarget() const;
    void pumpAttachments();
    void dispatchAttachment(int row);
    void dispatchEntry(AttachmentQueueModel::Entry &entry, const QString &roomId);
    void pumpParked(const QString &key);
    void parkAttachments();
    void unparkAttachments();
    bool finishParkedAttachment(quint64 opId, bool settled);
    bool takeTextAsCaption(const QString &body, const QStringList &mentionIds);
    QString emptyEditError() const;

    MatrixClient *m_client = nullptr;
    bool m_preparingForSchedule = false;
    quint64 m_slashJoinOp = 0;
    quint64 m_pendingPollOp = 0;
    QString m_pendingPollTransactionId;
    QHash<quint64, QString> m_pendingPollVotes;
    std::function<QString(const QString &)> m_emoticonResolver;
    std::function<void(const QVariantMap &)> m_customEmojiUseRecorder;
    std::function<QVariantList(const QString &, int)> m_emoticonSearch;
    std::function<QVariantList(const QString &, int)> m_unicodeEmojiSearch;
    std::function<void(const QString &)> m_unicodeEmojiUseRecorder;
    std::function<QString(const QString &)> m_unicodeShortcodeResolver;
    bool m_emojiAutoConvert = true;
    struct AutoConvert { int start = -1; QString original; QString emoji; int cursor = -1; };
    AutoConvert m_lastAutoConvert;
    QSet<QString> m_literalShortcodes;
    static bool isPlainCommand(const QString &text);
    AttachmentQueueModel *m_attachments = nullptr;
    // Trays of the rooms (and inline threads) not on screen, keyed by draftKey().
    // Memory only: they can hold encrypted-room pictures.
    QHash<QString, QList<AttachmentQueueModel::Entry>> m_parkedAttachments;
    QHash<QString, QString> m_parkedRooms;
    VimKeymap *m_vim = nullptr;
    VimKeymap *m_threadVim = nullptr;
    bool m_sendTextAsCaption = false;
    bool m_roomMentionAllowed = true;
    QString m_imageMetadataMode = QStringLiteral("location");
    ImageSendPrep m_imagePrep;
    QString m_text;
    QString m_roomId;
    // Bumped on sign-out and client change: a portal answer to a drop made in
    // an earlier session must never stage a file in this one (§9).
    quint64 m_dropGeneration = 0;
    // Clipboard encodes still running on a worker, and whether Send already
    // asked for their rows: a finished row is marked sendRequested then.
    int m_pasteEncodePending = 0;
    bool m_pasteSendPending = false;
    // Send target captured when send-pending was recorded: the send itself
    // may clear the live reply/thread targets before the encode lands.
    QString m_pasteReplyToEventId;
    QString m_pasteThreadRootId;
    void clearPasteSendPending()
    {
        m_pasteSendPending = false;
        m_pasteReplyToEventId.clear();
        m_pasteThreadRootId.clear();
    }
    void recordPasteSendPending()
    {
        if (m_pasteEncodePending <= 0)
            return;
        m_pasteSendPending = true;
        const auto target = sendTarget();
        m_pasteThreadRootId = target.first;
        m_pasteReplyToEventId = target.second;
    }
    QString m_replyingToEventId;
    QString m_replyingToSender;
    QString m_replyingToPreview;
    QString m_replyingToMediaKey;
    QString m_editingEventId;
    QString m_editingTimelineId;
    QString m_editSeedText;
    QString m_editSeedHtml;
    QString m_editPreview;
    QString editTargetTimelineId() const
    {
        return m_editingTimelineId.isEmpty() ? m_roomId : m_editingTimelineId;
    }
    QString m_threadRootId;
    QString m_threadTargetRootId;
    QString m_replyThreadRootId;
    QString m_threadPreview;
    QList<mention::MentionRef> m_mentionRefs;
    // Custom images the user explicitly chose, by the `:shortcode:` range they
    // occupy in m_text. Kept in memory only (per draftKey() while switching
    // rooms and inline threads, dropped at logout), so an encrypted-room
    // draft's selections never reach disk.
    struct EmoticonRef {
        QString displayText;
        QString url;
        QString body;
        QString key;
        int start = 0;
        int length = 0;
    };
    QList<EmoticonRef> m_emoticonRefs;
    QHash<QString, QList<EmoticonRef>> m_emoticonRefsByKey;
    void parkEmoticonRefs();
    mutable QHash<QString, QVariantMap> m_threadEmoticonChoices;
    std::function<QString()> m_threadDraftKey;
    static QList<EmoticonRef> emoticonRefsFromHtml(const QString &text,
                                                   const QString &sanitizedHtml);
    static QList<EmoticonRef> shiftEmoticonRefs(const QList<EmoticonRef> &refs,
                                                const QString &oldText,
                                                const QString &newText);
    bool customShortcodeExists(const QString &code) const;
    QVariantMap selectedEmoticonMap() const;
    void applyOutgoingEmojiWith(QString &body, QVariantMap &bodySpec,
                                const QVariantMap &selected) const;
    QString m_commandError;
    QVariantMap m_commandPermissions;
    struct VoiceOp {
        QString localPath;
        QString roomId;
    };
    QHash<quint64, VoiceOp> m_voiceOps;
    bool    m_canSend = false;
    bool    m_typingActive = false;
    bool    m_typingEnabled = true;
    bool    m_commandErrorBypassable = false;
    QTimer  m_typingRefresh;

    void saveDraftNow();
    QVariantMap currentDraft() const;
    void restoreDraft();
    void beginHeldSend(const QString &body, const QStringList &mentionIds,
                       const QVariantMap &bodySpec, bool finalize);
    void dispatchHeldSend();
    void returnHeldSendToDraft();
    void clearHeldSend();
    class DraftStore *m_drafts = nullptr;
    QTimer m_draftDebounce;
    struct HeldSend {
        bool valid = false;
        QString roomId;
        QString threadRootId;
        QString threadRoot;
        QString replyToEventId;
        QString body;
        QStringList mentionIds;
        QVariantMap bodySpec;
        QString accountId;
        bool persistable = false;
        QVariantMap draft;
        QString draftKey;
        QString text;
        QList<mention::MentionRef> mentionRefs;
        QList<EmoticonRef> emoticonRefs;
        QString replySender;
        QString replyPreview;
        QString replyMediaKey;
        QString replyThreadRootId;
        QString threadPreview;
        QString threadTargetRootId;
    } m_heldSend;
    int m_undoSendSeconds = 0;
    qint64 m_undoSendAtMs = 0;
    QTimer m_undoTimer;
    QTimer m_undoTick;
    bool m_restoringDraft = false;
    bool m_seedingEdit = false;
    bool m_seedEchoSwallowed = false;
};
