#include "stickers/StickerPackManager.h"
#include "app/ClipboardWriteNotifier.h"

#include <algorithm>

#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QDir>
#include <QGuiApplication>
#include <QClipboard>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSettings>
#include <QSharedPointer>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTemporaryDir>
#include <QThread>
#include <QThreadPool>
#include <QTimer>

#include "matrix/MatrixClient.h"
#include "matrix/Permalink.h"
#include "app/GuiStallTracer.h"
#include "media/SvgRasterJob.h"
#include "stickers/StickerImageModel.h"
#include "stickers/StickerPackArchive.h"
#include "stickers/StickerPackModel.h"

#include <QLoggingCategory>

#include <atomic>
#include <utility>

Q_LOGGING_CATEGORY(lcStickers, "lightning.stickers")

namespace {

constexpr int kMaxCompletionRows = 64;

QString reserveShortcode(const QString &base, QSet<QString> &reserved)
{
    QString code = base;
    for (qsizetype n = 2; reserved.contains(code); ++n) {
        const QString suffix = QStringLiteral("-%1").arg(n);
        code = base.left(stickers::archive::kMaxShortcodeChars - suffix.size()) + suffix;
    }
    reserved.insert(code);
    return code;
}

bool packsTraceEnabled()
{
    static const bool enabled = qEnvironmentVariableIntValue("LIGHTNING_PACKS_TRACE") == 1;
    return enabled;
}

stickers::Pack packFromVariant(const QVariantMap &map)
{
    stickers::Pack pack;
    pack.id = map.value(QStringLiteral("id")).toString();
    pack.displayName = map.value(QStringLiteral("displayName")).toString();
    pack.avatarUrl = map.value(QStringLiteral("avatarUrl")).toString();
    pack.attribution = map.value(QStringLiteral("attribution")).toString();
    pack.source = map.value(QStringLiteral("source")).toString();
    pack.roomId = map.value(QStringLiteral("roomId")).toString();
    pack.stateKey = map.value(QStringLiteral("stateKey")).toString();
    pack.enabledGlobally =
        map.value(QStringLiteral("enabledGlobally")).toBool();
    pack.canManage = map.value(QStringLiteral("canManage")).toBool();
    const QString ns = map.value(QStringLiteral("namespace")).toString();
    pack.ns = ns == QLatin1String("stable") ? QStringLiteral("stable")
                                            : QStringLiteral("legacy");
    pack.legacyTwin = map.value(QStringLiteral("legacyTwin")).toBool();
    pack.legacySubscribed =
        map.value(QStringLiteral("legacySubscribed")).toBool();
    pack.usageUnsupported =
        map.value(QStringLiteral("usageUnsupported")).toBool();
    pack.available = map.value(QStringLiteral("available"), true).toBool();
    pack.unavailable = map.value(QStringLiteral("unavailable")).toString();
    pack.fromSpace = map.value(QStringLiteral("fromSpace")).toBool();
    pack.packEmoticon = map.value(QStringLiteral("packEmoticon"), true).toBool();
    pack.packSticker = map.value(QStringLiteral("packSticker"), true).toBool();
    const QVariantList images =
        map.value(QStringLiteral("images")).toList();
    pack.images.reserve(images.size());
    for (const QVariant &value : images) {
        const stickers::PackImage image =
            stickers::PackImage::fromVariantMap(value.toMap());
        if (image.url.isEmpty())
            continue;
        pack.images.append(image);
    }
    return pack;
}

}

class StickerExportWorker : public QObject
{
    Q_OBJECT
public:
    explicit StickerExportWorker(const QString &path, QThread *ownerThread)
        : m_file(new QSaveFile(path, this)), m_writer(*m_file), m_ownerThread(ownerThread)
    {
    }

    void cancel() { m_cancelled = true; }

    void append(int index, stickers::archive::Image image)
    {
        using stickers::archive::WriteResult;
        if (m_failed || m_cancelled)
            return;
        const auto result = m_file->isOpen() || m_file->open(QIODevice::WriteOnly)
            ? m_writer.append(index, image) : WriteResult::WriteFailed;
        image.data.clear();
        if (check(result))
            Q_EMIT processed(result == WriteResult::Skipped);
    }

    void finish(const QString &name, const QString &attribution)
    {
        if (m_failed || m_cancelled || !check(m_writer.finish(name, attribution)))
            return;
        if (!m_file->flush()) {
            Q_EMIT failed(QStringLiteral("write_failed"));
            return;
        }
        // Only the current account's controller may publish the prepared file.
        m_file->setParent(nullptr);
        m_file->moveToThread(m_ownerThread);
        Q_EMIT prepared(QSharedPointer<QSaveFile>(m_file));
    }

Q_SIGNALS:
    void processed(bool skipped);
    void failed(const QString &category);
    void prepared(QSharedPointer<QSaveFile> file);

private:
    bool check(stickers::archive::WriteResult result)
    {
        using stickers::archive::WriteResult;
        m_failed = result == WriteResult::TooLarge || result == WriteResult::WriteFailed;
        if (m_failed)
            Q_EMIT failed(result == WriteResult::TooLarge ? QStringLiteral("too_large")
                                                          : QStringLiteral("write_failed"));
        return !m_failed;
    }

    QSaveFile *m_file;
    stickers::archive::Writer m_writer;
    QThread *m_ownerThread;
    bool m_failed = false;
    std::atomic_bool m_cancelled = false;
};

StickerPackManager::StickerPackManager(QObject *parent)
    : QObject(parent)
    , m_packs(new StickerPackModel(this))
    , m_images(new StickerImageModel(this))
    , m_editorImages(new StickerImageModel(this))
{
}

StickerPackManager::~StickerPackManager()
{
    stopExportWorker();
}

void StickerPackManager::cancelExportDownloads()
{
    const auto pending = std::exchange(m_transfer.pending, {});
    if (m_exportClient) {
        for (auto it = pending.cbegin(); it != pending.cend(); ++it)
            m_exportClient->cancelMediaFetch(it.key());
    }
}

void StickerPackManager::stopExportWorker()
{
    cancelExportDownloads();
    m_exportClient.clear();
    if (m_exportWorker) {
        // Deleting the worker at thread exit discards an uncommitted QSaveFile.
        m_exportWorker->cancel();
        QThread *worker = m_exportWorker->thread();
        worker->quit();
        if (!worker->wait(QDeadlineTimer(5000)))
            qCWarning(lcStickers) << "sticker export worker did not stop within 5 s";
        m_exportWorker = nullptr;
    }
}

void StickerPackManager::setClient(MatrixClient *client)
{
    if (m_client == client)
        return;
    if (m_client)
        m_client->disconnect(this);
    m_client = client;
    m_ownAddedKeys.clear();
    if (m_client) {
        connect(m_client, &MatrixClient::stickerPacksReceived, this,
                &StickerPackManager::onPacksReceived);
        connect(m_client, &MatrixClient::stickerPackAddFinished, this,
                &StickerPackManager::onSaveFinished);
        connect(m_client, &MatrixClient::stickerPackEditFinished, this,
                &StickerPackManager::onEditFinished);
        connect(m_client, &MatrixClient::stickerPackRoomsSet, this,
                &StickerPackManager::onRoomsSet);
        connect(m_client, &MatrixClient::stickerPackSnapshotMeta, this,
                [this](quint64 opId, const QVariantMap &meta) {
                    if (opId != 0 && opId == m_fetchOp)
                        m_pendingMeta = meta;
                });
        connect(m_client, &MatrixClient::stickerPacksChanged, this,
                &StickerPackManager::onPacksChanged);
        connect(m_client, &MatrixClient::stickerPackUploaded, this,
                [this](quint64 opId, const QString &url) {
                    if (m_transfer.active && opId == m_transfer.op)
                        m_transfer.lastUploaded = url;
                });
        connect(m_client, &MatrixClient::stickerPackMigrated, this,
                [this](quint64 opId, bool ok, const QString &category,
                       const QVariantMap &detail) {
                    if (opId == 0 || opId != m_migrateOp)
                        return;
                    m_migrateOp = 0;
                    m_stale = true;
                    refresh();
                    emitStateChanged();
                    Q_EMIT migrationFinished(ok, category, detail);
                });
        connect(m_client, &MatrixClient::mediaReady, this,
                [this](quint64 opId, const QString &, int,
                       const QByteArray &bytes, const QString &,
                       const QString &) {
                    if (sender() == m_exportClient.data())
                        onMediaFetched(opId, bytes);
                });
        connect(m_client, &MatrixClient::mediaFailed, this,
                [this](quint64 opId, const QString &, int, const QString &) {
                    if (sender() == m_exportClient.data())
                        onMediaFetchFailed(opId);
                });
        // Packs are account data.
        // loggedOut also fires on every in-place account SWITCH (the client
        // detaches its session), so it never deletes local choices: only
        // forgetAccount(), called from the real sign-out and removal paths.
        connect(m_client, &MatrixClient::loggedOut, this,
                &StickerPackManager::onLoggedOut);
    }
    onLoggedOut();
    Q_EMIT availableChanged();
}

bool StickerPackManager::available() const
{
    return m_client && m_client->supportsStickerPacks();
}

void StickerPackManager::setActiveRoomId(const QString &roomId)
{
    if (m_activeRoomId == roomId)
        return;
    m_activeRoomId = roomId;
    if (m_snapshotRoomId == roomId)
        return;
    m_stale = true;

    if (!m_activeRoomFetch) {
        m_activeRoomFetch = new QTimer(this);
        m_activeRoomFetch->setSingleShot(true);
        m_activeRoomFetch->setInterval(0);
        connect(m_activeRoomFetch, &QTimer::timeout, this, [this] {
            if (!m_activeRoomId.isEmpty()
                && (!m_loaded || m_stale || m_snapshotRoomId != m_activeRoomId))
                refreshWith(false);
        });
    }
    m_activeRoomFetch->start();
}

void StickerPackManager::setSelectedPackId(const QString &id)
{
    if (m_selectedPackId == id)
        return;
    if (!id.isEmpty() && m_packs->indexOfPack(id) < 0)
        return;
    m_selectedPackId = id;
    rebuildImages();
    Q_EMIT selectedPackIdChanged();
    emitStateChanged();
}

void StickerPackManager::setEditorPackId(const QString &id)
{
    if (m_editorPackId == id)
        return;
    m_editorPackId = id;
    rebuildImages();
    Q_EMIT selectedPackIdChanged();
}

void StickerPackManager::setUsage(const QString &usage)
{
    const QString normalized = usage == QLatin1String("emoticon")
        ? QStringLiteral("emoticon")
        : QStringLiteral("sticker");
    if (m_usage == normalized)
        return;
    m_usage = normalized;
    rebuildImages();
    Q_EMIT usageChanged();
    emitStateChanged();
}

void StickerPackManager::setFilter(const QString &text)
{
    const QString normalized = text.trimmed();
    if (m_filter == normalized)
        return;
    m_filter = normalized;
    rebuildImages(true);
    Q_EMIT filterChanged();
}

int StickerPackManager::usablePackCount() const
{
    const bool wantSticker = m_usage != QLatin1String("emoticon");
    int usable = 0;
    for (const stickers::Pack &pack : m_packs->packs()) {
        const int n = wantSticker ? pack.stickerCount() : pack.emoticonCount();
        if (n > 0 && !pack.hidden)
            ++usable;
    }
    return usable;
}

void StickerPackManager::refresh()
{
    refreshWith(true);
}

void StickerPackManager::refreshWith(bool deep)
{
    if (!available())
        return;
    if (m_fetchOp != 0) {
        m_refreshOwed = true;
        m_refreshOwedDeep = m_refreshOwedDeep || deep;
        return;
    }
    const quint64 opId = m_nextOpId++;
    m_fetchOp = opId;
    m_pendingMeta.clear();
    if (deep)
        m_deepRoomId = m_activeRoomId;
    const bool readDeep = deep || (!m_activeRoomId.isEmpty()
                                   && m_deepRoomId == m_activeRoomId);
    m_client->fetchStickerPacks(m_activeRoomId, opId, readDeep);
    emitStateChanged();
}

void StickerPackManager::refreshIfStale()
{
    if (!m_loaded || m_stale || m_snapshotRoomId != m_activeRoomId
        || (!m_activeRoomId.isEmpty() && m_deepRoomId != m_activeRoomId))
        refresh();
}

void StickerPackManager::onPacksChanged(const QString &roomId)
{
    if (!roomId.isEmpty() && roomId != m_snapshotRoomId) {
        bool referenced = m_snapshotAncestors.contains(roomId);
        for (const stickers::Pack &pack : m_packs->packs()) {
            if (pack.roomId == roomId) {
                referenced = true;
                break;
            }
        }
        if (!referenced)
            return;
    }
    m_stale = true;
    if (!m_loaded)
        return;
    if (!m_changeRefresh) {
        m_changeRefresh = new QTimer(this);
        m_changeRefresh->setSingleShot(true);
        m_changeRefresh->setInterval(250);
        connect(m_changeRefresh, &QTimer::timeout, this,
                [this] { refreshWith(false); });
    }
    m_changeRefresh->start();
}

void StickerPackManager::sendToRoom(const QString &roomId,
                                    const QVariantMap &image,
                                    const QString &replyToEventId)
{
    if (!m_client || roomId.isEmpty())
        return;
    const stickers::PackImage row = stickers::PackImage::fromVariantMap(image);
    if (row.url.isEmpty())
        return;
    recordCustomUse(image);
    m_client->sendSticker(roomId, QString(), row.url,
                          row.body.isEmpty() ? row.shortcode : row.body,
                          row.mimetype, static_cast<quint64>(qMax(0, row.width)),
                          static_cast<quint64>(qMax(0, row.height)),
                          static_cast<quint64>(qMax<qint64>(0, row.size)),
                          replyToEventId);
}

void StickerPackManager::sendToThread(const QString &roomId,
                                      const QString &rootId,
                                      const QVariantMap &image,
                                      const QString &replyToEventId)
{
    if (!m_client || roomId.isEmpty() || rootId.isEmpty())
        return;
    const stickers::PackImage row = stickers::PackImage::fromVariantMap(image);
    if (row.url.isEmpty())
        return;
    recordCustomUse(image);
    // No room-send fallback: a thread sticker must fail rather than land in the
    // main timeline (§8).
    m_client->sendSticker(roomId, rootId, row.url,
                          row.body.isEmpty() ? row.shortcode : row.body,
                          row.mimetype, static_cast<quint64>(qMax(0, row.width)),
                          static_cast<quint64>(qMax(0, row.height)),
                          static_cast<quint64>(qMax<qint64>(0, row.size)),
                          replyToEventId);
}

void StickerPackManager::uploadSticker(const QUrl &fileUrl,
                                       const QString &shortcode)
{
    startUpload(fileUrl, shortcode, QStringLiteral("sticker"));
}

void StickerPackManager::uploadImage(const QUrl &fileUrl,
                                     const QString &shortcode,
                                     const QString &usage)
{
    if (m_transfer.active)
        return;
    startUpload(fileUrl, shortcode,
                usage == QLatin1String("emoticon") || usage == QLatin1String("both")
                    ? usage : QStringLiteral("sticker"));
}

void StickerPackManager::startUpload(const QUrl &fileUrl,
                                     const QString &shortcode,
                                     const QString &usage)
{
    // Single-flight, like every pack write: racing writes to one account-data
    // event would misreport the loser.
    if (!m_client || m_saveOp != 0 || !available())
        return;
    // Local files only; anything else is refused before the FFI.
    const QString path = fileUrl.isLocalFile() ? fileUrl.toLocalFile()
                                               : QString{};
    if (path.isEmpty())
        return;
    const quint64 opId = m_nextOpId++;
    m_saveOp = opId;
    m_saveScope = QStringLiteral("account");
    const QString seed = shortcode.trimmed().isEmpty()
        ? QFileInfo(path).completeBaseName()
        : shortcode.trimmed();

    namespace svg = lightning::svgraster;
    QByteArray head;
    {
        QFile file(path);
        if (file.open(QIODevice::ReadOnly))
            head = file.read(svg::kMaxSourceBytes + 1);
    }
    const bool svgz = svg::isGzip(head)
        && path.endsWith(QLatin1String(".svgz"), Qt::CaseInsensitive);
    if (svg::looksLikeSvg(head) || svgz) {
        emitStateChanged();
        QPointer<StickerPackManager> self(this);
        svg::rasterizeAsync(
            head, svg::stickerPolicy(), this,
            [self, opId, seed, usage](const svg::Result &converted) {
                if (!self || self->m_saveOp != opId)
                    return;
                if (!converted.refusal.isEmpty()) {
                    self->onSaveFinished(
                        opId, false,
                        QStringLiteral("svg_") + converted.refusal, QString());
                    return;
                }
                if (!self->m_convertedDir || !self->m_convertedDir->isValid()) {
                    const QString root = svg::hooks().scratchRoot
                        ? svg::hooks().scratchRoot() : QDir::tempPath();
                    self->m_convertedDir = std::make_unique<QTemporaryDir>(
                        root + QStringLiteral("/lightning-svgsticker-XXXXXX"));
                }
                const QString dir = self->m_convertedDir->isValid()
                    ? self->m_convertedDir->path() : QString();
                const QString file = dir.isEmpty() ? QString()
                    : QDir(dir).filePath(QStringLiteral("%1.png")
                                             .arg(self->m_nextConverted++));
                QFile out(file);
                if (file.isEmpty() || !out.open(QIODevice::WriteOnly)
                    || out.write(converted.png) != converted.png.size()) {
                    self->onSaveFinished(opId, false,
                                         QStringLiteral("svg_encode"), QString());
                    return;
                }
                out.close();
                self->m_client->uploadStickerToUserPack(seed, seed, file, usage, opId);
            });
        return;
    }

    m_client->uploadStickerToUserPack(seed, seed, path, usage, opId);
    emitStateChanged();
}

QString StickerPackManager::svgMessage(const QString &reason) const
{
    return lightning::svgraster::userMessage(reason);
}

void StickerPackManager::saveSticker(const QString &url, const QString &body,
                                     const QString &mimetype, int width,
                                     int height, qint64 size)
{
    if (!canSave(url))
        return;
    const quint64 opId = m_nextOpId++;
    m_saveOp = opId;
    m_saveScope = QStringLiteral("account");
    m_client->addStickerToUserPack(body, url, body, mimetype,
                                   static_cast<quint64>(qMax(0, width)),
                                   static_cast<quint64>(qMax(0, height)),
                                   static_cast<quint64>(qMax<qint64>(0, size)),
                                   QStringLiteral("sticker"), opId);
    emitStateChanged();
}

bool StickerPackManager::canManagePack(const QString &packId) const
{
    if (!m_client || !available() || packId.isEmpty())
        return false;
    const int row = m_packs->indexOfPack(packId);
    if (row < 0)
        return false;
    const stickers::Pack &pack = m_packs->packs().at(row);
    if (pack.source != QLatin1String("room"))
        return true;
    return pack.available && pack.canManage && !pack.roomId.isEmpty();
}

QVariantMap StickerPackManager::packInfo(const QString &packId) const
{
    const int row = packId.isEmpty() ? -1 : m_packs->indexOfPack(packId);
    if (row < 0)
        return {};
    const stickers::Pack &pack = m_packs->packs().at(row);
    return QVariantMap{
        { QStringLiteral("packId"), pack.id },
        { QStringLiteral("displayName"), pack.displayName },
        { QStringLiteral("source"), pack.source },
        { QStringLiteral("canManage"), canManagePack(packId) },
        { QStringLiteral("namespace"), pack.ns },
        { QStringLiteral("roomId"), pack.roomId },
        { QStringLiteral("stateKey"), pack.stateKey },
        { QStringLiteral("available"), pack.available },
        { QStringLiteral("unavailable"), pack.unavailable },
        { QStringLiteral("legacyTwin"), pack.legacyTwin },
        { QStringLiteral("legacySubscribed"), pack.legacySubscribed },
        { QStringLiteral("usageUnsupported"), pack.usageUnsupported },
        { QStringLiteral("enabledGlobally"), pack.enabledGlobally },
    };
}

void StickerPackManager::editPack(const QString &packId, const QString &action,
                                  const QString &argA, const QString &argB)
{
    if (!m_client || m_editOp != 0 || !canManagePack(packId))
        return;
    const int row = m_packs->indexOfPack(packId);
    if (row < 0)
        return;
    const stickers::Pack &pack = m_packs->packs().at(row);
    const bool isRoom = pack.source == QLatin1String("room");
    const quint64 opId = m_nextOpId++;
    m_editOp = opId;
    m_client->editStickerPack(isRoom ? pack.roomId : QString(),
                              isRoom ? pack.stateKey : QString(),
                              isRoom ? pack.ns : QStringLiteral("legacy"),
                              action, argA, argB, opId);
    emitStateChanged();
}

void StickerPackManager::removeImageFromPack(const QString &packId,
                                             const QString &key)
{
    editPack(packId, QStringLiteral("remove_image"), key, QString());
}

void StickerPackManager::renameImageInPack(const QString &packId,
                                           const QString &from,
                                           const QString &to)
{
    if (to.isEmpty())
        return;
    editPack(packId, QStringLiteral("rename_image"), from, to);
}

void StickerPackManager::renamePack(const QString &packId, const QString &name)
{
    editPack(packId, QStringLiteral("set_name"), name, QString());
}

void StickerPackManager::setImageDescription(const QString &packId,
                                             const QString &key,
                                             const QString &description)
{
    editPack(packId, QStringLiteral("set_body"), key, description);
}

void StickerPackManager::deletePack(const QString &packId)
{
    m_pendingRoomEdits.remove(packId);
    editPack(packId, QStringLiteral("delete_pack"), QString(), QString());
}

void StickerPackManager::removePack(const QString &packId)
{
    const int row = m_packs->indexOfPack(packId);
    if (row < 0 || m_packs->packs().at(row).source != QLatin1String("room"))
        return;
    m_pendingRoomEdits.remove(packId);
    editPack(packId, QStringLiteral("remove_pack"), QString(), QString());
}

void StickerPackManager::onEditFinished(quint64 opId, bool ok,
                                        const QString &category,
                                        const QString &shortcode)
{
    if (opId == 0 || opId != m_editOp)
        return;
    // A removed pack leaves an empty state event, so its key still exists on
    // the server while absent from the snapshot; try the next key instead.
    if (!ok && category == QLatin1String("pack_exists")
        && opId == m_createOp && m_createTried.size() < 8) {
        m_editOp = 0;
        m_createOp = 0;
        dispatchRoomPackCreate();
        if (m_editOp != 0)
            return;
    }
    m_editOp = 0;
    m_createOp = 0;
    m_createTried.clear();
    m_createRoomId.clear();
    m_createName.clear();
    m_createUsage.clear();
    if (ok && !m_savingRoomPackId.isEmpty())
        m_pendingRoomEdits.remove(m_savingRoomPackId);
    m_savingRoomPackId.clear();
    if (ok) {
        m_stale = true;
        refresh();
    }
    emitStateChanged();
    Q_EMIT editFinished(ok, category, shortcode);
}

void StickerPackManager::setRoomPackEnabled(const QString &packId,
                                            bool enabled)
{
    if (!m_client || !available() || m_roomsOp != 0)
        return;
    const int row = m_packs->indexOfPack(packId);
    if (row < 0)
        return;
    const stickers::Pack &pack = m_packs->packs().at(row);
    if (pack.source != QLatin1String("room") || pack.roomId.isEmpty())
        return;
    const quint64 opId = m_nextOpId++;
    m_roomsOp = opId;
    m_client->setStickerRoomPackEnabled(pack.roomId, pack.stateKey, pack.ns,
                                        enabled, opId);
    emitStateChanged();
}

void StickerPackManager::onRoomsSet(quint64 opId, bool ok,
                                    const QString &category, const QString &,
                                    const QString &, bool enabled,
                                    const QString &mirror)
{
    if (opId == 0 || opId != m_roomsOp)
        return;
    m_roomsOp = 0;
    m_lastMirrorFailed = ok && mirror == QLatin1String("failed");
    if (ok) {
        m_stale = true;
        refresh();
    }
    emitStateChanged();
    Q_EMIT roomPackToggleFinished(ok, category, enabled);
}

void StickerPackManager::saveStickerToRoom(const QString &roomId,
                                           const QString &url,
                                           const QString &body,
                                           const QString &mimetype, int width,
                                           int height, qint64 size)
{
    if (!canSaveToRoom(roomId, url))
        return;
    const RoomPackTarget target = roomSaveTarget(roomId);
    if (target.stateKey.isNull())
        return;
    const quint64 opId = m_nextOpId++;
    m_saveOp = opId;
    m_saveScope = QStringLiteral("room");
    m_client->addStickerToRoomPack(roomId, target.stateKey, target.ns, body,
                                   url, body,
                                   mimetype,
                                   static_cast<quint64>(qMax(0, width)),
                                   static_cast<quint64>(qMax(0, height)),
                                   static_cast<quint64>(qMax<qint64>(0, size)),
                                   opId);
    emitStateChanged();
}

bool StickerPackManager::canSaveToRoom(const QString &roomId,
                                       const QString &url) const
{
    if (!canSave(url) || roomId.isEmpty())
        return false;
    return m_loaded && m_snapshotRoomId == roomId
        && !roomSaveTarget(roomId).stateKey.isNull();
}

StickerPackManager::RoomPackTarget
StickerPackManager::roomSaveTarget(const QString &roomId) const
{
    RoomPackTarget legacy;
    for (const stickers::Pack &pack : m_packs->packs()) {
        if (pack.source != QLatin1String("room") || pack.roomId != roomId
            || !pack.available || !pack.canManage || !pack.packSticker)
            continue;
        if (pack.ns == QLatin1String("stable"))
            return { pack.stateKey.isNull() ? QStringLiteral("") : pack.stateKey,
                     QStringLiteral("stable") };
        if (legacy.stateKey.isNull())
            legacy = { pack.stateKey.isNull() ? QStringLiteral("") : pack.stateKey,
                       QStringLiteral("legacy") };
    }
    if (!legacy.stateKey.isNull())
        return legacy;
    if (m_snapshotRoomId == roomId && m_snapshotRoomCanManage)
        return { freshStateKey(roomId), QStringLiteral("stable") };
    return {};
}

QString StickerPackManager::freshStateKey(const QString &roomId,
                                          const QSet<QString> &alsoTaken) const
{
    QSet<QString> taken = alsoTaken;
    for (const stickers::Pack &pack : m_packs->packs()) {
        if (pack.roomId == roomId)
            taken.insert(pack.stateKey);
    }
    QString key = QStringLiteral("stickers");
    for (int n = 2; taken.contains(key); ++n)
        key = QStringLiteral("stickers-%1").arg(n);
    return key;
}

void StickerPackManager::dispatchRoomPackCreate()
{
    if (!m_client || !available()
        || !(m_snapshotRoomId == m_createRoomId && m_snapshotRoomCanManage))
        return;
    const QString key = freshStateKey(m_createRoomId, m_createTried);
    m_createTried.insert(key);
    const quint64 opId = m_nextOpId++;
    m_editOp = opId;
    m_createOp = opId;
    m_client->createStickerRoomPack(m_createRoomId, key, m_createName,
                                    m_createUsage, opId);
    emitStateChanged();
}

void StickerPackManager::createRoomPack(const QString &roomId,
                                        const QString &name,
                                        const QString &usage)
{
    if (!m_client || !available() || m_editOp != 0 || roomId.isEmpty())
        return;
    if (!(m_snapshotRoomId == roomId && m_snapshotRoomCanManage))
        return;
    m_createRoomId = roomId;
    m_createName = name.trimmed();
    m_createUsage = usage == QLatin1String("emoticon")
            || usage == QLatin1String("sticker")
        ? usage : QStringLiteral("both");
    m_createTried.clear();
    dispatchRoomPackCreate();
}

bool StickerPackManager::canCreateUserPack() const
{
    return m_client && available() && m_editOp == 0 && m_saveOp == 0
        && !m_transfer.active;
}

void StickerPackManager::createUserPack(const QString &name,
                                        const QString &usage)
{
    if (!canCreateUserPack())
        return;
    const QString kind = usage == QLatin1String("emoticon")
            || usage == QLatin1String("sticker")
        ? usage : QStringLiteral("both");
    const quint64 opId = m_nextOpId++;
    m_editOp = opId;
    m_client->editStickerPack(QString(), QString(), QStringLiteral("legacy"),
                              QStringLiteral("create_user_pack"),
                              name.trimmed(), kind, opId);
    emitStateChanged();
}

bool StickerPackManager::stageRoomPackEdit(const QString &packId,
                                           const QString &action,
                                           const QString &argA,
                                           const QString &argB)
{
    if (m_editOp != 0 || !canManagePack(packId))
        return false;
    const int row = m_packs->indexOfPack(packId);
    if (row < 0 || m_packs->packs().at(row).source != QLatin1String("room"))
        return false;
    const bool remove = action == QLatin1String("remove_image");
    const bool rename = action == QLatin1String("rename_image");
    const bool body = action == QLatin1String("set_body");
    const bool name = action == QLatin1String("set_name");
    const bool usage = action == QLatin1String("set_usage");
    if (!remove && !rename && !body && !name && !usage)
        return false;
    if (rename && argB.isEmpty())
        return false;
    if (usage && argA != QLatin1String("emoticon")
        && argA != QLatin1String("sticker") && argA != QLatin1String("both"))
        return false;

    PendingRoomEdits &pending = m_pendingRoomEdits[packId];
    if (remove || rename || body) {
        const QString original = argA;
        const QString current = pending.rowKeys.value(original, original);
        if (rename) {
            qsizetype renameAt = -1;
            for (qsizetype i = 0; i < pending.edits.size(); ++i) {
                const QVariantMap edit = pending.edits.at(i).toMap();
                if (edit.value(QStringLiteral("op")).toString()
                        == QLatin1String("rename")
                    && edit.value(QStringLiteral("from")).toString()
                        == original) {
                    renameAt = i;
                    break;
                }
            }
            if (renameAt >= 0) {
                QVariantMap edit = pending.edits.at(renameAt).toMap();
                edit.insert(QStringLiteral("to"), argB);
                pending.edits[renameAt] = edit;
            } else {
                pending.edits.append(QVariantMap{
                    { QStringLiteral("op"), QStringLiteral("rename") },
                    { QStringLiteral("from"), current },
                    { QStringLiteral("to"), argB } });
            }
            // A description or removal staged after the rename names the new key.
            for (qsizetype i = renameAt >= 0 ? renameAt + 1 : pending.edits.size();
                 i < pending.edits.size(); ++i) {
                QVariantMap edit = pending.edits.at(i).toMap();
                if (edit.value(QStringLiteral("key")).toString() == current) {
                    edit.insert(QStringLiteral("key"), argB);
                    pending.edits[i] = edit;
                }
            }
            pending.rowKeys.insert(original, argB);
        } else if (remove) {
            for (qsizetype i = pending.edits.size(); i-- > 0;) {
                const QVariantMap edit = pending.edits.at(i).toMap();
                if (edit.value(QStringLiteral("op")).toString()
                        == QLatin1String("body")
                    && edit.value(QStringLiteral("key")).toString() == current)
                    pending.edits.removeAt(i);
            }
            bool staged = false;
            for (const QVariant &value : pending.edits) {
                const QVariantMap edit = value.toMap();
                if (edit.value(QStringLiteral("op")).toString()
                        == QLatin1String("remove")
                    && edit.value(QStringLiteral("key")).toString() == current) {
                    staged = true;
                    break;
                }
            }
            if (!staged) {
                pending.edits.append(QVariantMap{
                    { QStringLiteral("op"), QStringLiteral("remove") },
                    { QStringLiteral("key"), current } });
            }
        } else {
            for (qsizetype i = pending.edits.size(); i-- > 0;) {
                const QVariantMap edit = pending.edits.at(i).toMap();
                if (edit.value(QStringLiteral("op")).toString()
                        == QLatin1String("body")
                    && edit.value(QStringLiteral("key")).toString() == current)
                    pending.edits.removeAt(i);
            }
            pending.edits.append(QVariantMap{
                { QStringLiteral("op"), QStringLiteral("body") },
                { QStringLiteral("key"), current },
                { QStringLiteral("body"), argB } });
        }
    } else if (name) {
        pending.name = argA;
        pending.hasName = true;
    } else {
        pending.usage = argA;
        pending.hasUsage = true;
    }
    emitStateChanged();
    return true;
}

void StickerPackManager::stageRoomPackUploads(const QString &packId,
                                              const QVariantList &fileUrls)
{
    if (m_editOp != 0 || !canManagePack(packId))
        return;
    const int row = m_packs->indexOfPack(packId);
    if (row < 0 || m_packs->packs().at(row).source != QLatin1String("room"))
        return;
    QSet<QString> reserved;
    for (const stickers::PackImage &image : m_packs->packs().at(row).images)
        reserved.insert(image.key);
    const auto existing = m_pendingRoomEdits.constFind(packId);
    if (existing != m_pendingRoomEdits.constEnd()) {
        for (const QVariant &value : existing->uploads)
            reserved.insert(value.toMap().value(QStringLiteral("shortcode"))
                                .toString());
        for (const QString &code : existing->rowKeys)
            reserved.insert(code);
    }
    QVariantList staged;
    for (const QVariant &value : fileUrls) {
        const QUrl url = value.toUrl().isValid() ? value.toUrl()
                                                 : QUrl(value.toString());
        if (!url.isLocalFile())
            continue;
        const QString path = url.toLocalFile();
        const QString base =
            QFileInfo(path).completeBaseName().normalized(
                QString::NormalizationForm_C);
        QString code = stickers::archive::proposeShortcode(base);
        if (code.isEmpty())
            code = QStringLiteral("image");
        code = reserveShortcode(code, reserved);
        staged.append(QVariantMap{
            { QStringLiteral("path"), path },
            { QStringLiteral("shortcode"), code },
            { QStringLiteral("body"), base } });
    }
    if (staged.isEmpty())
        return;
    m_pendingRoomEdits[packId].uploads.append(staged);
    emitStateChanged();
}

void StickerPackManager::saveRoomPackEdits(const QString &packId)
{
    if (m_editOp != 0 || !canManagePack(packId)
        || !hasRoomPackEdits(packId))
        return;
    auto it = m_pendingRoomEdits.find(packId);
    if (it == m_pendingRoomEdits.end())
        return;
    const int row = m_packs->indexOfPack(packId);
    if (row < 0 || m_packs->packs().at(row).source != QLatin1String("room"))
        return;
    const stickers::Pack &pack = m_packs->packs().at(row);
    QJsonArray edits;
    for (const QVariant &value : it->edits)
        edits.append(QJsonObject::fromVariantMap(value.toMap()));
    QJsonArray uploads;
    for (const QVariant &value : it->uploads)
        uploads.append(QJsonObject::fromVariantMap(value.toMap()));
    QJsonObject payload;
    payload.insert(QStringLiteral("edits"), edits);
    payload.insert(QStringLiteral("uploads"), uploads);
    if (it->hasName)
        payload.insert(QStringLiteral("name"), it->name);
    if (it->hasUsage)
        payload.insert(QStringLiteral("usage"), it->usage);
    const QByteArray body =
        QJsonDocument(payload).toJson(QJsonDocument::Compact);
    const quint64 opId = m_nextOpId++;
    m_editOp = opId;
    m_savingRoomPackId = packId;
    m_client->saveStickerRoomPack(pack.roomId, pack.stateKey, pack.ns,
                                  QString::fromUtf8(body), opId);
    emitStateChanged();
}

void StickerPackManager::discardRoomPackEdits(const QString &packId)
{
    if (m_pendingRoomEdits.remove(packId) > 0)
        emitStateChanged();
}

bool StickerPackManager::hasRoomPackEdits(const QString &packId) const
{
    const auto it = m_pendingRoomEdits.constFind(packId);
    if (it == m_pendingRoomEdits.constEnd())
        return false;
    return !it->edits.isEmpty() || !it->uploads.isEmpty() || it->hasName
        || it->hasUsage;
}

int StickerPackManager::roomPackEditCount(const QString &packId) const
{
    const auto it = m_pendingRoomEdits.constFind(packId);
    if (it == m_pendingRoomEdits.constEnd())
        return 0;
    return int(it->edits.size() + it->uploads.size()) + (it->hasName ? 1 : 0)
        + (it->hasUsage ? 1 : 0);
}

void StickerPackManager::setPackUsage(const QString &packId,
                                      const QString &usage)
{
    const int row = m_packs->indexOfPack(packId);
    if (row < 0 || m_packs->packs().at(row).ns != QLatin1String("stable"))
        return;
    if (usage != QLatin1String("emoticon") && usage != QLatin1String("sticker")
        && usage != QLatin1String("both"))
        return;
    editPack(packId, QStringLiteral("set_usage"), usage, QString());
}

QVariantMap StickerPackManager::userPackMigrationPreview() const
{
    const int row = m_packs->indexOfPack(QStringLiteral("user"));
    if (row < 0)
        return {};
    int emoji = 0, stickersOnly = 0, both = 0, invalid = 0;
    for (const stickers::PackImage &image : m_packs->packs().at(row).images) {
        if (!image.keyValid) {
            ++invalid;
            continue;
        }
        if (image.isEmoticon && !image.isSticker)
            ++emoji;
        else if (image.isSticker && !image.isEmoticon)
            ++stickersOnly;
        else
            ++both;
    }
    return QVariantMap{
        { QStringLiteral("emoji"), emoji },
        { QStringLiteral("stickers"), stickersOnly },
        { QStringLiteral("both"), both },
        { QStringLiteral("invalid"), invalid },
        { QStringLiteral("total"), emoji + stickersOnly + both + invalid },
    };
}

void StickerPackManager::migrateUserPack(bool startNew)
{
    if (!m_client || !available() || m_migrateOp != 0 || m_editOp != 0
        || m_transfer.active)
        return;
    if (m_packs->indexOfPack(QStringLiteral("user")) < 0)
        return;
    m_migrateOp = m_nextOpId++;
    m_client->migrateUserStickerPack(m_migrateOp, startNew);
    emitStateChanged();
}

bool StickerPackManager::canCreateRoomPack(const QString &roomId) const
{
    return available() && !roomId.isEmpty() && m_loaded
        && m_snapshotRoomId == roomId && m_snapshotRoomCanManage;
}

bool StickerPackManager::isSaved(const QString &url) const
{
    return !url.isEmpty() && m_savedUrls.contains(url);
}

bool StickerPackManager::canSave(const QString &url) const
{
    if (!available() || m_saveOp != 0)
        return false;
    if (!url.startsWith(QLatin1String("mxc://")))
        return false;
    return true;
}

QVariantList StickerPackManager::reactionEmoticons() const
{
    // The emoji picker's custom strip re-reads this on every state change;
    // the rows only change with the revision, which every mutation bumps.
    if (m_reactionRowsRevision == m_revision)
        return m_reactionRows;
    stalltrace::Scope stallScope("pack-reaction-rows");
    QElapsedTimer timer;
    if (packsTraceEnabled()) timer.start();
    QVariantList rows;
    QSet<QString> seen;
    const auto take = [&](const QVariantList &list) {
        for (const QVariant &v : list) {
            const QString url = v.toMap().value(QStringLiteral("url")).toString();
            if (url.isEmpty() || seen.contains(url))
                continue;
            seen.insert(url);
            rows.append(v);
        }
    };
    take(favourites());
    take(customRecents());
    take(collectEmoticons(QString(), 0, false));
    if (packsTraceEnabled())
        qCInfo(lcStickers).nospace() << "packs_trace phase=reaction_rows packs="
            << m_packs->count() << " rows=" << rows.size()
            << " ms=" << timer.elapsed();
    m_reactionRows = rows;
    m_reactionRowsRevision = m_revision;
    return rows;
}

QVariantList StickerPackManager::packEmoticons(const QString &packId) const
{
    if (packId.isEmpty())
        return {};
    return collectEmoticons(QString(), 0, false, packId);
}

QVariantList StickerPackManager::findEmoticons(const QString &prefix,
                                               int limit) const
{
    stalltrace::Scope stallScope("pack-completion-search");
    QElapsedTimer timer;
    if (packsTraceEnabled()) timer.start();
    const int bound = limit > 0 ? qMin(limit, kMaxCompletionRows)
                                : kMaxCompletionRows;
    QVariantList rows = collectEmoticons(prefix, bound, true);
    if (packsTraceEnabled())
        qCInfo(lcStickers).nospace() << "packs_trace phase=completion_search packs="
            << m_packs->count() << " rows=" << rows.size()
            << " query_chars=" << prefix.size() << " ms=" << timer.elapsed();
    return rows;
}

QVariantList StickerPackManager::collectEmoticons(const QString &prefix,
                                                 int limit,
                                                 bool uniqueShortcodes,
                                                 const QString &packId) const
{
    QVariantList rows;
    QSet<QString> seen;
    for (const stickers::Pack &pack : m_packs->packs()) {
        if (!packId.isEmpty() && pack.id != packId)
            continue;
        for (const stickers::PackImage &image : pack.images) {
            if (limit > 0 && rows.size() >= limit)
                return rows;
            if (!image.isEmoticon || pack.hidden)
                continue;
            if (uniqueShortcodes && !image.keyValid)
                continue;
            if (!prefix.isEmpty()
                && !image.shortcode.startsWith(prefix, Qt::CaseInsensitive))
                continue;
            if (uniqueShortcodes) {
                const QString identity = image.key + QChar(0x1f) + image.url;
                if (seen.contains(identity))
                    continue;
                seen.insert(identity);
            }
            QVariantMap row = image.toVariantMap();
            row.insert(QStringLiteral("packName"), pack.displayName);
            row.insert(QStringLiteral("packId"), pack.id);
            rows.append(row);
        }
    }
    return rows;
}

QString StickerPackManager::shortcodeForUrl(const QString &url) const
{
    if (url.isEmpty())
        return {};
    for (const stickers::Pack &pack : m_packs->packs()) {
        for (const stickers::PackImage &image : pack.images) {
            if (image.isEmoticon && image.url == url)
                return image.shortcode;
        }
    }
    return {};
}

QString StickerPackManager::uniqueEmoticonUrl(const QString &shortcode) const
{
    if (shortcode.isEmpty())
        return {};
    QString found;
    for (const stickers::Pack &pack : m_packs->packs()) {
        for (const stickers::PackImage &image : pack.images) {
            if (!image.isEmoticon || !image.keyValid || image.key != shortcode)
                continue;
            if (!found.isEmpty() && found != image.url)
                return {};
            found = image.url;
        }
    }
    return found;
}

QVariantMap StickerPackManager::emoticon(const QString &shortcode) const
{
    if (shortcode.isEmpty())
        return {};
    for (const stickers::Pack &pack : m_packs->packs()) {
        for (const stickers::PackImage &image : pack.images) {
            if (image.isEmoticon && image.keyValid && image.key == shortcode) {
                QVariantMap row = image.toVariantMap();
                row.insert(QStringLiteral("packName"), pack.displayName);
                return row;
            }
        }
    }
    return {};
}

void StickerPackManager::applySnapshotForTest(const QString &roomId,
                                              bool roomCanManage,
                                              const QVariantList &packs)
{
    applySnapshot(roomId, roomCanManage, packs);
}

void StickerPackManager::onPacksReceived(quint64 opId, const QString &roomId,
                                         bool roomCanManage,
                                         const QVariantList &packs)
{
    if (opId == 0 || opId != m_fetchOp)
        return;
    m_fetchOp = 0;
    m_snapshotMeta = m_pendingMeta;
    m_snapshotAncestors = m_snapshotMeta.value(QStringLiteral("canonicalAncestorIds"))
                              .toStringList();
    m_pendingMeta.clear();
    // A failed /state scan drops packs only the server knows of; they did not go.
    applySnapshot(roomId, roomCanManage, packs,
                  m_snapshotMeta.value(QStringLiteral("roomScanFailed")).toBool());
    if (m_refreshOwed) {
        const bool deep = m_refreshOwedDeep;
        m_refreshOwed = false;
        m_refreshOwedDeep = false;
        refreshWith(deep);
    }
}

void StickerPackManager::onSaveFinished(quint64 opId, bool ok,
                                        const QString &category,
                                        const QString &shortcode)
{
    if (opId != 0 && opId == m_republishOp)
        dropRepublishScratch();
    if (opId == 0 || opId != m_saveOp)
        return;
    m_saveOp = 0;
    if (m_transfer.active && opId == m_transfer.op) {
        onBatchItemFinished(ok, category, shortcode);
        return;
    }
    const QString scope = m_saveScope.isEmpty() ? QStringLiteral("account")
                                                : m_saveScope;
    m_saveScope.clear();
    if (ok) {
        m_stale = true;
        refresh();
    }
    emitStateChanged();
    Q_EMIT saveFinished(ok, category, shortcode, scope);
}

void StickerPackManager::onLoggedOut()
{
    ++m_transferGeneration;
    stopExportWorker();
    m_transfer = Transfer();
    m_importDir.reset();
    if (m_transferWatchdog)
        m_transferWatchdog->stop();
    m_fetchOp = 0;
    m_saveOp = 0;
    m_editOp = 0;
    m_saveScope.clear();
    m_pendingRoomEdits.clear();
    m_savingRoomPackId.clear();
    m_roomsOp = 0;
    m_migrateOp = 0;
    m_republishKey.clear();
    m_republishAccount.clear();
    dropRepublishScratch();
    // Another account must never retry this one's batch (or reuse its media).
    m_failedUploads.clear();
    m_failedUploadsAccount.clear();
    m_failedUploadsPackId.clear();
    m_refreshOwed = false;
    m_refreshOwedDeep = false;
    m_deepRoomId.clear();
    m_pendingMeta.clear();
    m_snapshotMeta.clear();
    m_lastMirrorFailed = false;
    m_loaded = false;
    m_stale = true;
    m_snapshotRoomId.clear();
    m_snapshotRoomCanManage = false;
    m_savedUrls.clear();
    m_packs->clear();
    m_images->clear();
    m_editorImages->clear();
    if (!m_filter.isEmpty()) {
        m_filter.clear();
        Q_EMIT filterChanged();
    }
    if (!m_selectedPackId.isEmpty()) {
        m_selectedPackId.clear();
        Q_EMIT selectedPackIdChanged();
    }
    m_editorPackId.clear();
    emitStateChanged();
}

void StickerPackManager::applySnapshot(const QString &roomId,
                                       bool roomCanManage,
                                       const QVariantList &packs,
                                       bool keepRoomPacks)
{
    stalltrace::Scope stallScope("pack-snapshot");
    QElapsedTimer timer;
    if (packsTraceEnabled()) timer.start();
    QList<stickers::Pack> rows;
    rows.reserve(packs.size());
    m_savedUrls.clear();
    const QStringList hiddenIds = [this] {
        QStringList ids;
        for (const QVariant &v : readLocalList(QStringLiteral("hidden")))
            ids << v.toString();
        return ids;
    }();
    for (const QVariant &value : packs) {
        stickers::Pack pack = packFromVariant(value.toMap());
        if (pack.id.isEmpty())
            continue;
        pack.hidden = hiddenIds.contains(pack.id);
        if (pack.source == QLatin1String("user")) {
            for (const stickers::PackImage &image : pack.images)
                m_savedUrls.insert(image.url);
        }
        rows.append(pack);
    }
    if (keepRoomPacks && !roomId.isEmpty() && roomId == m_snapshotRoomId) {
        for (const stickers::Pack &old : m_packs->packs()) {
            if (old.source != QLatin1String("room") || old.roomId != roomId)
                continue;
            if (std::none_of(rows.cbegin(), rows.cend(),
                             [&](const stickers::Pack &p) { return p.id == old.id; }))
                rows.append(old);
        }
    }
    const qint64 parseMs = packsTraceEnabled() ? timer.elapsed() : 0;
    qsizetype imageCount = 0;
    if (packsTraceEnabled()) {
        for (const auto &pack : rows) imageCount += pack.images.size();
    }
    m_packs->reset(rows);
    m_snapshotRoomId = roomId;
    m_snapshotRoomCanManage = roomCanManage;
    m_loaded = true;
    m_stale = false;

    const QString previous = m_selectedPackId;
    if (m_selectedPackId.isEmpty() || m_packs->indexOfPack(m_selectedPackId) < 0) {
        m_selectedPackId.clear();
        const bool wantSticker = m_usage != QLatin1String("emoticon");
        for (const stickers::Pack &pack : rows) {
            const int n =
                wantSticker ? pack.stickerCount() : pack.emoticonCount();
            if (n > 0 && !pack.hidden) {
                m_selectedPackId = pack.id;
                break;
            }
        }
        if (m_selectedPackId.isEmpty() && !rows.isEmpty())
            m_selectedPackId = rows.first().id;
    }
    rebuildImages();
    if (packsTraceEnabled())
        qCInfo(lcStickers).nospace() << "packs_trace phase=snapshot packs="
            << rows.size() << " images=" << imageCount
            << " parse_ms=" << parseMs << " total_ms=" << timer.elapsed();
    if (m_selectedPackId != previous)
        Q_EMIT selectedPackIdChanged();
    emitStateChanged();
}

void StickerPackManager::rebuildImages(bool keepUnchangedRows)
{
    const QString editorId =
        m_editorPackId.isEmpty() ? m_selectedPackId : m_editorPackId;
    const int editorRow = m_packs->indexOfPack(editorId);
    if (editorRow < 0)
        m_editorImages->clear();
    else
        m_editorImages->reset(m_packs->packs().at(editorRow).images);
    const bool wantSticker = m_usage != QLatin1String("emoticon");
    if (!m_filter.isEmpty()) {
        QList<stickers::PackImage> matches;
        QSet<QString> seen;
        for (const stickers::Pack &pack : m_packs->packs()) {
            if (pack.hidden)
                continue;
            for (const stickers::PackImage &image : pack.images) {
                if (!(wantSticker ? image.isSticker : image.isEmoticon))
                    continue;
                if (!image.shortcode.contains(m_filter, Qt::CaseInsensitive)
                    && !image.key.contains(m_filter, Qt::CaseInsensitive)
                    && !image.body.contains(m_filter, Qt::CaseInsensitive))
                    continue;
                if (seen.contains(image.url))
                    continue;
                seen.insert(image.url);
                matches.append(image);
            }
        }
        if (!keepUnchangedRows || !m_images->sameRows(matches))
            m_images->reset(matches);
        return;
    }
    const int row = m_packs->indexOfPack(m_selectedPackId);
    if (row < 0) {
        m_images->clear();
        return;
    }
    const stickers::Pack &pack = m_packs->packs().at(row);
    QList<stickers::PackImage> narrowed;
    narrowed.reserve(pack.images.size());
    for (const stickers::PackImage &image : pack.images) {
        if (wantSticker ? image.isSticker : image.isEmoticon)
            narrowed.append(image);
    }
    m_images->reset(narrowed);
}

QString StickerPackManager::sanitizeShortcode(const QString &raw) const
{
    return stickers::archive::sanitizeShortcode(raw);
}

QString StickerPackManager::shortcodeError(const QString &packId,
                                           const QString &current,
                                           const QString &candidate) const
{
    if (candidate.isEmpty())
        return tr("Enter a name.");
    if (candidate.size() > stickers::archive::kMaxShortcodeChars)
        return tr("Names can be at most 100 characters (this one has %1).")
            .arg(candidate.size());
    if (!stickers::archive::isValidShortcode(candidate))
        return tr("Use only letters, numbers, - and _ (no spaces, colons "
                  "or accents).");
    const int row = m_packs->indexOfPack(packId);
    if (row >= 0 && candidate != current) {
        for (const stickers::PackImage &image : m_packs->packs().at(row).images) {
            if (image.key == candidate && image.key != current)
                return tr("Another image in this pack already uses that name.");
        }
    }
    return {};
}

QSet<QString> StickerPackManager::userPackShortcodes() const
{
    QSet<QString> taken;
    const int row = m_packs->indexOfPack(QStringLiteral("user"));
    if (row < 0)
        return taken;
    for (const stickers::PackImage &image : m_packs->packs().at(row).images)
        taken.insert(image.key);
    return taken;
}

void StickerPackManager::beginTransfer(const QString &kind, const QString &name,
                                       int total)
{
    m_transfer = Transfer();
    m_transfer.active = true;
    m_transfer.kind = kind;
    m_transfer.name = name;
    m_transfer.total = total;
    m_transfer.generation = ++m_transferGeneration;
    if (!m_transferWatchdog) {
        m_transferWatchdog = new QTimer(this);
        m_transferWatchdog->setSingleShot(true);
        m_transferWatchdog->setInterval(120 * 1000);
        connect(m_transferWatchdog, &QTimer::timeout, this, [this] {
            if (!m_transfer.active)
                return;
            if (m_transfer.kind == QLatin1String("export")) {
                if (m_transfer.pending.isEmpty()) {
                    finishTransfer(false, QStringLiteral("timeout"));
                    return;
                }
                m_transfer.failed += int(m_transfer.pending.size())
                    + (m_transfer.total - m_transfer.nextFetch);
                cancelExportDownloads();
                m_transfer.nextFetch = m_transfer.total;
                m_transferWatchdog->start();
                pumpExport();
            } else {
                if (m_transfer.kind == QLatin1String("upload") && m_transfer.op) {
                    BatchItem &pending = m_transfer.items[m_transfer.index - 1];
                    if (!m_transfer.lastUploaded.isEmpty())
                        pending.reuseUrl = m_transfer.lastUploaded;
                    const auto remaining = m_transfer.items.mid(m_transfer.index - 1);
                    m_transfer.retry.append(remaining);
                    m_transfer.failed += int(remaining.size());
                    ++m_transfer.unconfirmed;
                }
                m_saveOp = 0;
                finishTransfer(m_transfer.added > 0, QStringLiteral("timeout"));
            }
        });
    }
    m_transferWatchdog->start();
}

void StickerPackManager::finishTransfer(bool ok, const QString &category)
{
    stopExportWorker();
    const Transfer done = m_transfer;
    if (done.kind == QLatin1String("upload")) {
        m_failedUploads = done.retry;
        m_failedUploadsPackId = done.packId;
        m_failedUploadsAccount = m_client ? m_client->currentUserId() : QString();
    }
    m_transfer = Transfer();
    m_importDir.reset();
    if (m_transferWatchdog)
        m_transferWatchdog->stop();
    if (done.kind != QLatin1String("export") && done.added > 0) {
        m_stale = true;
        refresh();
    }
    emitStateChanged();
    Q_EMIT transferFinished(done.kind, ok, category, done.added, done.skipped,
                            done.failed,
                            done.kind == QLatin1String("emoji") ? done.firstCode
                                                                : done.name,
                            done.unconfirmed, done.cancelled);
}

void StickerPackManager::startBatch(const QString &kind, const QString &name,
                                    const QList<BatchItem> &items,
                                    int alreadySkipped)
{
    beginTransfer(kind, name, int(items.size()) + alreadySkipped);
    m_transfer.skipped = alreadySkipped;
    m_transfer.done = alreadySkipped;
    m_transfer.items = items;
    m_transfer.taken = userPackShortcodes();
    advanceBatch();
}

void StickerPackManager::advanceBatch()
{
    while (m_transfer.active) {
        if (m_transfer.index >= m_transfer.items.size()) {
            const bool failedAll =
                m_transfer.added == 0 && m_transfer.failed > 0;
            finishTransfer(!failedAll,
                           failedAll ? (m_transfer.category.isEmpty()
                                            ? QStringLiteral("rejected")
                                            : m_transfer.category)
                                     : QString());
            return;
        }
        const BatchItem item = m_transfer.items.at(m_transfer.index++);
        if ((!item.path.isEmpty() || !item.reuseUrl.isEmpty())
            && m_transfer.taken.contains(item.shortcode)) {
            ++m_transfer.skipped;
            ++m_transfer.done;
            continue;
        }
        if (!m_client || !available()) {
            ++m_transfer.failed;
            ++m_transfer.done;
            continue;
        }
        const quint64 opId = m_nextOpId++;
        m_saveOp = opId;
        m_saveScope = QStringLiteral("account");
        m_transfer.op = opId;
        m_transfer.taken.insert(item.shortcode);
        if (!m_transfer.packId.isEmpty())
            m_ownAddedKeys[m_transfer.packId].insert(item.shortcode);
        m_transfer.lastUploaded.clear();
        m_transferWatchdog->start();
        if (!item.roomId.isEmpty()) {
            m_saveScope = QStringLiteral("room");
            m_client->uploadStickerToRoomPack(item.roomId, item.stateKey, item.ns,
                                              item.shortcode, item.body, item.path,
                                              item.reuseUrl, opId);
        } else if (!item.path.isEmpty()) {
            m_client->uploadStickerToUserPack(item.shortcode, item.body,
                                              item.path, item.usage, opId);
        } else {
            m_client->addStickerToUserPack(item.shortcode, item.url, item.body,
                                           item.mimetype, 0, 0, 0, item.usage,
                                           opId);
        }
        emitStateChanged();
        return;
    }
}

void StickerPackManager::onBatchItemFinished(bool ok, const QString &category,
                                             const QString &shortcode)
{
    if (!m_transfer.active)
        return;
    ++m_transfer.done;
    m_transfer.op = 0;
    if (ok) {
        ++m_transfer.added;
        if (!m_transfer.packId.isEmpty() && !shortcode.isEmpty())
            m_ownAddedKeys[m_transfer.packId].insert(shortcode);
        if (m_transfer.firstCode.isEmpty())
            m_transfer.firstCode = shortcode;
    } else if (category == QLatin1String("duplicate")) {
        ++m_transfer.skipped;
    } else if (m_transfer.kind == QLatin1String("upload")) {
        ++m_transfer.failed;
        // A transport failure may have lost only the reply to a write that landed.
        if (category == QLatin1String("network"))
            ++m_transfer.unconfirmed;
        if (m_transfer.category.isEmpty())
            m_transfer.category = category;
        if (m_transfer.index > 0 && m_transfer.index <= m_transfer.items.size()) {
            BatchItem again = m_transfer.items.at(m_transfer.index - 1);
            if (!m_transfer.lastUploaded.isEmpty())
                again.reuseUrl = m_transfer.lastUploaded;
            m_transfer.retry.append(again);
        }
    } else if (category == QLatin1String("pack_full")) {
        const int left = int(m_transfer.items.size()) - m_transfer.index;
        m_transfer.failed += 1 + left;
        m_transfer.done += left;
        m_transfer.index = int(m_transfer.items.size());
        m_transfer.category = category;
    } else {
        ++m_transfer.failed;
        if (m_transfer.category.isEmpty())
            m_transfer.category = category;
    }
    advanceBatch();
}

void StickerPackManager::uploadImagesToPack(const QString &packId,
                                            const QVariantList &fileUrls)
{
    if (!m_client || !available() || m_transfer.active || m_saveOp != 0
        || m_editOp != 0 || !canManagePack(packId))
        return;
    const stickers::Pack pack = m_packs->packs().at(m_packs->indexOfPack(packId));
    if (pack.source != QLatin1String("room") || pack.roomId.isEmpty())
        return;
    QList<BatchItem> items;
    QSet<QString> reserved;
    for (const stickers::PackImage &image : pack.images)
        reserved.insert(image.key);
    for (const QVariant &value : fileUrls) {
        const QUrl url = value.toUrl().isValid() ? value.toUrl()
                                                 : QUrl(value.toString());
        if (!url.isLocalFile())
            continue;
        BatchItem item;
        item.path = url.toLocalFile();
        QString code = stickers::archive::proposeShortcode(
            QFileInfo(item.path).completeBaseName().normalized(QString::NormalizationForm_C));
        if (code.isEmpty())
            code = QStringLiteral("image");
        item.shortcode = reserveShortcode(code, reserved);
        item.body = QString();
        item.roomId = pack.roomId;
        item.stateKey = pack.stateKey.isNull() ? QStringLiteral("") : pack.stateKey;
        item.ns = pack.ns;
        items.append(item);
    }
    if (items.isEmpty())
        return;
    m_failedUploads.clear();
    beginTransfer(QStringLiteral("upload"), pack.displayName, int(items.size()));
    m_transfer.items = items;
    m_transfer.packId = packId;
    advanceBatch();
}

void StickerPackManager::cancelTransfer()
{
    if (!m_transfer.active)
        return;
    if (m_transfer.kind == QLatin1String("export")) {
        finishTransfer(false, QStringLiteral("cancelled"));
    } else if (m_transfer.kind == QLatin1String("upload")) {
        // The dispatched room-state write can still succeed after cancellation.
        const auto unsent = m_transfer.items.mid(m_transfer.index);
        if (unsent.isEmpty())
            return;
        m_transfer.retry.append(unsent);
        m_transfer.done += int(unsent.size());
        m_transfer.cancelled += int(unsent.size());
        m_transfer.items.resize(m_transfer.index);
        emitStateChanged();
    }
}

void StickerPackManager::retryFailedUploads()
{
    if (!m_client || !available() || m_transfer.active || m_saveOp || m_editOp
        || m_failedUploads.isEmpty())
        return;
    if (m_client->currentUserId() != m_failedUploadsAccount) {
        m_failedUploads.clear();
        m_failedUploadsAccount.clear();
        emitStateChanged();
        return;
    }
    QList<BatchItem> items = m_failedUploads;
    QSet<QString> reserved;
    const int row = m_packs->indexOfPack(m_failedUploadsPackId);
    if (row >= 0) {
        for (const auto &image : m_packs->packs().at(row).images)
            reserved.insert(image.key);
    }
    for (BatchItem &item : items)
        item.shortcode = reserveShortcode(item.shortcode, reserved);
    m_failedUploads.clear();
    beginTransfer(QStringLiteral("upload"), QString(), int(items.size()));
    m_transfer.packId = m_failedUploadsPackId;
    m_transfer.items = items;
    advanceBatch();
}

void StickerPackManager::importPack(const QUrl &zipFile)
{
    if (!m_client || !available() || m_transfer.active || m_saveOp != 0
        || m_editOp != 0)
        return;
    const QString zipPath = zipFile.isLocalFile() ? zipFile.toLocalFile()
                                                  : QString{};
    if (zipPath.isEmpty())
        return;
    m_importDir = std::make_unique<QTemporaryDir>();
    if (!m_importDir->isValid()) {
        m_importDir.reset();
        Q_EMIT transferFinished(QStringLiteral("import"), false,
                                QStringLiteral("write_failed"), 0, 0, 0,
                                QString());
        return;
    }
    beginTransfer(QStringLiteral("import"), QString(), 0);
    const quint64 generation = m_transfer.generation;
    const QString workDir = m_importDir->path();
    emitStateChanged();
    QPointer<StickerPackManager> self(this);
    QThreadPool::globalInstance()->start([self, zipPath, workDir, generation] {
        stickers::archive::ReadResult read =
            stickers::archive::readArchive(zipPath, workDir);
        if (!self)
            return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, read, generation] {
                if (!self || !self->m_transfer.active
                    || self->m_transfer.generation != generation)
                    return;
                if (read.error != stickers::archive::ReadError::None) {
                    const char *category =
                        read.error == stickers::archive::ReadError::NoManifest
                            ? "no_manifest"
                        : read.error == stickers::archive::ReadError::BadManifest
                            ? "bad_manifest"
                        : read.error == stickers::archive::ReadError::NoImages
                            ? "no_images" : "unreadable";
                    self->finishTransfer(false, QString::fromLatin1(category));
                    return;
                }
                QList<BatchItem> items;
                const QSet<QString> taken = self->userPackShortcodes();
                int skipped = read.refused;
                for (const stickers::archive::Image &image : read.pack.images) {
                    if (taken.contains(image.shortcode)) {
                        ++skipped;
                        continue;
                    }
                    BatchItem item;
                    item.shortcode = image.shortcode;
                    item.body = image.body;
                    item.path = image.path;
                    item.mimetype = image.mimetype;
                    item.usage = image.usage;
                    items.append(item);
                }
                self->startBatch(QStringLiteral("import"), read.pack.name,
                                 items, skipped);
            },
            Qt::QueuedConnection);
    });
}

QString StickerPackManager::transferMessage(const QString &kind, bool ok,
                                            const QString &category, int added,
                                            int skipped, int failed,
                                            const QString &name,
                                            int unconfirmed,
                                            int cancelled) const
{
    Q_UNUSED(name);
    const bool isExport = kind == QLatin1String("export");
    const bool isEmoji = kind == QLatin1String("emoji");
    if (!ok && kind == QLatin1String("upload")
        && (category == QLatin1String("forbidden") || cancelled == 0)) {
        if (category == QLatin1String("forbidden"))
            return tr("You do not have permission to change this pack.");
        if (unconfirmed > 0)
            return tr("The images could not be confirmed as added. Retry adds "
                      "any that are missing without uploading again.");
        return tr("None of the images could be added. Retry adds them without "
                  "uploading again.");
    }
    if (!ok && kind != QLatin1String("upload")) {
        if (category == QLatin1String("no_images"))
            return isExport ? tr("This pack has no images to export.")
                            : tr("That pack has no usable images. SVG files "
                                 "are not accepted.");
        if (category == QLatin1String("fetch_failed"))
            return tr("None of the images could be downloaded, so nothing was "
                      "exported.");
        if (category == QLatin1String("too_large"))
            return tr("The sticker pack exceeds the 96 MiB archive limit.");
        if (category == QLatin1String("cancelled"))
            return tr("Export cancelled.");
        if (category == QLatin1String("write_failed"))
            return tr("The file could not be written.");
        if (category == QLatin1String("unreadable"))
            return tr("That file is not a readable sticker pack.");
        if (category == QLatin1String("no_manifest"))
            return tr("That ZIP is not a Lightning sticker pack (it has no "
                      "pack.json).");
        if (category == QLatin1String("bad_manifest"))
            return tr("That pack file is damaged, or was made by a newer "
                      "version of Lightning.");
        if (category == QLatin1String("pack_full"))
            return tr("Your pack is full. Remove some images in another "
                      "client to add more.");
        if (category == QLatin1String("not_found"))
            return tr("That pack is no longer available.");
        return isExport ? tr("The pack could not be exported.")
               : isEmoji ? tr("The emoji could not be added.")
                         : tr("The pack could not be imported.");
    }
    QString text;
    if (kind == QLatin1String("upload")) {
        text = tr("Added %n image(s) to the pack.", nullptr, added);
        unconfirmed = qBound(0, unconfirmed, failed);
        if (unconfirmed > 0)
            text += QLatin1Char(' ')
                    + tr("%n may have been added; the connection failed before "
                         "the server answered.", nullptr, unconfirmed);
        if (failed - unconfirmed > 0)
            text += QLatin1Char(' ') + tr("%n failed.", nullptr, failed - unconfirmed);
        if (cancelled > 0)
            text += QLatin1Char(' ') + tr("%n cancelled.", nullptr, cancelled);
        if (failed > 0 || cancelled > 0)
            text += QLatin1Char(' ') + tr("Retry adds any that are missing "
                                          "without uploading again.");
        if (skipped > 0)
            text += QLatin1Char(' ') + tr("%n skipped.", nullptr, skipped);
        return text;
    }
    if (isExport) {
        text = tr("Exported %n image(s).", nullptr, added);
    } else if (isEmoji) {
        text = added == 0 ? tr("Already in your custom emoji.")
                          : tr("Added %n custom emoji to your pack.", nullptr,
                               added);
    } else {
        text = added == 0 ? tr("Everything in that pack is already in yours.")
                          : tr("Added %n image(s) to your pack.", nullptr,
                               added);
    }
    if (added > 0 && skipped > 0)
        text += QLatin1Char(' ')
                + (isExport ? tr("%n could not be included.", nullptr, skipped)
                            : tr("%n already there or not usable.", nullptr,
                                 skipped));
    if (failed > 0)
        text += QLatin1Char(' ')
                + (isExport ? tr("%n could not be downloaded.", nullptr, failed)
                            : tr("%n failed.", nullptr, failed));
    return text;
}

void StickerPackManager::exportPack(const QString &packId,
                                    const QUrl &zipFile)
{
    if (!m_client || !available() || m_transfer.active)
        return;
    const QString dest = zipFile.isLocalFile() ? zipFile.toLocalFile()
                                               : QString{};
    const int row = m_packs->indexOfPack(packId);
    if (dest.isEmpty() || row < 0)
        return;
    const stickers::Pack pack = m_packs->packs().at(row);
    if (pack.images.isEmpty()) {
        Q_EMIT transferFinished(QStringLiteral("export"), false,
                                QStringLiteral("no_images"), 0, 0, 0,
                                pack.displayName);
        return;
    }
    beginTransfer(QStringLiteral("export"), pack.displayName,
                  int(pack.images.size()));
    m_transfer.frozen = pack;
    const auto generation = m_transfer.generation;
    m_exportClient = m_client;
    auto *workerThread = new QThread;
    m_exportWorker = new StickerExportWorker(dest, thread());
    m_exportWorker->moveToThread(workerThread);
    connect(workerThread, &QThread::finished, m_exportWorker, &QObject::deleteLater);
    connect(workerThread, &QThread::finished, workerThread, &QObject::deleteLater);
    connect(m_exportWorker, &StickerExportWorker::processed, this,
            [this, generation](bool skipped) {
                if (m_transfer.generation != generation)
                    return;
                --m_transfer.writing;
                if (skipped)
                    ++m_transfer.skipped;
                else
                    ++m_transfer.written;
                m_transferWatchdog->start();
                pumpExport();
            });
    connect(m_exportWorker, &StickerExportWorker::failed, this,
            [this, generation](const QString &category) {
                if (m_transfer.generation == generation)
                    finishTransfer(false, category);
            });
    connect(m_exportWorker, &StickerExportWorker::prepared, this,
            [this, generation](const QSharedPointer<QSaveFile> &file) {
                if (m_transfer.generation != generation)
                    return;
                if (!file->commit()) {
                    finishTransfer(false, QStringLiteral("write_failed"));
                    return;
                }
                m_transfer.added = m_transfer.written;
                finishTransfer(true, {});
            });
    workerThread->start();
    pumpExport();
}

void StickerPackManager::pumpExport()
{
    if (!m_transfer.active || m_transfer.kind != QLatin1String("export"))
        return;
    const QList<stickers::PackImage> &images = m_transfer.frozen.images;
    constexpr int kInFlight = 3;
    while (m_transfer.pending.size() + m_transfer.writing < kInFlight
           && m_transfer.nextFetch < images.size()) {
        const int index = m_transfer.nextFetch++;
        const quint64 opId = m_exportClient->fetchMxcThumbnail(images.at(index).url, 0, 0);
        if (opId == 0) {
            ++m_transfer.failed;
            ++m_transfer.done;
        } else {
            m_transfer.pending.insert(opId, index);
        }
    }
    if (m_transfer.pending.isEmpty() && !m_transfer.writing
        && m_transfer.nextFetch >= images.size()) {
        if (!m_transfer.written) {
            finishTransfer(false, QStringLiteral("fetch_failed"));
            return;
        }
        if (!m_transfer.finalizing) {
            m_transfer.finalizing = true;
            QMetaObject::invokeMethod(m_exportWorker,
                [worker = m_exportWorker, name = m_transfer.frozen.displayName,
                 attribution = m_transfer.frozen.attribution] {
                    worker->finish(name, attribution);
                });
        }
        return;
    }
    emitStateChanged();
}

void StickerPackManager::onMediaFetched(quint64 opId, const QByteArray &bytes)
{
    if (!m_transfer.active || !m_transfer.pending.contains(opId))
        return;
    const int index = m_transfer.pending.take(opId);
    if (bytes.size() > stickers::archive::kMaxImageBytes
        || stickers::archive::extensionForBytes(bytes).isEmpty()) {
        ++m_transfer.skipped;
    } else {
        const auto &image = m_transfer.frozen.images.at(index);
        stickers::archive::Image entry;
        entry.shortcode = image.key;
        entry.body = image.body;
        entry.data = bytes;
        entry.usage = image.isSticker && image.isEmoticon ? QStringLiteral("both")
            : image.isEmoticon ? QStringLiteral("emoticon") : QStringLiteral("sticker");
        ++m_transfer.writing;
        QMetaObject::invokeMethod(m_exportWorker,
            [worker = m_exportWorker, index, entry = std::move(entry)]() mutable {
                worker->append(index, std::move(entry));
            });
    }
    ++m_transfer.done;
    m_transferWatchdog->start();
    pumpExport();
}

void StickerPackManager::onMediaFetchFailed(quint64 opId)
{
    if (!m_transfer.active || !m_transfer.pending.contains(opId))
        return;
    m_transfer.pending.remove(opId);
    ++m_transfer.failed;
    ++m_transfer.done;
    m_transferWatchdog->start();
    pumpExport();
}

QVariantList StickerPackManager::emoticonsInHtml(const QString &html) const
{
    QVariantList out;
    if (html.isEmpty() || !html.contains(QLatin1String("data-mx-emoticon")))
        return out;
    static const QRegularExpression tagRe(
        QStringLiteral("<img\\b[^>]*>"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression markerRe(
        QStringLiteral("(?:^|\\s)data-mx-emoticon(?:\\s|=|/|>|$)"),
        QRegularExpression::CaseInsensitiveOption);
    auto attr = [](const QString &tag, const QString &name) {
        const QRegularExpression re(
            QStringLiteral("\\b%1\\s*=\\s*(?:\"([^\"]*)\"|'([^']*)')").arg(name),
            QRegularExpression::CaseInsensitiveOption);
        const QRegularExpressionMatch m = re.match(tag);
        if (!m.hasMatch())
            return QString();
        return m.captured(1).isEmpty() ? m.captured(2) : m.captured(1);
    };
    QSet<QString> seen;
    auto it = tagRe.globalMatch(html);
    while (it.hasNext() && out.size() < 16) {
        const QString tag = it.next().captured(0);
        if (!markerRe.match(tag).hasMatch())
            continue;
        const QString src = attr(tag, QStringLiteral("src"));
        if (!src.startsWith(QLatin1String("mxc://")) || src.size() > 512
            || src.contains(QLatin1Char(' ')) || src.contains(QLatin1Char('<'))
            || seen.contains(src))
            continue;
        seen.insert(src);
        QString label = attr(tag, QStringLiteral("alt"));
        if (label.isEmpty())
            label = attr(tag, QStringLiteral("title"));
        label.remove(QLatin1Char(':'));
        QString code = stickers::archive::sanitizeShortcode(label);
        if (code.isEmpty())
            code = QStringLiteral("emoji");
        QVariantMap row;
        row.insert(QStringLiteral("url"), src);
        row.insert(QStringLiteral("shortcode"), code);
        row.insert(QStringLiteral("body"), label.left(160));
        row.insert(QStringLiteral("saved"), isSaved(src));
        out.append(row);
    }
    return out;
}

void StickerPackManager::saveEmoticons(const QVariantList &emoticons)
{
    if (!m_client || !available() || m_transfer.active || m_saveOp != 0
        || m_editOp != 0)
        return;
    QList<BatchItem> items;
    int skipped = 0;
    for (const QVariant &value : emoticons) {
        const QVariantMap row = value.toMap();
        const QString url = row.value(QStringLiteral("url")).toString();
        if (!url.startsWith(QLatin1String("mxc://")))
            continue;
        if (isSaved(url)) {
            ++skipped;
            continue;
        }
        BatchItem item;
        item.url = url;
        item.shortcode = row.value(QStringLiteral("shortcode")).toString();
        item.body = row.value(QStringLiteral("body")).toString();
        item.usage = QStringLiteral("emoticon");
        items.append(item);
    }
    if (items.isEmpty() && skipped == 0)
        return;
    startBatch(QStringLiteral("emoji"), QString(), items, skipped);
}

void StickerPackManager::republishPrivateImage(const QString &mediaKey)
{
    if (!m_client || !available() || mediaKey.isEmpty() || !m_privateMediaFetch
        || !m_republishKey.isEmpty() || m_saveOp != 0)
        return;
    m_republishKey = mediaKey;
    m_republishAccount = m_client->currentUserId();
    emitStateChanged();
    m_privateMediaFetch(mediaKey);
}

void StickerPackManager::cancelRepublish()
{
    if (m_republishKey.isEmpty())
        return;
    m_republishKey.clear();
    m_republishAccount.clear();
    emitStateChanged();
}

void StickerPackManager::dropRepublishScratch()
{
    m_republishDir.reset();
    m_republishOp = 0;
}

void StickerPackManager::onPrivateMediaBytes(const QString &mediaKey, bool ok,
                                             const QByteArray &bytes)
{
    if (m_republishKey.isEmpty() || mediaKey != m_republishKey)
        return;
    const QString account = m_republishAccount;
    m_republishKey.clear();
    m_republishAccount.clear();
    if (!m_client || m_client->currentUserId() != account) {
        emitStateChanged();
        return;
    }
    // Plain raster only (never SVG or anything active), as every pack image.
    if (!ok || bytes.isEmpty() || bytes.size() > stickers::archive::kMaxImageBytes
        || stickers::archive::extensionForBytes(bytes).isEmpty()) {
        emitStateChanged();
        Q_EMIT saveFinished(false, ok ? QStringLiteral("unsupported_image")
                                      : QStringLiteral("fetch_failed"),
                            QString(), QStringLiteral("account"));
        return;
    }
    // The decrypted copy lives only until its upload answers, under the
    // session scratch root main.cpp installs (portable::mediaScratchRoot():
    // inside the portable tree when portable; a crash leftover is swept at
    // startup by its "lightning-" prefix), in a 0700 directory as a 0600 file
    // created before any byte is written.
    dropRepublishScratch();
    namespace svg = lightning::svgraster;
    const QString scratchRoot = svg::hooks().scratchRoot ? svg::hooks().scratchRoot()
                                                         : QDir::tempPath();
    m_republishDir = std::make_unique<QTemporaryDir>(
        scratchRoot + QStringLiteral("/lightning-republish-XXXXXX"));
    const QString path = m_republishDir->isValid()
        ? QDir(m_republishDir->path()).filePath(
              QStringLiteral("image.%1").arg(stickers::archive::extensionForBytes(bytes)))
        : QString();
    QFile out(path);
    if (path.isEmpty()
        || !out.open(QIODevice::WriteOnly | QIODevice::NewOnly)
        || !out.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
        || out.write(bytes) != bytes.size()) {
        out.close();
        dropRepublishScratch();
        emitStateChanged();
        Q_EMIT saveFinished(false, QStringLiteral("write_failed"), QString(),
                            QStringLiteral("account"));
        return;
    }
    out.close();
    // Name and description are NEVER taken from the private message: its
    // caption or file name would become plaintext account data. A neutral
    // name (the backend adds a suffix if taken); the user can rename it.
    startUpload(QUrl::fromLocalFile(path), QStringLiteral("sticker"),
                QStringLiteral("sticker"));
    m_republishOp = m_saveOp;
    if (m_republishOp == 0)
        dropRepublishScratch();
}

QString StickerPackManager::shareLink(const QString &packId) const
{
    const int row = m_packs->indexOfPack(packId);
    if (row < 0)
        return {};
    const stickers::Pack &pack = m_packs->packs().at(row);
    if (pack.source != QLatin1String("room") || pack.roomId.isEmpty())
        return {};
    QString fallbackServer = pack.roomId.section(QLatin1Char(':'), 1);
    if (fallbackServer.isEmpty() && m_client)
        fallbackServer = m_client->currentUserId().section(QLatin1Char(':'), 1);
    const QString link = QStringLiteral("https://matrix.to/#/")
        + QString::fromUtf8(QUrl::toPercentEncoding(pack.roomId));
    const RoomInfo info = m_client ? m_client->roomInfo(pack.roomId) : RoomInfo{};
    return matrix::permalink::withVia(
        link, matrix::permalink::serversFor(info, pack.roomId, fallbackServer));
}

bool StickerPackManager::copyShareText(const QString &packId) const
{
    const QString text = shareText(packId);
    auto *clipboard = QGuiApplication::clipboard();
    if (text.isEmpty() || !clipboard)
        return false;
    clipboard->setText(text);
    lightning::clipboard::noteWrite();
    return true;
}

QString StickerPackManager::shareText(const QString &packId) const
{
    const QString link = shareLink(packId);
    if (link.isEmpty())
        return {};
    const stickers::Pack &pack = m_packs->packs().at(m_packs->indexOfPack(packId));
    const QString name = pack.displayName.isEmpty() ? tr("A pack") : pack.displayName;
    QString text = tr("%1: an emoji and sticker pack. Open the room, then turn "
                      "the pack on in Settings > Emoji and sticker packs.")
                       .arg(name)
        + QLatin1Char('\n') + link;
    if (!pack.stateKey.isEmpty())
        text += QLatin1Char('\n') + tr("Pack key: %1").arg(pack.stateKey);
    return text;
}

QVariantMap StickerPackManager::packImageMap(const QString &packId) const
{
    QVariantMap out;
    const int row = m_packs->indexOfPack(packId);
    if (row < 0)
        return out;
    for (const stickers::PackImage &image : m_packs->packs().at(row).images)
        out.insert(image.key, image.url + QChar(0x1f) + image.body);
    return out;
}

QVariantMap StickerPackManager::comparePack(const QString &packId,
                                            const QVariantMap &base) const
{
    const QVariantMap now = packImageMap(packId);
    const QSet<QString> own = m_ownAddedKeys.value(packId);
    QStringList added, removed, changed;
    for (auto it = now.cbegin(); it != now.cend(); ++it) {
        if (!base.contains(it.key())) {
            if (!own.contains(it.key()))
                added << it.key();
        } else if (base.value(it.key()) != it.value())
            changed << it.key();
    }
    for (auto it = base.cbegin(); it != base.cend(); ++it)
        if (!now.contains(it.key()))
            removed << it.key();
    return QVariantMap{ { QStringLiteral("added"), added },
                        { QStringLiteral("removed"), removed },
                        { QStringLiteral("changed"), changed },
                        { QStringLiteral("any"),
                          !added.isEmpty() || !removed.isEmpty() || !changed.isEmpty() } };
}

void StickerPackManager::setLocalStatePath(const QString &path)
{
    m_localStatePath = path;
    m_localMemory.clear();
}

QString StickerPackManager::localGroupFor(const QString &userId)
{
    if (userId.isEmpty())
        return {};
    return QString::fromLatin1(
        QCryptographicHash::hash(userId.toUtf8(), QCryptographicHash::Sha256)
            .toHex().left(16));
}

QString StickerPackManager::localGroup() const
{
    return localGroupFor(m_client ? m_client->currentUserId() : QString());
}

void StickerPackManager::forgetAccount(const QString &userId)
{
    const QString group = localGroupFor(userId);
    if (group.isEmpty())
        return;
    for (auto it = m_localMemory.begin(); it != m_localMemory.end();) {
        if (it.key().startsWith(group + QLatin1Char('/')))
            it = m_localMemory.erase(it);
        else
            ++it;
    }
    if (!m_localStatePath.isEmpty()) {
        QSettings settings(m_localStatePath, QSettings::IniFormat);
        settings.remove(group);
    }
    emitStateChanged();
}

QVariantList StickerPackManager::readLocalList(const QString &name) const
{
    const QString group = localGroup();
    if (group.isEmpty())
        return {};
    const QString key = group + QLatin1Char('/') + name;
    // Delegates ask per row (isFavourite), so the parsed INI is cached here;
    // writeLocalList is the only writer and keeps the cache current.
    if (const auto it = m_localMemory.constFind(key); it != m_localMemory.constEnd())
        return it.value();
    if (m_localStatePath.isEmpty())
        return {};
    QSettings settings(m_localStatePath, QSettings::IniFormat);
    QVariantList list = settings.value(key).toList();
    m_localMemory.insert(key, list);
    return list;
}

void StickerPackManager::writeLocalList(const QString &name, const QVariantList &list)
{
    const QString group = localGroup();
    if (group.isEmpty())
        return;
    m_localMemory.insert(group + QLatin1Char('/') + name, list);
    if (m_localStatePath.isEmpty())
        return;
    QSettings settings(m_localStatePath, QSettings::IniFormat);
    settings.setValue(group + QLatin1Char('/') + name, list);
}

void StickerPackManager::setPackHidden(const QString &packId, bool hidden)
{
    if (packId.isEmpty())
        return;
    QVariantList ids = readLocalList(QStringLiteral("hidden"));
    ids.removeAll(packId);
    if (hidden)
        ids.append(packId);
    writeLocalList(QStringLiteral("hidden"), ids);
    QList<stickers::Pack> rows = m_packs->packs();
    for (stickers::Pack &pack : rows)
        pack.hidden = ids.contains(pack.id);
    m_packs->reset(rows);
    rebuildImages();
    emitStateChanged();
}

bool StickerPackManager::isPackHidden(const QString &packId) const
{
    return readLocalList(QStringLiteral("hidden")).contains(packId);
}

namespace {
QVariantMap customEntry(const QVariantMap &row)
{
    QVariantMap e;
    for (const char *k : { "url", "key", "shortcode", "body", "packName",
                           "mimetype", "width", "height", "size", "isSticker",
                           "isEmoticon" }) {
        const QString key = QString::fromLatin1(k);
        if (row.contains(key))
            e.insert(key, row.value(key));
    }
    return e;
}
}

void StickerPackManager::recordCustomUse(const QVariantMap &row)
{
    const QString url = row.value(QStringLiteral("url")).toString();
    if (!url.startsWith(QLatin1String("mxc://")))
        return;
    QVariantList list = readLocalList(QStringLiteral("recents"));
    for (qsizetype i = 0; i < list.size(); ++i) {
        if (list.at(i).toMap().value(QStringLiteral("url")).toString() == url) {
            list.removeAt(i);
            break;
        }
    }
    list.prepend(customEntry(row));
    while (list.size() > 24)
        list.removeLast();
    writeLocalList(QStringLiteral("recents"), list);
    emitStateChanged();
}

QVariantList StickerPackManager::markStale(QVariantList rows) const
{
    QSet<QString> live;
    for (const stickers::Pack &pack : m_packs->packs())
        for (const stickers::PackImage &image : pack.images)
            live.insert(image.url);
    for (QVariant &v : rows) {
        QVariantMap m = v.toMap();
        m.insert(QStringLiteral("stale"),
                 !live.contains(m.value(QStringLiteral("url")).toString()));
        v = m;
    }
    return rows;
}

QVariantList StickerPackManager::customRecents() const
{
    return markStale(readLocalList(QStringLiteral("recents")));
}

void StickerPackManager::toggleFavourite(const QVariantMap &row)
{
    const QString url = row.value(QStringLiteral("url")).toString();
    if (!url.startsWith(QLatin1String("mxc://")))
        return;
    QVariantList list = readLocalList(QStringLiteral("favourites"));
    bool removed = false;
    for (qsizetype i = 0; i < list.size(); ++i) {
        if (list.at(i).toMap().value(QStringLiteral("url")).toString() == url) {
            list.removeAt(i);
            removed = true;
            break;
        }
    }
    if (!removed && list.size() < 64)
        list.append(customEntry(row));
    writeLocalList(QStringLiteral("favourites"), list);
    emitStateChanged();
}

bool StickerPackManager::isFavourite(const QString &url) const
{
    for (const QVariant &v : readLocalList(QStringLiteral("favourites")))
        if (v.toMap().value(QStringLiteral("url")).toString() == url)
            return true;
    return false;
}

QVariantList StickerPackManager::favourites() const
{
    return markStale(readLocalList(QStringLiteral("favourites")));
}

void StickerPackManager::forgetCustomEntry(const QString &url)
{
    for (const QString name : { QStringLiteral("recents"), QStringLiteral("favourites") }) {
        QVariantList list = readLocalList(name);
        for (qsizetype i = list.size() - 1; i >= 0; --i)
            if (list.at(i).toMap().value(QStringLiteral("url")).toString() == url)
                list.removeAt(i);
        writeLocalList(name, list);
    }
    emitStateChanged();
}

void StickerPackManager::emitStateChanged()
{
    ++m_revision;
    Q_EMIT stateChanged();
}

#include "StickerPackManager.moc"
