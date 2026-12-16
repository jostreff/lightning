#pragma once

#include <QAbstractListModel>
#include <QByteArray>
#include <QDateTime>
#include <QImage>
#include <QList>
#include <QPromise>
#include <QRunnable>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariantList>

#include "app/WorkPermits.h"
#include "media/ImageSendPrep.h"
#include "media/FolderArchive.h"

#include <atomic>
#include <functional>
#include <memory>

class QMimeData;
class QTemporaryDir;

namespace lightning::svgraster {
struct Result;
}

namespace lightning::logexport {
struct ZipEntry;
}

class MatrixClient;
class StagedImageStore;
class VideoPosterExtractor;
class AttachmentArtifactStore;


class AttachmentQueueModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)

public:
    enum Roles {
        FileNameRole = Qt::UserRole + 1,
        LocalUrlRole,
        MimeRole,
        SizeBytesRole,
        SizeLabelRole,
        IsImageRole,
        StateRole,
        ErrorRole,
        PreviewSourceRole,
        RetryableRole,
        SpoilerRole,
        SpoilerAllowedRole,
        AttachmentIdRole,
        AltDescriptionRole,
    };

    struct Entry {
        QString localPath;
        QString sourcePath;
        bool converted = false;
        QByteArray data;
        QString fileName;
        QString mime;
        qint64 sizeBytes = 0;
        int width = 0;
        int height = 0;
        bool isImage = false;
        bool animated = false;
        // Token into StagedImageStore for in-memory (clipboard) images.
        // Released when the entry leaves the queue, whichever way it leaves.
        QString stagedToken;
        QString editPreviewPath;
        QString state = QStringLiteral("queued");
        QString error;
        bool retryable = true;
        quint64 opId = 0;
        // The backend handle this send was dispatched under.
        quint64 sessionGeneration = 0;
        // The SDK send queue's job id once it owns the payload; not delivery.
        QString sdkTransactionId;
        bool committed = false;
        bool isVideo = false;
        bool isAudio = false;
        bool isSvg = false;
        bool posterPending = false;
        bool sendRequested = false;
        // Stable across tray mutations; the size menu binds its async result
        // to this rather than the row index it was opened at.
        quint64 attachmentId = 0;
        // A variant job may finish after the entry is parked; the taken-entry
        // lookup finds it by this tag.
        QString variantTag;
        // The user file's stat at admission: a file that changed since then
        // must not be sent silently under the reviewed preview.
        qint64 sourceSizeBytes = 0;
        QDateTime sourceModified;
        // Its stable identity where the platform has one (Unix dev/ino), so a
        // replacement with the same size and mtime is still caught.
        quint64 sourceDevice = 0;
        quint64 sourceInode = 0;
        // The source changed while its snapshot was being captured, so the
        // snapshot may hold bytes the user never reviewed.
        bool sourceChangedBeforeCapture = false;
        // The pre-variant snapshot, kept alive so Original can restore it.
        QString preVariantArtifactId;
        quint64 preVariantArtifactRevision = 0;
        QString preVariantArtifactPath;
        bool preVariantSourceChangedBeforeCapture = false;
        QString posterTag;
        QByteArray poster;
        int posterWidth = 0;
        int posterHeight = 0;
        qint64 durationMs = 0;
        QString caption;
        // The screen-reader description the author wrote for this image; sent
        // as the caption when the composer has no text of its own.
        QString altDescription;
        QString replyToEventId;
        QString threadRootId;
        bool spoiler = false;
        // A metadata strip for this send: held like a poster job (posterPending)
        // while it runs on a worker.
        QString stripMode;
        bool stripDone = false;
        ImageSendPrep::Prepared strip;
        // The reviewed rendition before a size choice, kept so it can be undone.
        bool keptOriginal = false;
        QString preVariantPath;
        bool preVariantConverted = false;
        QString originalFileName;
        QString originalMime;
        qint64 originalSizeBytes = 0;
        int originalWidth = 0;
        int originalHeight = 0;
        // The variant count the menu is waiting for; 0 when none is.
        int variantRequest = 0;
        // The variant rendition being prepared on a worker; 0 when none is.
        int variantApplyRequest = 0;
        // The render the edit dialog waits for; 0 when none is outstanding.
        int editRequest = 0;
        quint64 inspection = 0;
        QString reviewedMode;
        QByteArray reviewedData;
        std::shared_ptr<QTemporaryDir> reviewedFolder;
        QString reviewedPath;
        // Owned immutable copy of the reviewed bytes; every preparation reads
        // this, never the user's path again.
        QString artifactId;
        quint64 artifactRevision = 0;
        QString artifactPath;
        bool artifactPending = false;
        // Bumped for each accepted transformed output so stale results are
        // distinguishable from the current one.
        quint64 preparedRevision = 0;
        QString stripSourceId;
        quint64 stripSourceRevision = 0;
        QString posterSourceId;
        quint64 posterSourceRevision = 0;
        QString inspectionSourceId;
        quint64 inspectionSourceRevision = 0;
        QString editSourceId;
        quint64 editSourceRevision = 0;
    };

    explicit AttachmentQueueModel(QObject *parent = nullptr);
    ~AttachmentQueueModel() override;

    void setClient(MatrixClient *client);
    void setStagedImages(StagedImageStore *store) { m_stagedImages = store; }
    void setWorkPermits(std::shared_ptr<lightning::WorkPermits> permits);
    void prioritizeSendPreparation(const Entry &entry);

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    Q_INVOKABLE QString addFile(const QUrl &fileUrl, bool deferCapture = false);
    Q_INVOKABLE quint64 inspectPhoto(int row, const QString &mode);
    Q_INVOKABLE void reviewFolder(const QUrl &folder);
    Q_INVOKABLE void cancelFolderReview();
    Q_INVOKABLE void createFolderArchive(const QStringList &selected);
    // Edits the name the room sees, keeping the entry's extension and the
    // source file untouched; "" on success, else the refusal.
    Q_INVOKABLE QString renameAt(int row, const QString &baseName);
    // The base name the entry was attached under, for the rename's reset.
    Q_INVOKABLE QString originalBaseNameAt(int row) const;
    static QString detectMime(const QString &path);

    // --- Dropped and pasted files -------------------------------------------
    // A drop or paste names files by URL, and the URL is not always one this
    // process can open: a sandboxed (Flatpak) app is handed the HOST path, which
    // does not exist inside the sandbox, and the file is reachable only through
    // the FileTransfer portal key the source put beside it.

    static QString portalKeyFrom(const QByteArray &raw);
    static QString portalKeyFromMimeData(const QMimeData *mime);
    // The clipboard's image upright; null when it holds none.
    static QImage clipboardImage(const QMimeData *mime);
    static bool isDocumentPortalUrl(const QUrl &url);
    static QUrl normalizeDroppedUrl(const QUrl &url);
    using PortalRetrieveHook = std::function<void(
        const QString &key,
        std::function<void(bool ok, const QStringList &paths)> done)>;
    static void setPortalRetrieveHook(PortalRetrieveHook hook);
    static QString sandboxKind();
    static void setSandboxKindForTesting(const QString &kind);
    static void resolveDroppedUrls(
        const QList<QUrl> &urls, const QString &portalKey, QObject *context,
        std::function<void(const QList<QUrl> &resolved)> done);

    QString addImageData(const QByteArray &bytes, const QString &mime,
                         int width, int height, bool deferCapture = false);
    Q_INVOKABLE void removeAt(int row);
    Q_INVOKABLE void clearAll();
    Q_INVOKABLE void retryAt(int row);
    Q_INVOKABLE void setSpoilerAt(int row, bool spoiler);
    Q_INVOKABLE QString altDescriptionAt(int row) const;
    Q_INVOKABLE void setAltDescriptionAt(int row, const QString &text);
    bool spoilerAllowed(const Entry &entry) const;
    // A large image renders on a worker: the result is {pending, request} and
    // imageEditRendered delivers the real one.
    Q_INVOKABLE QVariantMap renderImageEdit(int row, qreal left, qreal top,
        qreal right, qreal bottom, int quarterTurns, bool mirror,
        const QVariantList &strokes);
    static constexpr qint64 kBackgroundEditPixels = 1024 * 1024;
    Q_INVOKABLE bool commitImageEdit(int row);
    Q_INVOKABLE void cancelImageEdit(int row);

    // Original / Balanced / Smaller send sizes for a still raster image, built
    // from the rendition the user reviewed. A large source answers
    // {pending, request} and sizeVariantsReady / sizeVariantApplied deliver.
    Q_INVOKABLE QVariantMap sizeVariants(int row);
    Q_INVOKABLE QVariantMap applySizeVariant(int row, const QString &variant);
    // The menu's stable form: resolves the attachment by id and refuses when
    // the reviewed rendition is no longer the one the counts were made from.
    Q_INVOKABLE QVariantMap applySizeVariantById(quint64 attachmentId,
                                                 const QString &variant,
                                                 const QString &rendition);
    // A bounded in-memory preview of Original or of the selected encoded
    // rendition, for the same attachment/rendition Apply would use.
    Q_INVOKABLE QVariantMap previewSizeVariant(int row, const QString &variant);

    bool isEmpty() const { return m_entries.isEmpty(); }
    QList<Entry> &entries() { return m_entries; }
    void updateEntry(int row);
    // Hands every entry over without releasing it; the caller owns them now.
    QList<Entry> takeAll();
    void restoreEntries(const QList<Entry> &entries);
    void discardEntries(const QList<Entry> &entries);
    void retainDispatchSource(const Entry &entry, const QString &path,
                              ImageSendPrep &prep, const QString &strippedSub);
    int detachInFlight(quint64 generation);
    void detachEntry(Entry &entry);

    static QString humanSize(qint64 bytes);
    // The name a path send goes out under: the edited entry name, else the
    // sent file's own (the SDK derives it from the path when none is given).
    static QString outgoingName(const Entry &entry, const QString &sendPath);

    enum class SendImage { Ready, Deferred, Refused, Stale };
    // What to send for an image under `mode`. A large one is stripped on a
    // worker (Deferred: the row resumes through entryPrepared or
    // takenEntryPrepared); a small one, or any when !allowDefer, inline. On
    // Ready, `sub` holds the stripped copy and is now the caller's to track.
    // Stale: the attached file changed since admission and must not be sent.
    SendImage prepareImageForSend(Entry &entry, ImageSendPrep &prep,
                                  const QString &mode, bool allowDefer,
                                  QString &path, QByteArray &data, QString &sub);
    bool sourceChangedSinceAttach(const Entry &entry) const;

    qint64 uploadLimit() const;
    bool exceedsUploadLimit(qint64 bytes) const;
    QString uploadLimitMessage() const;

    using PosterRequestHook =
        std::function<void(const QString &tag, const QString &localPath)>;
    void setPosterRequestHook(PosterRequestHook hook);
    using PosterCancelHook = std::function<void(const QString &tag)>;
    void setPosterCancelHook(PosterCancelHook hook) { m_posterCancelHook = std::move(hook); }
    void applyPoster(const QString &tag, const QByteArray &poster,
                     const QSize &posterSize, const QSize &sourceSize,
                     qint64 durationMs);
    // Where a poster or conversion lands for an entry taken out by takeAll().
    using TakenEntryLookup = std::function<Entry *(const QString &tag)>;
    void setTakenEntryLookup(TakenEntryLookup lookup) { m_takenLookup = std::move(lookup); }
    using TakenArtifactLookup = std::function<Entry *(const QString &id)>;
    void setTakenArtifactLookup(TakenArtifactLookup lookup) { m_takenArtifactLookup = std::move(lookup); }
    AttachmentArtifactStore *artifactStoreForTest() { return m_artifacts.get(); }

Q_SIGNALS:
    void photoInspected(quint64 request, const QVariantMap &summary);
    void folderReviewed(const QVariantList &files, const QStringList &omissions, const QString &error);
    void archiveCreated(const QString &error);
    void countChanged();
    void entryPrepared(int row);
    void takenEntryPrepared();
    void imageEditRendered(int request, const QVariantMap &result);
    void sizeVariantsReady(int request, const QVariantMap &variants);
    void sizeVariantApplied(int request, const QString &error);
    void sizeVariantPreviewReady(int request, const QVariantMap &preview);

private:
    void startPosterJob(int row);
    void startPosterJob(Entry &entry);
    void startArtifactCapture(int row, bool background = false);
    void classifyFromArtifact(Entry &entry);
    void onArtifactReady(const QString &id, quint64 revision, qint64 byteLength,
                         const QByteArray &sha256);
    void onArtifactFailed(const QString &id, const QString &category);
    Entry *entryForArtifactId(const QString &id, int *row);
    QString preparedSourcePath(const Entry &entry) const;
    void cancelPosterJob(const Entry &entry);
    void startStripJob(const Entry &entry);
    void startFolderScan(const QString &path,
                         const std::shared_ptr<std::atomic_bool> &flag,
                         std::shared_ptr<lightning::WorkPermits::Permit> permit);
    void startArchiveWrite(const QString &name,
                           const QList<lightning::logexport::ZipEntry> &entries,
                           const std::shared_ptr<std::atomic_bool> &flag,
                           std::shared_ptr<lightning::WorkPermits::Permit> permit);
    void finishStrip(const QString &tag, const ImageSendPrep::Prepared &result);
    void dropStrip(Entry &entry);
    void applyImageEdit(int request, const QString &error, const QString &path,
                        const QSize &size, bool animated);
    QVariantMap finishImageEdit(Entry &entry, const QString &error,
                                const QString &path, const QSize &size,
                                bool animated);
    void finishSizeVariants(int request, quint64 attachmentId,
                            const QString &rendition,
                            const QVariantMap &variants);
    void finishSizeVariantApply(int request, const QString &tag,
                                const QVariantMap &result,
                                quint64 expectedId,
                                const QString &expectedRendition,
                                const QString &expectedPath,
                                qint64 expectedBytes);
    void finishSizeVariantPreview(int request, quint64 attachmentId,
                                  const QString &rendition,
                                  const QString &variant,
                                  const QVariantMap &preview);
    QString adoptVariantRendition(Entry &entry, const QString &path,
                               const QString &fileName, const QSize &size,
                               bool alpha, qint64 bytes);
    bool restorePreVariant(Entry &entry);
    void startSvgConversion(int row);
    void startSvgConversion(const Entry &entry);
    void finishSvgConversion(const QString &tag,
                             const lightning::svgraster::Result &result);
    QString convertedDirectory();
    int rowForPosterTag(const QString &tag) const;

    // Drops an entry's staged-image registration. Every removal path must call
    // it, or the bytes are held for the whole session.
    void releaseStaged(const Entry &entry);

    MatrixClient *m_client = nullptr;
    StagedImageStore *m_stagedImages = nullptr;
    QList<Entry> m_entries;
    VideoPosterExtractor *m_posterExtractor = nullptr;
    PosterRequestHook m_posterHook;
    PosterCancelHook m_posterCancelHook;
    TakenEntryLookup m_takenLookup;
    TakenArtifactLookup m_takenArtifactLookup;
    std::shared_ptr<AttachmentArtifactStore> m_artifacts;
    Entry *entryForTag(const QString &tag, int *row);
    void notifyPrepared(int row);
    quint64 m_nextPosterTag = 1;
    quint64 m_nextAttachmentId = 1;
    std::shared_ptr<QTemporaryDir> m_convertedDir;
    quint64 m_nextConverted = 1;
    QHash<QString, std::shared_ptr<std::atomic<bool>>> m_stripJobs;
    folderarchive::Review m_folderReview;
    bool m_buildingArchive = false;
    std::shared_ptr<std::atomic_bool> m_folderCancel;
    std::shared_ptr<lightning::WorkPermits> m_workPermits;
    lightning::WorkPermits::QueuedRequest m_folderPermitRequest;
    lightning::WorkPermits::QueuedRequest m_archivePermitRequest;
    QHash<QString, lightning::WorkPermits::QueuedRequest> m_stripPermitRequests;
    int m_nextEditRequest = 1;

    // Clipboard images larger than this are scaled down before encoding, so a
    // paste cannot cause an unbounded allocation or upload.
    static constexpr int kPasteMaxEdge = 4096;
    // Above this many pixels a paste is scaled and PNG-encoded on a worker.
    static constexpr qint64 kAsyncPastePixels = 2000000;
};

// Scales (to AttachmentQueueModel::kPasteMaxEdge) and PNG-encodes a pasted
// image on a worker thread; the QByteArray promise resolves with the encoded
// bytes, empty on failure.
struct PasteEncodeRunnable final : public QRunnable
{
    QPromise<QByteArray> promise;
    QImage image;

    void run() override;
};
