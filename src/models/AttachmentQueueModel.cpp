#include "models/AttachmentQueueModel.h"

#include "app/GuiStallTracer.h"
#include "app/WorkPermits.h"
#include "app/LogExport.h"
#include "media/StagedImageStore.h"
#include "media/AnimatedImageSniff.h"
#include "media/AttachmentArtifact.h"
#include "media/ImageMetadata.h"
#include "media/ImageMetadataSize.h"

#include "matrix/MatrixClient.h"
#include "matrix/PresentableName.h"
#include "media/SvgRasterJob.h"
#include "media/VideoPosterExtractor.h"
#include "storage/ScratchFile.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QImageWriter>
#include <QBuffer>
#include <QPainter>
#include <QPainterPath>
#include <QTransform>
#include <QMimeData>
#include <QMimeDatabase>
#include <QLoggingCategory>
#include <QPointer>
#include <QRegularExpression>
#include <QSize>
#include <QSet>
#include <QSysInfo>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QTimer>

void PasteEncodeRunnable::run()
{
    QImage scaled = image;
    if (scaled.width() > AttachmentQueueModel::kPasteMaxEdge
        || scaled.height() > AttachmentQueueModel::kPasteMaxEdge)
        scaled = scaled.scaled(AttachmentQueueModel::kPasteMaxEdge,
                               AttachmentQueueModel::kPasteMaxEdge,
                               Qt::KeepAspectRatio,
                               Qt::SmoothTransformation);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    promise.addResult(scaled.save(&buffer, "PNG") ? bytes : QByteArray());
    promise.finish();
}

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#endif
#ifdef Q_OS_WIN
#include <cstdint>
#include <io.h>
#include <string>
#include <windows.h>
#endif

#if defined(HAVE_QT_DBUS) && defined(Q_OS_LINUX)
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#endif

#include <algorithm>
#include <memory>
#include <cmath>
#include <utility>

AttachmentQueueModel::AttachmentQueueModel(QObject *parent)
    : QAbstractListModel(parent)
    , m_artifacts(std::make_shared<AttachmentArtifactStore>())
{
    connect(m_artifacts.get(), &AttachmentArtifactStore::ready, this,
            &AttachmentQueueModel::onArtifactReady);
    connect(m_artifacts.get(), &AttachmentArtifactStore::failed, this,
            &AttachmentQueueModel::onArtifactFailed);
}

namespace {
// Preparing a whole attachment on the GUI thread is only acceptable for
// inputs the existing image path also handles inline.
constexpr qint64 kInlineArtifactBytes = 16 * 1024 * 1024;
}

AttachmentQueueModel::~AttachmentQueueModel()
{
    cancelFolderReview();
    for (const Entry &entry : std::as_const(m_entries))
        cancelPosterJob(entry);
    const auto &release = lightning::svgraster::hooks().releaseScratchDir;
    if (m_convertedDir && release)
        release(m_convertedDir->path());
}

void AttachmentQueueModel::setClient(MatrixClient *client)
{
    cancelFolderReview();
    m_client = client;
}

void AttachmentQueueModel::setWorkPermits(
    std::shared_ptr<lightning::WorkPermits> permits)
{
    m_workPermits = std::move(permits);
    if (m_artifacts)
        m_artifacts->setWorkPermits(m_workPermits);
    if (m_posterExtractor)
        m_posterExtractor->setWorkPermits(m_workPermits);
}

void AttachmentQueueModel::prioritizeSendPreparation(const Entry &entry)
{
    if (entry.artifactPending)
        m_artifacts->prioritize(entry.artifactId);
    if (!entry.posterPending)
        return;
    if (const auto request = m_stripPermitRequests.value(entry.posterTag))
        request.promote();
    else if (m_posterExtractor)
        m_posterExtractor->prioritize(entry.posterTag);
}

// 0 means the limit is unknown (not advertised, not answered yet, or failed),
// not unlimited. No client-side default is invented: it would refuse files
// the server accepts and be indistinguishable from a real limit. With no known
// limit there is no preflight and the server decides.
qint64 AttachmentQueueModel::uploadLimit() const
{
    const qint64 server = m_client ? m_client->maxUploadSize() : 0;
    return server > 0 ? server : 0;
}

bool AttachmentQueueModel::exceedsUploadLimit(qint64 bytes) const
{
    const qint64 limit = uploadLimit();
    return limit > 0 && bytes > limit;
}

QString AttachmentQueueModel::uploadLimitMessage() const
{
    return tr("The file is larger than the server's upload limit (%1).")
        .arg(humanSize(uploadLimit()));
}

QString AttachmentQueueModel::humanSize(qint64 bytes)
{
    if (bytes < 1024)
        return QStringLiteral("%1 B").arg(bytes);
    const double kb = bytes / 1024.0;
    if (kb < 1024)
        return QStringLiteral("%1 KB").arg(kb, 0, 'f', 1);
    const double mb = kb / 1024.0;
    if (mb < 1024)
        return QStringLiteral("%1 MB").arg(mb, 0, 'f', 1);
    return QStringLiteral("%1 GB").arg(mb / 1024.0, 0, 'f', 2);
}

Q_LOGGING_CATEGORY(lcAttach, "lightning.attach")

namespace {

QString pathShape(const QString &path)
{
    bool nonAscii = false;
    bool space = false;
    for (const QChar c : path) {
        if (c.unicode() > 127)
            nonAscii = true;
        else if (c == QLatin1Char(' '))
            space = true;
    }
    return QStringLiteral("len=%1 space=%2 nonAscii=%3 unc=%4")
        .arg(path.size())
        .arg(space ? QStringLiteral("yes") : QStringLiteral("no"),
             nonAscii ? QStringLiteral("yes") : QStringLiteral("no"),
             path.startsWith(QLatin1String("//"))
                     || path.startsWith(QLatin1String("\\\\"))
                 ? QStringLiteral("yes")
                 : QStringLiteral("no"));
}

struct FileIdentity {
    quint64 device = 0;
    quint64 inode = 0;
};

FileIdentity fileIdentity(const QString &path)
{
#ifdef Q_OS_UNIX
    struct stat st;
    if (::stat(QFile::encodeName(path).constData(), &st) == 0)
        return {quint64(st.st_dev), quint64(st.st_ino)};
#elif defined(Q_OS_WIN)
    const std::wstring wide = path.toStdWString();
    HANDLE handle = ::CreateFileW(
        wide.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return {};
    BY_HANDLE_FILE_INFORMATION info{};
    FileIdentity out;
    if (::GetFileInformationByHandle(handle, &info))
        out = {quint64(info.dwVolumeSerialNumber),
               (quint64(info.nFileIndexHigh) << 32) | info.nFileIndexLow};
    ::CloseHandle(handle);
    return out;
#else
    Q_UNUSED(path)
#endif
    return {};
}

// The admitted file's stat, and its identity where the platform has one.
bool sourceFileChanged(const AttachmentQueueModel::Entry &entry,
                       const QString &path)
{
    const QFileInfo info(path);
    if (!info.isFile())
        return true;
    if (info.size() != entry.sourceSizeBytes
        || info.lastModified() != entry.sourceModified)
        return true;
    if (entry.sourceInode != 0) {
        const FileIdentity now = fileIdentity(path);
        if (now.device != entry.sourceDevice || now.inode != entry.sourceInode)
            return true;
    }
    return false;
}

const char kPortalFileTransfer[] = "application/vnd.portal.filetransfer";
const char kPortalFilesLegacy[] = "application/vnd.portal.files";

AttachmentQueueModel::PortalRetrieveHook &portalRetrieveHook()
{
    static AttachmentQueueModel::PortalRetrieveHook hook;
    return hook;
}

QString &sandboxKindOverride()
{
    static QString kind;
    return kind;
}

// org.freedesktop.portal.FileTransfer.RetrieveFiles: exports the files behind
// a drop's key into the document portal and returns their paths there
// (/run/user/<uid>/doc/...), which a sandbox can open. Bounded; any failure
// is reported as one, never as an empty success.
void retrieveFromPortal(
    const QString &key,
    const std::function<void(bool, const QStringList &)> &done,
    QObject *context)
{
    if (const auto &hook = portalRetrieveHook()) {
        hook(key, done);
        return;
    }
#if defined(HAVE_QT_DBUS) && defined(Q_OS_LINUX)
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        qCWarning(lcAttach) << "drop portal unavailable reason=no_session_bus";
        done(false, {});
        return;
    }
    QDBusMessage call = QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.portal.Documents"),
        QStringLiteral("/org/freedesktop/portal/documents"),
        QStringLiteral("org.freedesktop.portal.FileTransfer"),
        QStringLiteral("RetrieveFiles"));
    call << key << QVariantMap{};
    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(call, 5000),
                                                context);
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, context,
                     [done](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        const QDBusPendingReply<QStringList> reply = *w;
        if (reply.isError()) {
            qCWarning(lcAttach) << "drop portal refused error="
                                << qPrintable(reply.error().name());
            done(false, {});
            return;
        }
        done(true, reply.value());
    });
#else
    Q_UNUSED(key)
    Q_UNUSED(context)
    done(false, {});
#endif
}

}

QString AttachmentQueueModel::detectMime(const QString &path)
{
    const QFileInfo info(path);
    const QMimeDatabase db;
    const QMimeType content =
        db.mimeTypeForFile(info, QMimeDatabase::MatchContent);
    const QMimeType byName =
        db.mimeTypeForFile(info, QMimeDatabase::MatchExtension);
    if (!content.isValid() || content.isDefault()) {
        const QString name = byName.isValid() && !byName.isDefault()
            ? byName.name()
            : db.mimeTypeForFile(info).name();
        return name.isEmpty() ? QStringLiteral("application/octet-stream")
                              : name;
    }
    static const QStringList kGenericMediaContainers = {
        QStringLiteral("application/x-matroska"),
        QStringLiteral("application/vnd.ms-asf"),
        QStringLiteral("video/x-ms-asf"),
        QStringLiteral("application/ogg"),
        QStringLiteral("application/x-riff"),
        QStringLiteral("application/x-iff"),
    };
    const QString proven = content.name();
    if (proven == QLatin1String("video/quicktime") && byName.isValid()
        && byName.name() == QLatin1String("video/mp4"))
        return byName.name();
    if (kGenericMediaContainers.contains(proven) && byName.isValid()
        && (byName.name().startsWith(QLatin1String("video/"))
            || byName.name().startsWith(QLatin1String("audio/")))
        && byName.inherits(proven))
        return byName.name();
    return proven;
}

QString AttachmentQueueModel::portalKeyFrom(const QByteArray &raw)
{
    QByteArray key = raw;
    while (!key.isEmpty() && key.back() == '\0')
        key.chop(1);
    return QString::fromUtf8(key).trimmed();
}

QString AttachmentQueueModel::portalKeyFromMimeData(const QMimeData *mime)
{
    if (!mime)
        return {};
    for (const char *format : {kPortalFileTransfer, kPortalFilesLegacy}) {
        const QString name = QString::fromLatin1(format);
        if (mime->hasFormat(name)) {
            const QString key = portalKeyFrom(mime->data(name));
            if (!key.isEmpty())
                return key;
        }
    }
    return {};
}

bool AttachmentQueueModel::isDocumentPortalUrl(const QUrl &url)
{
#if defined(Q_OS_LINUX)
    if (!url.isLocalFile())
        return false;
    static const QRegularExpression mount(
        QStringLiteral("^/run/user/[0-9]+/doc/[^/]+(?:/|$)"));
    return mount.match(QDir::cleanPath(url.toLocalFile())).hasMatch();
#else
    Q_UNUSED(url)
    return false;
#endif
}

QUrl AttachmentQueueModel::normalizeDroppedUrl(const QUrl &url)
{
    if (!url.isLocalFile())
        return url;
    QUrl out = url;
    const QString host = url.host();
    if (!host.isEmpty()) {
        const bool localhost =
            host.compare(QLatin1String("localhost"), Qt::CaseInsensitive) == 0;
#ifdef Q_OS_WIN
        const bool ownHost = false;
#else
        const bool ownHost = host.compare(QSysInfo::machineHostName(),
                                          Qt::CaseInsensitive) == 0;
#endif
        if (localhost || ownHost)
            out.setHost(QString());
    }
    if ((out.hasFragment() || out.hasQuery())
        && !QFileInfo::exists(out.toLocalFile())) {
        QString literal = out.path(QUrl::FullyDecoded);
        if (out.hasQuery())
            literal += QLatin1Char('?') + out.query(QUrl::FullyDecoded);
        if (out.hasFragment())
            literal += QLatin1Char('#') + out.fragment(QUrl::FullyDecoded);
        const QUrl rebuilt = QUrl::fromLocalFile(
            out.host().isEmpty()
                ? literal
                : QStringLiteral("//") + out.host() + literal);
        if (QFileInfo::exists(rebuilt.toLocalFile()))
            out = rebuilt;
    }
    return out;
}

void AttachmentQueueModel::setPortalRetrieveHook(PortalRetrieveHook hook)
{
    portalRetrieveHook() = std::move(hook);
}

QString AttachmentQueueModel::sandboxKind()
{
    if (!sandboxKindOverride().isEmpty())
        return sandboxKindOverride();
    if (QFileInfo::exists(QStringLiteral("/.flatpak-info")))
        return QStringLiteral("flatpak");
    if (!qEnvironmentVariableIsEmpty("SNAP"))
        return QStringLiteral("snap");
    return QStringLiteral("none");
}

void AttachmentQueueModel::setSandboxKindForTesting(const QString &kind)
{
    sandboxKindOverride() = kind;
}

void AttachmentQueueModel::resolveDroppedUrls(
    const QList<QUrl> &urls, const QString &portalKey, QObject *context,
    std::function<void(const QList<QUrl> &)> done)
{
    const QString key = portalKeyFrom(portalKey.toUtf8());
    QList<QUrl> normalized;
    normalized.reserve(urls.size());
    for (const QUrl &url : urls) {
        const QUrl local = normalizeDroppedUrl(url);
        if (local != url) {
            const bool hostFolded = url.host() != local.host();
            const bool literalRestored = (url.hasFragment() || url.hasQuery())
                && !local.hasFragment() && !local.hasQuery();
            qCInfo(lcAttach) << "drop url normalized"
                             << "hostFolded=" << hostFolded
                             << "literalHashOrQuery=" << literalRestored;
        }
        normalized.append(local);
    }
    if (key.isEmpty()) {
        const bool documentPortalPath = std::any_of(
            normalized.cbegin(), normalized.cend(),
            [](const QUrl &url) { return isDocumentPortalUrl(url); });
        qCInfo(lcAttach) << "drop resolved via="
                         << (documentPortalPath ? "document_path" : "file_url")
                         << "count=" << normalized.size();
        done(normalized);
        return;
    }
    QPointer<QObject> guard(context);
    retrieveFromPortal(
        key,
        [guard, normalized, done](bool ok, const QStringList &paths) {
            if (!guard)
                return;
            if (!ok || paths.isEmpty()) {
                qCWarning(lcAttach) << "drop resolved via=portal_failed"
                                    << "count=" << normalized.size()
                                    << "sandbox=" << qPrintable(sandboxKind());
                done(normalized);
                return;
            }
            QList<QUrl> resolved;
            resolved.reserve(paths.size());
            for (const QString &path : paths)
                resolved.append(QUrl::fromLocalFile(path));
            qCInfo(lcAttach) << "drop resolved via=portal"
                             << "count=" << resolved.size();
            done(resolved);
        },
        context);
}

QString AttachmentQueueModel::addFile(const QUrl &fileUrl, bool deferCapture)
{
    if (!fileUrl.isLocalFile()) {
        qCWarning(lcAttach) << "attachment refused reason=not_a_local_file";
        return tr("Only local files can be attached.");
    }
    const QString path = fileUrl.toLocalFile();
    const QFileInfo info(path);
    if (info.isDir()) {
        qCWarning(lcAttach) << "attachment refused reason=is_directory"
                            << qPrintable(pathShape(path));
        return tr("Folders cannot be attached.");
    }
    if (!info.isFile() || !info.isReadable()) {
        const QString sandbox = sandboxKind();
        qCWarning(lcAttach) << "attachment refused reason=unreadable"
                            << "exists=" << info.exists()
                            << "isFile=" << info.isFile()
                            << "readable=" << info.isReadable()
                            << "sandbox=" << qPrintable(sandbox)
                            << qPrintable(pathShape(path));
        if (!info.exists() && sandbox != QLatin1String("none"))
            return tr("Lightning's sandbox can't see that file. Attach it "
                      "with the + button instead.");
        return tr("That file cannot be read.");
    }
    if (info.size() <= 0) {
        qCWarning(lcAttach) << "attachment refused reason=empty"
                            << qPrintable(pathShape(path));
        return tr("Empty files cannot be sent.");
    }
    if (exceedsUploadLimit(info.size())) {
        qCWarning(lcAttach) << "attachment refused reason=over_upload_limit"
                            << "bytes=" << info.size()
                            << "limit=" << uploadLimit();
        return uploadLimitMessage();
    }
    for (const Entry &existing : m_entries) {
        if ((!existing.localPath.isEmpty() && existing.localPath == path)
            || (!existing.sourcePath.isEmpty() && existing.sourcePath == path)
            || (!existing.preVariantPath.isEmpty()
                && existing.preVariantPath == path))
            return tr("That file is already attached.");
    }

    Entry entry;
    entry.attachmentId = m_nextAttachmentId++;
    entry.localPath = path;
    entry.fileName =
        matrix::presentable_name::withoutFormatCharacters(info.fileName());
    entry.sizeBytes = info.size();
    entry.sourceSizeBytes = info.size();
    entry.sourceModified = info.lastModified();
    const FileIdentity identity = fileIdentity(path);
    entry.sourceDevice = identity.device;
    entry.sourceInode = identity.inode;

    const int row = static_cast<int>(m_entries.size());
    beginInsertRows({}, row, row);
    m_entries.append(entry);
    endInsertRows();
    Q_EMIT countChanged();
    startArtifactCapture(row, deferCapture);
    return {};
}

QString AttachmentQueueModel::preparedSourcePath(const Entry &entry) const
{
    if (entry.localPath.isEmpty())
        return {};
    return entry.artifactPath.isEmpty() ? entry.localPath : entry.artifactPath;
}

AttachmentQueueModel::Entry *AttachmentQueueModel::entryForArtifactId(
    const QString &id, int *row)
{
    for (int i = 0; i < m_entries.size(); ++i) {
        if (m_entries.at(i).artifactId == id) {
            *row = i;
            return &m_entries[i];
        }
    }
    for (int i = 0; i < m_entries.size(); ++i) {
        if (!m_entries.at(i).preVariantArtifactId.isEmpty()
            && m_entries.at(i).preVariantArtifactId == id) {
            *row = i;
            return &m_entries[i];
        }
    }
    *row = -1;
    return m_takenArtifactLookup ? m_takenArtifactLookup(id) : nullptr;
}

void AttachmentQueueModel::classifyFromArtifact(Entry &entry)
{
    const QString source = entry.artifactPath;
    if (source.isEmpty())
        return;
    entry.mime = detectMime(source);
    // Content sniffing calls a gzipped SVG application/gzip; its name still routes it to the screen.
    if (!lightning::svgraster::isSvgMime(entry.mime)) {
        const QString name = entry.fileName.isEmpty()
            ? source : entry.fileName;
        if (name.endsWith(QLatin1String(".svg"), Qt::CaseInsensitive)
            || name.endsWith(QLatin1String(".svgz"), Qt::CaseInsensitive)) {
            QFile head(source);
            if (head.open(QIODevice::ReadOnly)
                && lightning::svgraster::isGzip(head.read(2)))
                entry.mime = QStringLiteral("image/svg+xml");
        }
    }
    qCDebug(lcAttach) << "attachment classified mime=" << entry.mime;
    entry.isImage = entry.mime.startsWith(QLatin1String("image/"));
    entry.animated = entry.mime == QLatin1String("image/gif");
    entry.isVideo = entry.mime.startsWith(QLatin1String("video/"));
    entry.isSvg = lightning::svgraster::isSvgMime(entry.mime);
    // An SVG is not read here: QImageReader would hand it to Qt's SVG plugin
    // unscreened. Its size comes from the conversion's PNG.
    entry.width = 0;
    entry.height = 0;
    if (entry.isImage && !entry.isSvg) {
        QImageReader reader(source);
        const QSize size = imagemeta::displayedSize(reader);
        if (size.isValid()) {
            entry.width = size.width();
            entry.height = size.height();
        }
    }
    entry.isAudio = entry.mime.startsWith(QLatin1String("audio/"));
    entry.sizeBytes = QFileInfo(source).size();
    if (entry.isVideo || entry.isAudio || entry.isSvg) {
        entry.posterPending = true;
        entry.posterTag = QStringLiteral("send:%1").arg(m_nextPosterTag++);
    }
}

void AttachmentQueueModel::startArtifactCapture(int row, bool background)
{
    if (row < 0 || row >= m_entries.size())
        return;
    Entry &entry = m_entries[row];
    entry.artifactPending = true;
    entry.artifactRevision = 0;
    entry.artifactPath.clear();
    QString category;
    if (entry.localPath.isEmpty() && !background) {
        const QString id = m_artifacts->beginFromBytesNow(
            entry.data, entry.mime, entry.fileName, &category);
        if (id.isEmpty()) {
            entry.artifactPending = false;
            entry.state = QStringLiteral("failed");
            entry.error = tr("This attachment could not be prepared for sending. Retry or remove it.");
            entry.retryable = true;
            updateEntry(row);
            return;
        }
        entry.artifactId = id;
        entry.artifactRevision = 1;
        entry.artifactPath = m_artifacts->pathFor(id, 1);
        entry.artifactPending = false;
        if (entry.mime.isEmpty())
            classifyFromArtifact(entry);
        updateEntry(row);
        if (entry.posterPending && entry.state != QLatin1String("failed"))
            startPosterJob(row);
        return;
    }
    const qint64 size = qMax<qint64>(0, QFileInfo(entry.localPath).size());
    if (!background && size <= kInlineArtifactBytes) {
        const QString id = m_artifacts->beginFromFileNow(
            entry.localPath, entry.mime, entry.fileName, &category);
        if (id.isEmpty()) {
            entry.artifactPending = false;
            entry.state = QStringLiteral("failed");
            entry.error = tr("This attachment could not be prepared for sending. Retry or remove it.");
            entry.retryable = true;
            updateEntry(row);
            return;
        }
        entry.artifactId = id;
        entry.artifactRevision = 1;
        entry.artifactPath = m_artifacts->pathFor(id, 1);
        entry.artifactPending = false;
        if (!entry.localPath.isEmpty() && !entry.converted)
            entry.sourceChangedBeforeCapture =
                sourceFileChanged(entry, entry.localPath);
        if (entry.mime.isEmpty())
            classifyFromArtifact(entry);
        updateEntry(row);
        if (entry.posterPending && entry.state != QLatin1String("failed"))
            startPosterJob(row);
        return;
    }
    const QString id = entry.localPath.isEmpty()
        ? m_artifacts->beginFromBytes(entry.data, entry.mime, entry.fileName)
        : m_artifacts->beginFromFile(entry.localPath, entry.mime, entry.fileName);
    if (id.isEmpty()) {
        entry.artifactPending = false;
        entry.state = QStringLiteral("failed");
        entry.error = tr("This attachment could not be prepared for sending. Retry or remove it.");
        entry.retryable = true;
        updateEntry(row);
        return;
    }
    entry.artifactId = id;
}

void AttachmentQueueModel::onArtifactReady(const QString &id, quint64 revision,
                                           qint64 byteLength,
                                           const QByteArray &sha256)
{
    Q_UNUSED(sha256);
    int row = -1;
    Entry *entry = entryForArtifactId(id, &row);
    if (!entry) {
        m_artifacts->release(id);
        return;
    }
    // A pending capture adopted by a variant resolves into the pre-variant snapshot only.
    if (entry->artifactId != id
        && entry->preVariantArtifactId == id) {
        entry->preVariantArtifactRevision = revision;
        entry->preVariantArtifactPath = m_artifacts->pathFor(id, revision);
        entry->preVariantSourceChangedBeforeCapture =
            !entry->preVariantPath.isEmpty() && !entry->preVariantConverted
            && sourceFileChanged(*entry, entry->preVariantPath);
        if (row < 0)
            Q_EMIT takenEntryPrepared();
        else
            updateEntry(row);
        return;
    }
    entry->artifactPending = false;
    entry->artifactRevision = revision;
    entry->artifactPath = m_artifacts->pathFor(id, revision);
    if (!entry->localPath.isEmpty() && !entry->converted)
        entry->sourceChangedBeforeCapture =
            sourceFileChanged(*entry, entry->localPath);
    entry->sizeBytes = byteLength;
    if (entry->mime.isEmpty())
        classifyFromArtifact(*entry);
    if (entry->posterPending && entry->stripMode.isEmpty()
        && entry->state != QLatin1String("failed")
        && (row >= 0 || entry->sendRequested))
        startPosterJob(*entry);
    notifyPrepared(row);
}

void AttachmentQueueModel::onArtifactFailed(const QString &id,
                                            const QString &category)
{
    Q_UNUSED(category);
    int row = -1;
    Entry *entry = entryForArtifactId(id, &row);
    if (!entry)
        return;
    if (entry->artifactId != id
        && entry->preVariantArtifactId == id) {
        entry->preVariantArtifactId.clear();
        entry->preVariantArtifactRevision = 0;
        entry->preVariantArtifactPath.clear();
        entry->preVariantSourceChangedBeforeCapture = false;
        if (row < 0)
            Q_EMIT takenEntryPrepared();
        else
            updateEntry(row);
        return;
    }
    entry->artifactPending = false;
    entry->artifactRevision = 0;
    entry->artifactPath.clear();
    entry->state = QStringLiteral("failed");
    entry->error = tr("This attachment could not be prepared for sending. Retry or remove it.");
    entry->retryable = true;
    notifyPrepared(row);
}

void AttachmentQueueModel::setPosterRequestHook(PosterRequestHook hook)
{
    m_posterHook = std::move(hook);
}

QString AttachmentQueueModel::outgoingName(const Entry &entry,
                                           const QString &sendPath)
{
    return entry.fileName.isEmpty()
        ? QFileInfo(sendPath.isEmpty() ? entry.localPath : sendPath).fileName()
        : entry.fileName;
}

QString AttachmentQueueModel::renameAt(int row, const QString &baseName)
{
    if (row < 0 || row >= m_entries.size())
        return tr("The attachment is no longer available.");
    Entry &entry = m_entries[row];
    if (entry.state == QLatin1String("dispatching")
        || entry.state == QLatin1String("unresolved"))
        return tr("The attachment is already being sent.");
    QString base = matrix::presentable_name::withoutFormatCharacters(baseName);
    for (QChar &c : base) {
        if (c.category() == QChar::Other_Control || c.unicode() == 0x7F)
            c = QLatin1Char(' ');
    }
    base = base.simplified();
    if (base.isEmpty())
        return tr("The name cannot be empty.");
    static const QString forbidden = QStringLiteral("/\\:*?\"<>|");
    for (const QChar c : forbidden) {
        if (base.contains(c))
            return tr("The name cannot contain %1.").arg(forbidden);
    }
    const QString extension = QFileInfo(entry.fileName).suffix();
    const QString newName = extension.isEmpty()
        ? base : base + QLatin1Char('.') + extension;
    if (newName.toUtf8().size() > 255)
        return tr("The name is too long; 255 bytes at most.");
    // A reserved device name followed by any extension is one on Windows,
    // judged on the stem before the first dot.
    static const QSet<QString> reserved = {
        QStringLiteral("CON"), QStringLiteral("PRN"),
        QStringLiteral("AUX"), QStringLiteral("NUL"),
        QStringLiteral("COM1"), QStringLiteral("COM2"), QStringLiteral("COM3"),
        QStringLiteral("COM4"), QStringLiteral("COM5"), QStringLiteral("COM6"),
        QStringLiteral("COM7"), QStringLiteral("COM8"), QStringLiteral("COM9"),
        QStringLiteral("LPT1"), QStringLiteral("LPT2"), QStringLiteral("LPT3"),
        QStringLiteral("LPT4"), QStringLiteral("LPT5"), QStringLiteral("LPT6"),
        QStringLiteral("LPT7"), QStringLiteral("LPT8"), QStringLiteral("LPT9"),
    };
    if (reserved.contains(newName.section(QLatin1Char('.'), 0, 0).toUpper()))
        return tr("That name is reserved on some systems; choose another.");
    if (newName == entry.fileName)
        return {};
    entry.fileName = newName;
    updateEntry(row);
    return {};
}

QString AttachmentQueueModel::originalBaseNameAt(int row) const
{
    if (row < 0 || row >= m_entries.size())
        return {};
    const Entry &entry = m_entries.at(row);
    const QString source = entry.sourcePath.isEmpty()
        ? entry.localPath : entry.sourcePath;
    const QString name = source.isEmpty()
        ? entry.fileName : QFileInfo(source).fileName();
    return QFileInfo(name).completeBaseName();
}

void AttachmentQueueModel::startPosterJob(int row)
{
    if (row < 0 || row >= m_entries.size())
        return;
    startPosterJob(m_entries[row]);
}

void AttachmentQueueModel::startPosterJob(Entry &entry)
{
    if (!entry.stripMode.isEmpty()) {
        // The first job may still be running: a restart shares neither its
        // tag nor its directory.
        const quint64 serial = m_nextPosterTag++;
        entry.posterTag = QStringLiteral("send:%1").arg(serial);
        if (!entry.strip.sub.isEmpty())
            entry.strip.sub += QStringLiteral("-%1").arg(serial);
        startStripJob(entry);
        return;
    }
    entry.posterSourceId = entry.artifactId;
    entry.posterSourceRevision = entry.artifactRevision;
    if (entry.isSvg) {
        startSvgConversion(entry);
        return;
    }
    const QString source = preparedSourcePath(entry);
    if (m_posterHook) {
        m_posterHook(entry.posterTag, source);
        return;
    }
    if (!m_posterExtractor) {
        m_posterExtractor = new VideoPosterExtractor(this);
        m_posterExtractor->setWorkPermits(m_workPermits);
        connect(m_posterExtractor, &VideoPosterExtractor::posterReady,
                this, &AttachmentQueueModel::applyPoster);
    }
    m_posterExtractor->requestPoster(entry.posterTag, source,
                                     entry.sendRequested);
}

void AttachmentQueueModel::cancelPosterJob(const Entry &entry)
{
    if (!entry.posterPending || entry.posterTag.isEmpty())
        return;
    if (!entry.stripMode.isEmpty()) {
        m_stripPermitRequests.take(entry.posterTag).cancel();
        if (const auto flag = m_stripJobs.take(entry.posterTag))
            flag->store(true);
        return;
    }
    if (entry.isSvg)
        return;
    if (m_posterCancelHook)
        m_posterCancelHook(entry.posterTag);
    else if (m_posterExtractor)
        m_posterExtractor->cancel(entry.posterTag);
}

QImage AttachmentQueueModel::clipboardImage(const QMimeData *mime)
{
    // Qt's own clipboard conversion decodes JPEG without its EXIF orientation.
    if (mime->hasFormat(QStringLiteral("image/jpeg"))) {
        QByteArray bytes = mime->data(QStringLiteral("image/jpeg"));
        QBuffer buffer(&bytes);
        buffer.open(QIODevice::ReadOnly);
        QImageReader reader(&buffer, "jpeg");
        reader.setAutoTransform(true);
        const QImage image = reader.read();
        if (!image.isNull())
            return image;
    }
    return mime->hasImage() ? qvariant_cast<QImage>(mime->imageData()) : QImage();
}

bool AttachmentQueueModel::sourceChangedSinceAttach(const Entry &entry) const
{
    if (entry.converted || entry.localPath.isEmpty())
        return false;
    // An owned snapshot captured at admission is what will be sent; only a
    // change that landed during its capture can have polluted it.
    if (!entry.artifactPath.isEmpty())
        return entry.sourceChangedBeforeCapture;
    return sourceFileChanged(entry, entry.localPath);
}

AttachmentQueueModel::SendImage AttachmentQueueModel::prepareImageForSend(
    Entry &entry, ImageSendPrep &prep, const QString &mode, bool allowDefer,
    QString &path, QByteArray &data, QString &sub)
{
    path = preparedSourcePath(entry);
    data = entry.data;
    sub.clear();
    if (!entry.reviewedMode.isEmpty() && entry.reviewedMode == mode) {
        // The reviewed snapshot is what the user approved; the source file's
        // stat may have moved on since the inspection copied its bytes.
        data = entry.reviewedData;
        path = entry.reviewedPath;
        return SendImage::Ready;
    }
    if (sourceChangedSinceAttach(entry))
        return SendImage::Stale;
    if (entry.isVideo || entry.isSvg
        || !ImageSendPrep::needsStrip(mode, entry.mime)) {
        dropStrip(entry);
        return SendImage::Ready;
    }
    if (entry.stripDone && entry.stripMode == mode) {
        const ImageSendPrep::Prepared done = std::exchange(entry.strip, {});
        entry.stripDone = false;
        entry.stripMode.clear();
        if (!done.ok)
            return SendImage::Refused;
        path = done.path;
        data = done.data;
        sub = done.sub;
        return SendImage::Ready;
    }
    dropStrip(entry);
    const QString inputPath = path;
    const QByteArray inputData = data;
    const qint64 size = entry.localPath.isEmpty()
        ? entry.data.size() : QFileInfo(preparedSourcePath(entry)).size();
    if (!allowDefer || size < ImageSendPrep::kBackgroundBytes) {
        if (!prep.prepare(mode, entry.mime, path, data, &sub))
            return SendImage::Refused;
        if (path != inputPath || data != inputData)
            ++entry.preparedRevision;
        return SendImage::Ready;
    }
    entry.stripMode = mode;
    entry.strip.sub = entry.localPath.isEmpty() ? QString() : prep.nextSub();
    entry.posterPending = true;
    entry.posterTag = QStringLiteral("send:%1").arg(m_nextPosterTag++);
    startStripJob(entry);
    return SendImage::Deferred;
}

void AttachmentQueueModel::startStripJob(const Entry &entry)
{
    auto cancelled = std::make_shared<std::atomic<bool>>(false);
    const QString tag = entry.posterTag;
    m_stripJobs.insert(tag, cancelled);
    int row = -1;
    if (Entry *found = entryForTag(tag, &row)) {
        found->stripSourceId = entry.artifactId;
        found->stripSourceRevision = entry.artifactRevision;
    }
    QPointer<AttachmentQueueModel> self(this);
    const auto launch =
        [self, tag, mode = entry.stripMode, path = preparedSourcePath(entry),
         data = entry.data, sub = entry.strip.sub, cancelled](
            lightning::WorkPermits::Permit permit) {
            if (!self)
                return;
            self->m_stripPermitRequests.remove(tag);
            QThreadPool::globalInstance()->start(
                [self, tag, mode, path, data, sub, cancelled,
                 permit = std::move(permit)] {
                    const ImageSendPrep::Prepared result =
                        ImageSendPrep::run(mode, path, data, sub,
                                           cancelled.get());
                    QMetaObject::invokeMethod(
                        QCoreApplication::instance(),
                        [self, tag, result] {
                            if (self)
                                self->finishStrip(tag, result);
                            else
                                ImageSendPrep::discard(result.sub);
                        },
                        Qt::QueuedConnection);
                });
        };
    if (!m_workPermits) {
        launch({});
        return;
    }
    const quint64 request = m_workPermits->request(entry.sendRequested, launch);
    if (m_workPermits->isQueued(request))
        m_stripPermitRequests.insert(tag, {m_workPermits, request});
}

void AttachmentQueueModel::finishStrip(const QString &tag,
                                       const ImageSendPrep::Prepared &result)
{
    m_stripPermitRequests.remove(tag);
    m_stripJobs.remove(tag);
    int row = -1;
    Entry *entry = entryForTag(tag, &row);
    // Removed, cancelled, retargeted or restarted: the copy belongs to no row.
    if (!entry || !entry->posterPending || entry->stripMode.isEmpty()) {
        ImageSendPrep::discard(result.sub);
        return;
    }
    if (entry->stripSourceId != entry->artifactId
        || entry->stripSourceRevision != entry->artifactRevision) {
        ImageSendPrep::discard(result.sub);
        entry->posterPending = false;
        return;
    }
    entry->posterPending = false;
    entry->stripDone = true;
    entry->strip = result;
    if (result.ok)
        ++entry->preparedRevision;
    notifyPrepared(row);
}

void AttachmentQueueModel::dropStrip(Entry &entry)
{
    if (entry.stripMode.isEmpty())
        return;
    if (entry.posterPending) {
        cancelPosterJob(entry);
        entry.posterPending = false;
    }
    ImageSendPrep::discard(entry.strip.sub);
    entry.strip = {};
    entry.stripDone = false;
    entry.stripMode.clear();
}

QString AttachmentQueueModel::convertedDirectory()
{
    if (m_convertedDir && m_convertedDir->isValid())
        return m_convertedDir->path();
    namespace svg = lightning::svgraster;
    const QString root = svg::hooks().scratchRoot ? svg::hooks().scratchRoot()
                                                  : QDir::tempPath();
    m_convertedDir = std::shared_ptr<QTemporaryDir>(new QTemporaryDir(
        root + QStringLiteral("/lightning-svgsend-XXXXXX")),
        [release = svg::hooks().releaseScratchDir](QTemporaryDir *dir) {
            if (release)
                release(dir->path());
            delete dir;
        });
    if (!m_convertedDir->isValid()) {
        m_convertedDir.reset();
        return {};
    }
    QFile::setPermissions(m_convertedDir->path(),
                          QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    if (svg::hooks().holdScratchDir)
        svg::hooks().holdScratchDir(m_convertedDir->path());
    return m_convertedDir->path();
}

void AttachmentQueueModel::startSvgConversion(int row)
{
    startSvgConversion(m_entries.at(row));
}

void AttachmentQueueModel::startSvgConversion(const Entry &entry)
{
    namespace svg = lightning::svgraster;
    const QString tag = entry.posterTag;
    const QString path = preparedSourcePath(entry);
    QPointer<AttachmentQueueModel> self(this);
    svg::rasterizeFileAsync(
        path, svg::attachmentPolicy(), this,
        [self, tag](const svg::Result &result) {
            if (self)
                self->finishSvgConversion(tag, result);
        });
}

void AttachmentQueueModel::finishSvgConversion(
    const QString &tag, const lightning::svgraster::Result &result)
{
    namespace svg = lightning::svgraster;
    int row = -1;
    Entry *found = entryForTag(tag, &row);
    if (!found)
        return;
    Entry &entry = *found;
    if (!entry.posterPending)
        return;
    if (entry.posterSourceId != entry.artifactId
        || entry.posterSourceRevision != entry.artifactRevision)
        return;
    entry.posterPending = false;
    const auto fail = [&](const QString &message, bool retryable = true) {
        entry.state = QStringLiteral("failed");
        entry.error = message;
        entry.retryable = retryable;
        notifyPrepared(row);
    };
    if (!result.refusal.isEmpty()) {
        qCInfo(lcAttach) << "svg conversion refused reason="
                         << qPrintable(result.refusal);
        fail(svg::userMessage(result.refusal),
             svg::isRetryable(result.refusal));
        return;
    }
    if (exceedsUploadLimit(result.png.size())) {
        fail(uploadLimitMessage(), false);
        return;
    }
    const QString dir = convertedDirectory();
    QString base = QFileInfo(entry.fileName).completeBaseName();
    if (base.isEmpty())
        base = QStringLiteral("image");
    const QString subdir =
        QDir(dir).filePath(QString::number(m_nextConverted++));
    const QString pngPath = QDir(subdir).filePath(base + QStringLiteral(".png"));
    QFile out(pngPath);
    if (dir.isEmpty() || !QDir().mkpath(subdir)
        || !out.open(QIODevice::WriteOnly)
        || out.write(result.png) != result.png.size()) {
        fail(tr("The converted picture couldn't be saved."));
        return;
    }
    out.close();
    out.setPermissions(QFile::ReadOwner | QFile::WriteOwner);

    entry.sourcePath = entry.localPath;
    entry.localPath = pngPath;
    entry.converted = true;
    entry.fileName = base + QStringLiteral(".png");
    entry.mime = QStringLiteral("image/png");
    entry.sizeBytes = result.png.size();
    entry.width = result.size.width();
    entry.height = result.size.height();
    entry.isSvg = false;
    entry.isImage = true;
    entry.animated = false;
    entry.error.clear();
    entry.retryable = true;
    QString category;
    const QString previousId = entry.artifactId;
    const QString id = m_artifacts->beginFromFileNow(
        pngPath, entry.mime, entry.fileName, &category);
    if (id.isEmpty()) {
        fail(tr("The converted picture couldn't be prepared for sending."));
        return;
    }
    if (!previousId.isEmpty())
        m_artifacts->release(previousId);
    entry.artifactId = id;
    entry.artifactRevision = 1;
    entry.artifactPath = m_artifacts->pathFor(id, 1);
    entry.artifactPending = false;
    notifyPrepared(row);
}

int AttachmentQueueModel::rowForPosterTag(const QString &tag) const
{
    for (int row = 0; row < m_entries.size(); ++row) {
        if (m_entries.at(row).posterTag == tag
            || m_entries.at(row).variantTag == tag)
            return row;
    }
    return -1;
}

AttachmentQueueModel::Entry *AttachmentQueueModel::entryForTag(const QString &tag, int *row)
{
    *row = rowForPosterTag(tag);
    if (*row >= 0)
        return &m_entries[*row];
    return m_takenLookup ? m_takenLookup(tag) : nullptr;
}

void AttachmentQueueModel::notifyPrepared(int row)
{
    if (row < 0) {
        Q_EMIT takenEntryPrepared();
        return;
    }
    updateEntry(row);
    Q_EMIT entryPrepared(row);
}

void AttachmentQueueModel::applyPoster(const QString &tag,
                                       const QByteArray &poster,
                                       const QSize &posterSize,
                                       const QSize &sourceSize,
                                       qint64 durationMs)
{
    int row = -1;
    Entry *found = entryForTag(tag, &row);
    if (!found)
        return;
    Entry &entry = *found;
    if (!entry.posterPending)
        return;
    if (entry.posterSourceId != entry.artifactId
        || entry.posterSourceRevision != entry.artifactRevision)
        return;
    entry.posterPending = false;
    if (!poster.isEmpty() && posterSize.isValid() && !posterSize.isEmpty()) {
        entry.poster = poster;
        entry.posterWidth = posterSize.width();
        entry.posterHeight = posterSize.height();
    }
    if (sourceSize.isValid() && !sourceSize.isEmpty()) {
        entry.width = sourceSize.width();
        entry.height = sourceSize.height();
    }
    if (durationMs > 0)
        entry.durationMs = durationMs;
    notifyPrepared(row);
}

QString AttachmentQueueModel::addImageData(const QByteArray &bytes,
                                           const QString &mime,
                                           int width, int height,
                                           bool deferCapture)
{
    if (bytes.isEmpty())
        return tr("The clipboard image is empty.");
    if (exceedsUploadLimit(bytes.size()))
        return tr("The image is larger than the server's upload limit (%1).")
            .arg(humanSize(uploadLimit()));

    Entry entry;
    entry.attachmentId = m_nextAttachmentId++;
    entry.data = bytes;
    entry.fileName = QStringLiteral("pasted-image.png");
    entry.mime = mime.isEmpty() ? QStringLiteral("image/png") : mime;
    entry.sizeBytes = bytes.size();
    entry.width = width;
    entry.height = height;
    entry.isImage = true;
    if (m_stagedImages)
        entry.stagedToken = m_stagedImages->add(bytes);

    const int row = static_cast<int>(m_entries.size());
    beginInsertRows({}, row, row);
    m_entries.append(entry);
    endInsertRows();
    Q_EMIT countChanged();
    startArtifactCapture(row, deferCapture);
    return {};
}

namespace {
void removeOwnedRendition(const QString &path)
{
    if (path.isEmpty())
        return;
    QFile::remove(path);
    const QDir parent = QFileInfo(path).dir();
    if (parent.dirName().startsWith(QLatin1String("edit-")))
        QDir().rmdir(parent.absolutePath());
}
}

void AttachmentQueueModel::releaseStaged(const Entry &entry)
{
    cancelPosterJob(entry);
    if (!entry.stripMode.isEmpty())
        ImageSendPrep::discard(entry.strip.sub);
    if (m_stagedImages && !entry.stagedToken.isEmpty())
        m_stagedImages->remove(entry.stagedToken);
    if (m_artifacts && !entry.artifactId.isEmpty())
        m_artifacts->release(entry.artifactId);
    if (m_artifacts && !entry.preVariantArtifactId.isEmpty()
        && entry.preVariantArtifactId != entry.artifactId)
        m_artifacts->release(entry.preVariantArtifactId);
    if (entry.converted)
        removeOwnedRendition(entry.localPath);
    if (entry.keptOriginal && entry.preVariantConverted
        && entry.preVariantPath != entry.localPath)
        removeOwnedRendition(entry.preVariantPath);
    removeOwnedRendition(entry.editPreviewPath);
}

void AttachmentQueueModel::retainDispatchSource(const Entry &entry,
                                                const QString &path,
                                                ImageSendPrep &prep,
                                                const QString &strippedSub)
{
    auto source = m_artifacts->retainRevision(entry.artifactId, entry.artifactRevision);
    std::shared_ptr<const void> rendition;
    if (!strippedSub.isEmpty()) {
        rendition = prep.retain(strippedSub);
    } else if (entry.reviewedFolder && path == entry.reviewedPath) {
        // The inspected rendition lives under the converted scratch root.
        rendition = std::make_shared<std::pair<std::shared_ptr<QTemporaryDir>,
                                            std::shared_ptr<QTemporaryDir>>>(
            m_convertedDir, entry.reviewedFolder);
    }
    if (rendition) {
        source = std::make_shared<std::pair<std::shared_ptr<const void>,
                                            std::shared_ptr<const void>>>(
            std::move(source), std::move(rendition));
    }
    m_client->retainAttachmentSource(entry.opId, std::move(source));
}

int AttachmentQueueModel::detachInFlight(quint64 generation)
{
    int held = 0;
    for (int row = 0; row < m_entries.size(); ++row) {
        Entry &entry = m_entries[row];
        if (entry.sessionGeneration != generation
            || entry.state != QLatin1String("dispatching"))
            continue;
        detachEntry(entry);
        updateEntry(row);
        ++held;
    }
    return held;
}

void AttachmentQueueModel::detachEntry(Entry &entry)
{
    if (entry.state != QLatin1String("dispatching"))
        return;
    releaseStaged(entry);
    entry.localPath.clear();
    entry.sourcePath.clear();
    entry.data.clear();
    entry.stagedToken.clear();
    entry.editPreviewPath.clear();
    entry.artifactId.clear();
    entry.artifactPath.clear();
    entry.artifactRevision = 0;
    entry.reviewedFolder.reset();
    entry.reviewedPath.clear();
    entry.reviewedData.clear();
    entry.state = QStringLiteral("unresolved");
    entry.error = tr("Send outcome unknown. Check the conversation before sending again.");
    entry.retryable = false;
}

namespace {

struct EditJob {
    QString localPath;
    QByteArray data;
    QString fileName;
    QString mime;
    qreal left = 0;
    qreal top = 0;
    qreal right = 1;
    qreal bottom = 1;
    int quarterTurns = 0;
    bool mirror = false;
    QList<QList<QPointF>> strokes;
    QString workDir;
};

struct EditResult {
    QString error;
    QString path;
    QSize size;
    bool animated = false;
};

// Touches no model state, so it may run on any thread.
EditResult renderEdit(const EditJob &job)
{
    qint64 work = 0;
    const auto fail = [&work](const QString &reason) {
        stalltrace::noteGuiWork("image-edit", work);
        return EditResult{reason, {}, {}, false};
    };
    constexpr int maxEdge = 4096;
    QByteArray bytes = job.data;
    QBuffer buffer(&bytes);
    QImageReader reader;
    if (job.localPath.isEmpty()) {
        buffer.open(QIODevice::ReadOnly);
        reader.setDevice(&buffer);
        work += bytes.size();
    } else {
        reader.setFileName(job.localPath);
        work += QFileInfo(job.localPath).size();
    }
    const QByteArray format = reader.format().toLower();
    if (format != "png" && format != "jpeg" && format != "jpg"
        && format != "gif" && format != "webp" && format != "bmp"
        && format != "jxl")
        return fail(AttachmentQueueModel::tr("This image format cannot be edited."));
    reader.setAutoTransform(true);
    bool wasAnimated = reader.imageCount() > 1;
    if (!wasAnimated && (format == "gif" || format == "webp")) {
        QByteArray animationBytes = bytes;
        if (!job.localPath.isEmpty()) {
            QFile sourceFile(job.localPath);
            if (sourceFile.open(QIODevice::ReadOnly))
                animationBytes = sourceFile.readAll();
            work += animationBytes.size();
        }
        wasAnimated = lightning::animsniff::isAnimation(animationBytes);
    }
    const QSize sourceSize = reader.size();
    if (!sourceSize.isValid() || sourceSize.width() > 8192
        || sourceSize.height() > 8192
        || qint64(sourceSize.width()) * sourceSize.height()
               > 32LL * 1024 * 1024)
        return fail(AttachmentQueueModel::tr("This image is too large to edit."));
    QSize target = sourceSize;
    if (qMax(sourceSize.width(), sourceSize.height()) > maxEdge)
        target = sourceSize.scaled(maxEdge, maxEdge, Qt::KeepAspectRatio);
    target = imagemeta::decodeSizeWithinBudget(reader, target, qint64(64) << 20);
    if (target != sourceSize)
        reader.setScaledSize(target);
    QImage source = reader.read();
    if (source.isNull() || source.width() > maxEdge
        || source.height() > maxEdge || qint64(source.width()) * source.height()
                                     > 16LL * 1024 * 1024)
        return fail(AttachmentQueueModel::tr("This image could not be decoded safely."));
    QTransform transform;
    if (job.mirror)
        transform.scale(-1, 1);
    transform.rotate(job.quarterTurns * 90);
    QImage output = source.transformed(transform, Qt::FastTransformation);
    source = QImage();
    if (output.isNull())
        return fail(AttachmentQueueModel::tr("The image edit failed."));
    const QRect bounds(QPoint(), output.size());
    const QRect crop(qRound(job.left * output.width()),
                     qRound(job.top * output.height()),
                     qRound((job.right - job.left) * output.width()),
                     qRound((job.bottom - job.top) * output.height()));
    const QRect clipped = crop.intersected(bounds);
    if (clipped.isEmpty())
        return fail(AttachmentQueueModel::tr("The crop is empty."));
    output = output.copy(clipped);
    QImage clean(output.size(), QImage::Format_ARGB32_Premultiplied);
    if (clean.isNull())
        return fail(AttachmentQueueModel::tr("The image edit failed."));
    clean.fill(Qt::transparent);
    {
        QPainter flatten(&clean);
        flatten.drawImage(QPoint(), output);
    }
    output = std::move(clean);
    if (!job.strokes.isEmpty()) {
        QPainter painter(&output);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(QPen(QColor(255, 45, 45), qMax(2, output.width() / 180),
                            Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        for (const QList<QPointF> &points : job.strokes) {
            QPainterPath path;
            bool first = true;
            for (const QPointF &point : points) {
                const QPointF pixel(point.x() * output.width(),
                                    point.y() * output.height());
                if (first) { path.moveTo(pixel); first = false; }
                else path.lineTo(pixel);
            }
            if (points.size() == 1)
                painter.drawPoint(path.currentPosition());
            else
                painter.drawPath(path);
        }
    }
    QString base = QFileInfo(job.fileName).completeBaseName();
    if (base.isEmpty())
        base = QStringLiteral("image");
    const bool jpeg = job.mime == QLatin1String("image/jpeg");
    if (jpeg) {
        QImage opaque(output.size(), QImage::Format_RGB32);
        if (opaque.isNull())
            return fail(AttachmentQueueModel::tr("The image edit failed."));
        opaque.fill(Qt::white);
        QPainter(&opaque).drawImage(QPoint(), output);
        output = std::move(opaque);
    }
    QByteArray encoded;
    QBuffer encodeBuffer(&encoded);
    if (!encodeBuffer.open(QIODevice::WriteOnly))
        return fail(AttachmentQueueModel::tr("The image edit could not be saved."));
    QImageWriter writer(&encodeBuffer, jpeg ? "jpeg" : "png");
    if (jpeg)
        writer.setQuality(90);
    if (!writer.write(output))
        return fail(AttachmentQueueModel::tr("The image edit could not be saved."));
    work += encoded.size();
    // mkdir, not mkpath: a scratch directory removed underneath must not be
    // recreated.
    if (!QDir().mkdir(job.workDir))
        return fail(AttachmentQueueModel::tr("The image edit could not be saved."));
    const QString path = QDir(job.workDir).filePath(
        base + (jpeg ? QStringLiteral(".jpg") : QStringLiteral(".png")));
    lightning::scratch::ScratchFile file(path);
    if (!file.open() || file.write(encoded) != encoded.size()
        || !file.commit()) {
        file.cancelWriting();
        QDir().rmdir(job.workDir);
        return fail(AttachmentQueueModel::tr("The image edit could not be saved."));
    }
    stalltrace::noteGuiWork("image-edit", work);
    return EditResult{{}, path, output.size(), wasAnimated};
}

}

QVariantMap AttachmentQueueModel::renderImageEdit(
    int row, qreal left, qreal top, qreal right, qreal bottom,
    int quarterTurns, bool mirror, const QVariantList &strokes)
{
    const auto fail = [this](const QString &reason) {
        return QVariantMap{{QStringLiteral("error"), reason}};
    };
    if (row < 0 || row >= m_entries.size())
        return fail(tr("The attachment is no longer available."));
    Entry &entry = m_entries[row];
    if (!entry.isImage || entry.isSvg || entry.posterPending
        || entry.artifactPending
        || entry.state == QLatin1String("dispatching")
        || entry.state == QLatin1String("unresolved"))
        return fail(tr("This image cannot be edited yet."));
    if (!std::isfinite(left) || !std::isfinite(top) || !std::isfinite(right)
        || !std::isfinite(bottom) || left < 0 || top < 0 || right > 1
        || bottom > 1 || right - left < 0.01 || bottom - top < 0.01
        || quarterTurns < 0 || quarterTurns > 3 || strokes.size() > 128)
        return fail(tr("Invalid image edit."));

    EditJob job;
    job.left = left;
    job.top = top;
    job.right = right;
    job.bottom = bottom;
    job.quarterTurns = quarterTurns;
    job.mirror = mirror;
    for (const QVariant &strokeValue : strokes) {
        const QVariantList points = strokeValue.toList();
        if (points.size() > 2048)
            return fail(tr("Too many annotation points."));
        QList<QPointF> stroke;
        stroke.reserve(points.size());
        for (const QVariant &pointValue : points) {
            const QVariantMap point = pointValue.toMap();
            const qreal x = point.value(QStringLiteral("x")).toDouble();
            const qreal y = point.value(QStringLiteral("y")).toDouble();
            if (!std::isfinite(x) || !std::isfinite(y) || x < 0 || x > 1
                || y < 0 || y > 1)
                return fail(tr("Invalid annotation point."));
            stroke.append(QPointF(x, y));
        }
        job.strokes.append(stroke);
    }

    constexpr qint64 maxInput = 64LL * 1024 * 1024;
    const QString sourcePath = preparedSourcePath(entry);
    const qint64 inputBytes = sourcePath.isEmpty()
        ? entry.data.size() : QFileInfo(sourcePath).size();
    if (inputBytes > maxInput)
        return fail(tr("This image is too large to edit."));
    const QString dir = convertedDirectory();
    if (dir.isEmpty())
        return fail(tr("The image edit could not be saved."));
    job.localPath = sourcePath;
    job.data = entry.data;
    job.fileName = entry.fileName;
    job.mime = entry.mime;
    job.workDir = QDir(dir).filePath(
        QStringLiteral("edit-%1").arg(m_nextPosterTag++));

    // A pending render this one supersedes is discarded when it lands.
    entry.editRequest = 0;
    QSize pixels(entry.width, entry.height);
    if (!pixels.isValid() || pixels.isEmpty()) {
        QImageReader header(sourcePath);
        pixels = header.size();
    }
    if (inputBytes < ImageSendPrep::kBackgroundBytes && pixels.isValid()
        && qint64(pixels.width()) * pixels.height() < kBackgroundEditPixels) {
        const EditResult result = renderEdit(job);
        return finishImageEdit(entry, result.error, result.path, result.size,
                               result.animated);
    }
    const int request = m_nextEditRequest++;
    entry.editRequest = request;
    entry.editSourceId = entry.artifactId;
    entry.editSourceRevision = entry.artifactRevision;
    QPointer<AttachmentQueueModel> self(this);
    QThreadPool::globalInstance()->start([self, request, job] {
        const EditResult result = renderEdit(job);
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [self, request, result] {
                if (self)
                    self->applyImageEdit(request, result.error, result.path,
                                         result.size, result.animated);
                else
                    removeOwnedRendition(result.path);
            },
            Qt::QueuedConnection);
    });
    return {{QStringLiteral("pending"), true},
            {QStringLiteral("request"), request}};
}

void AttachmentQueueModel::applyImageEdit(int request, const QString &error,
                                          const QString &path,
                                          const QSize &size, bool animated)
{
    for (Entry &entry : m_entries) {
        if (entry.editRequest != request)
            continue;
        entry.editRequest = 0;
        if (entry.editSourceId != entry.artifactId
            || entry.editSourceRevision != entry.artifactRevision) {
            removeOwnedRendition(path);
            Q_EMIT imageEditRendered(
                request, {{QStringLiteral("error"),
                           tr("This attachment changed before the edit finished.")}});
            return;
        }
        entry.editSourceId.clear();
        entry.editSourceRevision = 0;
        Q_EMIT imageEditRendered(
            request, finishImageEdit(entry, error, path, size, animated));
        return;
    }
    // Removed, cancelled, moved out with the tray or superseded.
    removeOwnedRendition(path);
}

QVariantMap AttachmentQueueModel::finishImageEdit(Entry &entry,
                                                  const QString &error,
                                                  const QString &path,
                                                  const QSize &size,
                                                  bool animated)
{
    if (!error.isEmpty())
        return {{QStringLiteral("error"), error}};
    if (exceedsUploadLimit(QFileInfo(path).size())) {
        removeOwnedRendition(path);
        return {{QStringLiteral("error"), uploadLimitMessage()}};
    }
    removeOwnedRendition(entry.editPreviewPath);
    entry.editPreviewPath = path;
    return {{QStringLiteral("url"), QUrl::fromLocalFile(path)},
            {QStringLiteral("width"), size.width()},
            {QStringLiteral("height"), size.height()},
            {QStringLiteral("animated"), animated}};
}

bool AttachmentQueueModel::commitImageEdit(int row)
{
    if (row < 0 || row >= m_entries.size())
        return false;
    Entry &entry = m_entries[row];
    if (entry.editPreviewPath.isEmpty() || !QFileInfo::exists(entry.editPreviewPath)
        || entry.state == QLatin1String("dispatching")
        || entry.state == QLatin1String("unresolved") || entry.editRequest != 0
        || entry.posterPending)
        return false;
    entry.inspection = 0;
    entry.reviewedMode.clear();
    entry.reviewedData.clear();
    entry.reviewedFolder.reset();
    entry.reviewedPath.clear();
    dropStrip(entry);
    entry.variantApplyRequest = 0;
    entry.variantRequest = 0;
    entry.variantTag.clear();
    // The edit is the new reviewed baseline; the pre-variant rendition and the
    // counts taken from it no longer describe what would be sent.
    if (entry.keptOriginal) {
        if (m_artifacts && !entry.preVariantArtifactId.isEmpty()
            && entry.preVariantArtifactId != entry.artifactId)
            m_artifacts->release(entry.preVariantArtifactId);
        entry.preVariantArtifactId.clear();
        entry.preVariantArtifactRevision = 0;
        entry.preVariantArtifactPath.clear();
        entry.preVariantSourceChangedBeforeCapture = false;
        if (entry.preVariantConverted
            && entry.preVariantPath != entry.editPreviewPath)
            removeOwnedRendition(entry.preVariantPath);
        entry.keptOriginal = false;
        entry.preVariantPath.clear();
        entry.preVariantConverted = false;
        entry.originalFileName.clear();
        entry.originalMime.clear();
        entry.originalSizeBytes = 0;
        entry.originalWidth = 0;
        entry.originalHeight = 0;
    }
    const bool wasConverted = entry.converted;
    if (wasConverted)
        removeOwnedRendition(entry.localPath);
    if (!entry.stagedToken.isEmpty() && m_stagedImages)
        m_stagedImages->remove(entry.stagedToken);
    entry.stagedToken.clear();
    entry.data.clear();
    // An owned rendition was just deleted; only the user's own file may be the
    // pre-edit source.
    if (!wasConverted && entry.sourcePath.isEmpty())
        entry.sourcePath = entry.localPath;
    entry.localPath = entry.editPreviewPath;
    entry.editPreviewPath.clear();
    entry.converted = true;
    entry.animated = false;
    const bool jpeg = entry.localPath.endsWith(QLatin1String(".jpg"));
    entry.mime = jpeg ? QStringLiteral("image/jpeg") : QStringLiteral("image/png");
    entry.fileName = QFileInfo(entry.fileName).completeBaseName()
                     + (jpeg ? QStringLiteral(".jpg") : QStringLiteral(".png"));
    entry.sizeBytes = QFileInfo(entry.localPath).size();
    QImageReader reader(entry.localPath);
    const QSize size = reader.size();
    entry.width = size.width();
    entry.height = size.height();
    QString category;
    const QString previousId = entry.artifactId;
    const QString artifactId = m_artifacts->beginFromFileNow(
        entry.localPath, entry.mime, entry.fileName, &category);
    if (artifactId.isEmpty()) {
        entry.state = QStringLiteral("failed");
        entry.error = tr("This attachment could not be prepared for sending. Retry or remove it.");
        entry.retryable = true;
        entry.sendRequested = false;
        updateEntry(row);
        return false;
    }
    if (!previousId.isEmpty())
        m_artifacts->release(previousId);
    entry.artifactId = artifactId;
    entry.artifactRevision = 1;
    entry.artifactPath = m_artifacts->pathFor(artifactId, 1);
    entry.artifactPending = false;
    ++entry.preparedRevision;
    entry.state = QStringLiteral("queued");
    entry.error.clear();
    entry.retryable = true;
    entry.sendRequested = false;
    updateEntry(row);
    return true;
}

void AttachmentQueueModel::cancelImageEdit(int row)
{
    if (row < 0 || row >= m_entries.size())
        return;
    Entry &entry = m_entries[row];
    entry.editRequest = 0;
    entry.editSourceId.clear();
    entry.editSourceRevision = 0;
    removeOwnedRendition(entry.editPreviewPath);
    entry.editPreviewPath.clear();
}

namespace {

// Balanced and Smaller: two deterministic encoder settings. An image with
// transparency keeps PNG so nothing is flattened without consent.
struct SizeVariantSpec {
    const char *key;
    int maxEdge;
    int quality;
};
constexpr SizeVariantSpec kSizeVariantSpecs[] = {
    { "balanced", 2560, 85 },
    { "smaller", 1600, 70 },
};
constexpr int kVariantMaxEdge = 2560;

struct VariantSource {
    QImage image;
    bool animated = false;
};

// An APNG declares itself with acTL before the first IDAT; flattening it
// would silently drop every frame after the first.
bool pngApngHasAnimation(const QString &path, const QByteArray &bytes)
{
    const auto chunkIs = [](const QByteArray &chunk,
                            const char *type) {
        return chunk.size() == 4 && chunk.at(0) == type[0]
            && chunk.at(1) == type[1] && chunk.at(2) == type[2]
            && chunk.at(3) == type[3];
    };
    const auto scan = [&chunkIs](QIODevice *device) {
        if (device->read(8).size() != 8)
            return false;
        for (int chunk = 0; chunk < 64; ++chunk) {
            const QByteArray header = device->read(8);
            if (header.size() != 8)
                return false;
            const quint32 length =
                (quint32(quint8(header.at(0))) << 24)
                | (quint32(quint8(header.at(1))) << 16)
                | (quint32(quint8(header.at(2))) << 8)
                | quint32(quint8(header.at(3)));
            const QByteArray type = header.mid(4, 4);
            if (chunkIs(type, "acTL"))
                return true;
            if (chunkIs(type, "IDAT"))
                return false;
            if (!device->seek(device->pos() + length + 4))
                return false;
        }
        return false;
    };
    if (!path.isEmpty()) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) && scan(&file);
    }
    QBuffer buffer;
    buffer.setData(bytes);
    return buffer.open(QIODevice::ReadOnly) && scan(&buffer);
}

VariantSource variantSourceImage(const QString &path, const QByteArray &bytes)
{
    QByteArray input = bytes;
    QBuffer buffer(&input);
    QImageReader reader;
    if (path.isEmpty()) {
        buffer.open(QIODevice::ReadOnly);
        reader.setDevice(&buffer);
    } else {
        reader.setFileName(path);
    }
    // The sniff runs before any decode so a container animation is reported as
    // such even when the plugin cannot read a frame from it.
    QByteArray head = bytes.left(12);
    if (!path.isEmpty()) {
        QFile probe(path);
        if (!probe.open(QIODevice::ReadOnly))
            return {};
        head = probe.peek(12);
    }
    const bool animatedContainer =
        head.startsWith("GIF87a") || head.startsWith("GIF89a")
        || (head.size() >= 12 && head.startsWith("RIFF")
            && head.mid(8, 4) == QLatin1String("WEBP"));
    if (animatedContainer) {
        QByteArray probe = bytes;
        if (!path.isEmpty()) {
            QFile file(path);
            if (!file.open(QIODevice::ReadOnly))
                return {};
            probe = file.readAll();
        }
        if (lightning::animsniff::isAnimation(probe))
            return {QImage(), true};
    }
    const QByteArray format = reader.format().toLower();
    if (format != "png" && format != "jpeg" && format != "jpg"
        && format != "webp" && format != "bmp" && format != "gif")
        return {};
    if (format == "png"
        && (reader.imageCount() > 1 || pngApngHasAnimation(path, bytes)))
        return {QImage(), true};
    reader.setAutoTransform(true);
    const QSize source = reader.size();
    if (!source.isValid() || source.isEmpty() || source.width() > 8192
        || source.height() > 8192
        || qint64(source.width()) * source.height() > 32LL * 1024 * 1024)
        return {};
    QSize target = source;
    if (qMax(source.width(), source.height()) > kVariantMaxEdge)
        target = source.scaled(kVariantMaxEdge, kVariantMaxEdge,
                               Qt::KeepAspectRatio);
    target = imagemeta::decodeSizeWithinBudget(reader, target,
                                               qint64(64) << 20);
    if (target != source)
        reader.setScaledSize(target);
    const QImage image = reader.read();
    if (image.isNull() || qint64(image.width()) * image.height()
                              > 16LL * 1024 * 1024)
        return {};
    return {image, false};
}

struct VariantEncode {
    bool ok = false;
    QByteArray bytes;
    QSize size;
    bool alpha = false;
};

VariantEncode encodeSizeVariant(const QImage &source,
                                const SizeVariantSpec &spec)
{
    QImage scaled = source;
    if (qMax(source.width(), source.height()) > spec.maxEdge)
        scaled = source.scaled(spec.maxEdge, spec.maxEdge,
                               Qt::KeepAspectRatio,
                               Qt::SmoothTransformation);
    VariantEncode out;
    out.size = scaled.size();
    out.alpha = scaled.hasAlphaChannel();
    QBuffer buffer(&out.bytes);
    if (!buffer.open(QIODevice::WriteOnly))
        return out;
    QImageWriter writer(&buffer, out.alpha ? "png" : "jpeg");
    if (!out.alpha)
        writer.setQuality(spec.quality);
    if (!writer.write(scaled))
        return out;
    out.ok = true;
    return out;
}

// The rendition the user reviewed: an edit or conversion replaces localPath,
// while sourcePath stays the pre-edit file the editor may restore.
QString variantSourcePath(const AttachmentQueueModel::Entry &entry)
{
    return entry.keptOriginal ? entry.preVariantPath : entry.localPath;
}

// Changes when an edit, conversion or earlier size choice replaces the bytes a
// counted choice refers to; a stale menu must not apply to a new rendition.
QString variantRenditionSignature(const AttachmentQueueModel::Entry &entry)
{
    const QString source = variantSourcePath(entry);
    const QFileInfo info(source);
    return QStringList{
        source,
        QString::number(source.isEmpty() ? entry.data.size() : info.size()),
        QString::number(source.isEmpty()
                            ? 0 : info.lastModified().toMSecsSinceEpoch()),
        QString::number(entry.sizeBytes),
        entry.fileName,
    }.join(QLatin1Char('|'));
}

// A source that is the user's own file must still be the file admitted to the
// tray; an owned rendition only changes when this model changes it.
bool variantSourceChanged(const AttachmentQueueModel::Entry &entry)
{
    const QString source = variantSourcePath(entry);
    if (source.isEmpty())
        return false;
    const bool owned = entry.keptOriginal ? entry.preVariantConverted
                                          : entry.converted;
    if (owned)
        return false;
    return sourceFileChanged(entry, source);
}

// The stat a worker captured when its job was scheduled; the encoder must read
// the same file, not one swapped in while the job waited for a thread.
struct SourceFingerprint {
    qint64 size = -1;
    qint64 modified = -1;
    quint64 device = 0;
    quint64 inode = 0;
    bool valid = false;
};

SourceFingerprint fingerprintForPath(const QString &path)
{
    SourceFingerprint out;
    if (path.isEmpty())
        return out;
    const QFileInfo info(path);
    if (!info.isFile())
        return out;
    out.size = info.size();
    out.modified = info.lastModified().toSecsSinceEpoch();
    const FileIdentity identity = fileIdentity(path);
    out.device = identity.device;
    out.inode = identity.inode;
    out.valid = true;
    return out;
}

#ifdef Q_OS_UNIX
bool openedFileMatches(QFile &file, const SourceFingerprint &expected)
{
    struct stat st;
    if (::fstat(int(file.handle()), &st) != 0)
        return false;
    if (!S_ISREG(st.st_mode) || qint64(st.st_size) != expected.size)
        return false;
    if (expected.modified >= 0 && qint64(st.st_mtime) != expected.modified)
        return false;
    if (expected.inode != 0
        && (quint64(st.st_dev) != expected.device
            || quint64(st.st_ino) != expected.inode))
        return false;
    return true;
}
#elif defined(Q_OS_WIN)
bool openedFileMatches(QFile &file, const SourceFingerprint &expected)
{
    const intptr_t fd = file.handle();
    if (fd < 0)
        return false;
    HANDLE handle = reinterpret_cast<HANDLE>(::_get_osfhandle(int(fd)));
    if (handle == INVALID_HANDLE_VALUE || !handle)
        return false;
    BY_HANDLE_FILE_INFORMATION info{};
    if (!::GetFileInformationByHandle(handle, &info))
        return false;
    const quint64 size =
        (quint64(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    if (qint64(size) != expected.size)
        return false;
    if (expected.modified >= 0) {
        const quint64 ticks =
            (quint64(info.ftLastWriteTime.dwHighDateTime) << 32)
            | info.ftLastWriteTime.dwLowDateTime;
        const qint64 modified = qint64(ticks / 10000000ULL) - 11644473600LL;
        if (modified != expected.modified)
            return false;
    }
    const quint64 device = info.dwVolumeSerialNumber;
    const quint64 inode =
        (quint64(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    if (expected.inode != 0
        && (device != expected.device || inode != expected.inode))
        return false;
    return true;
}
#else
bool openedFileMatches(QFile &file, const SourceFingerprint &expected)
{
    Q_UNUSED(file)
    return expected.valid;
}
#endif

// Reads the source once, through the handle the encoder will use, and refuses
// when it is not the file whose size/identity was captured at scheduling.
bool readValidatedSource(const QString &path,
                         const SourceFingerprint &expected,
                         QByteArray *bytes)
{
    if (path.isEmpty())
        return true;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    if (expected.valid && !openedFileMatches(file, expected))
        return false;
    const QByteArray read = file.readAll();
    if (expected.valid) {
        if (read.size() != expected.size
            || !openedFileMatches(file, expected))
            return false;
    }
    *bytes = read;
    return true;
}

// The same pixel and compressed-byte guard the image editor uses: a highly
// compressible photo can sit under the byte threshold and still be too large
// to encode inline.
bool variantNeedsBackground(const AttachmentQueueModel::Entry &entry,
                            qint64 inputBytes)
{
    const int width = entry.keptOriginal ? entry.originalWidth : entry.width;
    const int height = entry.keptOriginal ? entry.originalHeight : entry.height;
    return inputBytes >= ImageSendPrep::kBackgroundBytes
           || qint64(width) * height
                  >= AttachmentQueueModel::kBackgroundEditPixels;
}

QVariantMap variantCountsFor(const QString &path, const QByteArray &bytes,
                             qint64 originalBytes,
                             const SourceFingerprint &expected)
{
    QVariantMap out{{QStringLiteral("available"), false}};
    QByteArray input = bytes;
    if (!readValidatedSource(path, expected, &input))
        return {{QStringLiteral("available"), false},
                {QStringLiteral("error"), AttachmentQueueModel::tr(
                    "The attachment changed before the smaller copy was ready.")}};
    const VariantSource source = variantSourceImage(QString(), input);
    if (source.animated)
        return {{QStringLiteral("available"), false},
                {QStringLiteral("error"), AttachmentQueueModel::tr(
                    "Animated images are sent at their original size.")}};
    if (source.image.isNull())
        return {{QStringLiteral("available"), false},
                {QStringLiteral("error"), AttachmentQueueModel::tr(
                    "This image has no smaller send sizes.")}};
    for (const auto &spec : kSizeVariantSpecs) {
        const VariantEncode enc = encodeSizeVariant(source.image, spec);
        if (!enc.ok)
            continue;
        out.insert(QString::fromLatin1(spec.key),
                   QVariantMap{
                       { QStringLiteral("bytes"), enc.bytes.size() },
                       { QStringLiteral("label"),
                         AttachmentQueueModel::humanSize(enc.bytes.size()) },
                       { QStringLiteral("width"), enc.size.width() },
                       { QStringLiteral("height"), enc.size.height() },
                       { QStringLiteral("over"),
                         enc.bytes.size() >= originalBytes },
                   });
    }
    out.insert(QStringLiteral("available"), true);
    out.insert(QStringLiteral("originalBytes"), originalBytes);
    out.insert(QStringLiteral("originalLabel"),
               AttachmentQueueModel::humanSize(originalBytes));
    return out;
}

QVariantMap buildSizeVariant(const QString &path, const QByteArray &bytes,
                             const SizeVariantSpec &spec, qint64 originalBytes,
                             const QString &workDir, const QString &base,
                             const SourceFingerprint &expected)
{
    const auto fail = [](const QString &reason) {
        return QVariantMap{{QStringLiteral("error"), reason}};
    };
    QByteArray input = bytes;
    if (!readValidatedSource(path, expected, &input))
        return fail(AttachmentQueueModel::tr(
            "The attachment changed before the smaller copy was ready."));
    const VariantSource source = variantSourceImage(QString(), input);
    if (source.animated)
        return fail(AttachmentQueueModel::tr(
            "Animated images are sent at their original size."));
    if (source.image.isNull())
        return fail(AttachmentQueueModel::tr(
            "The resized copy could not be prepared."));
    const VariantEncode enc = encodeSizeVariant(source.image, spec);
    if (!enc.ok)
        return fail(AttachmentQueueModel::tr(
            "The resized copy could not be prepared."));
    if (enc.bytes.size() >= originalBytes)
        return fail(AttachmentQueueModel::tr(
            "The copy is not smaller than the original."));
    const QString name = base
        + (enc.alpha ? QStringLiteral(".png") : QStringLiteral(".jpg"));
    const QString target = QDir(workDir).filePath(name);
    if (!QDir().mkdir(workDir))
        return fail(AttachmentQueueModel::tr(
            "The resized copy could not be saved."));
    lightning::scratch::ScratchFile file(target);
    if (!file.open() || file.write(enc.bytes) != enc.bytes.size()
        || !file.commit()) {
        file.cancelWriting();
        QDir().rmdir(workDir);
        return fail(AttachmentQueueModel::tr(
            "The resized copy could not be saved."));
    }
    return {{QStringLiteral("path"), target},
            {QStringLiteral("fileName"), name},
            {QStringLiteral("width"), enc.size.width()},
            {QStringLiteral("height"), enc.size.height()},
            {QStringLiteral("alpha"), enc.alpha},
            {QStringLiteral("bytes"), enc.bytes.size()}};
}

// A bounded in-memory preview: the reviewed image for Original, or the image
// re-encoded at the chosen quality for a variant. Never written to scratch.
QVariantMap buildVariantPreview(const QString &path, const QByteArray &bytes,
                                const QString &variant, int originalWidth,
                                int originalHeight,
                                const SourceFingerprint &expected)
{
    QByteArray input = bytes;
    if (!readValidatedSource(path, expected, &input))
        return {{QStringLiteral("error"), AttachmentQueueModel::tr(
            "The attachment changed before the smaller copy was ready.")}};
    const VariantSource source = variantSourceImage(QString(), input);
    if (source.animated)
        return {{QStringLiteral("error"), AttachmentQueueModel::tr(
            "Animated images are sent at their original size.")}};
    if (source.image.isNull())
        return {{QStringLiteral("error"), AttachmentQueueModel::tr(
            "This image has no smaller send sizes.")}};
    QImage target = source.image;
    QSize dimensions = source.image.size();
    qint64 encodedBytes = input.size();
    if (variant != QLatin1String("original")) {
        const SizeVariantSpec *spec = nullptr;
        for (const auto &candidate : kSizeVariantSpecs) {
            if (variant == QLatin1String(candidate.key)) {
                spec = &candidate;
                break;
            }
        }
        if (!spec)
            return {{QStringLiteral("error"), AttachmentQueueModel::tr(
                "That size choice is not available.")}};
        if (qMax(target.width(), target.height()) > spec->maxEdge)
            target = target.scaled(spec->maxEdge, spec->maxEdge,
                                   Qt::KeepAspectRatio,
                                   Qt::SmoothTransformation);
        dimensions = target.size();
        QByteArray encoded;
        QBuffer buffer(&encoded);
        buffer.open(QIODevice::WriteOnly);
        QImageWriter writer(&buffer,
                            target.hasAlphaChannel() ? "png" : "jpeg");
        if (!target.hasAlphaChannel())
            writer.setQuality(spec->quality);
        if (!writer.write(target))
            return {{QStringLiteral("error"), AttachmentQueueModel::tr(
                "The resized copy could not be prepared.")}};
        encodedBytes = encoded.size();
        const QImage reflected = QImage::fromData(encoded);
        if (!reflected.isNull())
            target = reflected;
    } else {
        dimensions = QSize(originalWidth, originalHeight);
    }
    if (qMax(target.width(), target.height()) > 256)
        target = target.scaled(256, 256, Qt::KeepAspectRatio,
                               Qt::SmoothTransformation);
    QByteArray thumb;
    QBuffer thumbBuffer(&thumb);
    thumbBuffer.open(QIODevice::WriteOnly);
    QImageWriter thumbWriter(&thumbBuffer,
                             target.hasAlphaChannel() ? "png" : "jpeg");
    if (!target.hasAlphaChannel())
        thumbWriter.setQuality(70);
    if (!thumbWriter.write(target))
        return {{QStringLiteral("error"), AttachmentQueueModel::tr(
            "The resized copy could not be prepared.")}};
    return {
        { QStringLiteral("image"),
          QStringLiteral("data:image/%1;base64,%2")
              .arg(target.hasAlphaChannel() ? QStringLiteral("png")
                                            : QStringLiteral("jpeg"),
                   QString::fromLatin1(thumb.toBase64())) },
        { QStringLiteral("width"), dimensions.width() },
        { QStringLiteral("height"), dimensions.height() },
        { QStringLiteral("bytes"), encodedBytes },
    };
}
}

QVariantMap AttachmentQueueModel::sizeVariants(int row)
{
    QVariantMap unavailable{{QStringLiteral("available"), false}};
    if (row < 0 || row >= m_entries.size())
        return unavailable;
    Entry &entry = m_entries[row];
    if (!entry.isImage || entry.isSvg || entry.posterPending
        || entry.state == QLatin1String("dispatching"))
        return unavailable;
    const quint64 attachmentId = entry.attachmentId;
    const QString rendition = variantRenditionSignature(entry);
    const auto identified = [&](QVariantMap map) {
        map.insert(QStringLiteral("attachmentId"),
                   QVariant::fromValue(attachmentId));
        map.insert(QStringLiteral("rendition"), rendition);
        map.insert(QStringLiteral("originalWidth"),
                   entry.keptOriginal ? entry.originalWidth : entry.width);
        map.insert(QStringLiteral("originalHeight"),
                   entry.keptOriginal ? entry.originalHeight : entry.height);
        return map;
    };
    if (entry.animated)
        return identified({{QStringLiteral("available"), false},
                           {QStringLiteral("error"), tr(
                               "Animated images are sent at their original size.")}});
    if (variantSourceChanged(entry))
        return identified({{QStringLiteral("available"), false},
                           {QStringLiteral("error"), tr(
                               "The attachment changed before the smaller copy was ready.")}});
    const QString sourcePath = variantSourcePath(entry);
    const qint64 inputBytes = sourcePath.isEmpty()
        ? entry.data.size() : QFileInfo(sourcePath).size();
    if (inputBytes <= 0 || inputBytes > (qint64(64) << 20))
        return identified(unavailable);
    const SourceFingerprint expected = fingerprintForPath(sourcePath);
    const qint64 originalBytes = entry.keptOriginal
        ? entry.originalSizeBytes : entry.sizeBytes;
    if (!variantNeedsBackground(entry, inputBytes)) {
        stalltrace::noteGuiWork("image-variants", inputBytes);
        return identified(variantCountsFor(sourcePath, entry.data, originalBytes,
                                           expected));
    }
    const int request = m_nextEditRequest++;
    entry.variantRequest = request;
    const QByteArray data = entry.data;
    QPointer<AttachmentQueueModel> self(this);
    QThreadPool::globalInstance()->start([self, request, sourcePath, data,
                                          originalBytes, expected,
                                          attachmentId, rendition] {
        const QVariantMap variants = variantCountsFor(
            sourcePath, data, originalBytes, expected);
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [self, request, variants, attachmentId, rendition] {
                if (self)
                    self->finishSizeVariants(request, attachmentId, rendition,
                                             variants);
            },
            Qt::QueuedConnection);
    });
    return identified({{QStringLiteral("pending"), true},
                       {QStringLiteral("request"), request}});
}

void AttachmentQueueModel::finishSizeVariants(int request, quint64 attachmentId,
                                              const QString &rendition,
                                              const QVariantMap &variants)
{
    for (Entry &entry : m_entries) {
        if (entry.variantRequest != request)
            continue;
        entry.variantRequest = 0;
        // The result belongs to the attachment and rendition it was counted
        // from, even if the tray moved rows while the worker ran.
        if (entry.attachmentId != attachmentId
            || variantRenditionSignature(entry) != rendition)
            return;
        QVariantMap identified = variants;
        identified.insert(QStringLiteral("attachmentId"),
                          QVariant::fromValue(attachmentId));
        identified.insert(QStringLiteral("rendition"), rendition);
        identified.insert(QStringLiteral("originalWidth"),
                          entry.keptOriginal ? entry.originalWidth : entry.width);
        identified.insert(QStringLiteral("originalHeight"),
                          entry.keptOriginal ? entry.originalHeight : entry.height);
        Q_EMIT sizeVariantsReady(request, identified);
        return;
    }
}

QString AttachmentQueueModel::adoptVariantRendition(Entry &entry,
                                                      const QString &path,
                                                      const QString &fileName,
                                                      const QSize &size,
                                                      bool alpha, qint64 bytes)
{
    // Capture first: an uncaptured rendition fails the choice instead.
    QString category;
    const QString capturedId = m_artifacts->beginFromFileNow(
        path, alpha ? QStringLiteral("image/png")
                    : QStringLiteral("image/jpeg"),
        fileName, &category);
    if (capturedId.isEmpty()) {
        const QString message = tr(
            "This attachment could not be prepared for sending. "
            "Retry or remove it.");
        entry.state = QStringLiteral("failed");
        entry.error = message;
        entry.retryable = true;
        entry.sendRequested = false;
        return message;
    }
    dropStrip(entry);
    entry.inspection = 0;
    entry.reviewedMode.clear();
    entry.reviewedData.clear();
    entry.reviewedFolder.reset();
    entry.reviewedPath.clear();
    const bool hadKeptOriginal = entry.keptOriginal;
    if (!entry.keptOriginal) {
        entry.keptOriginal = true;
        entry.preVariantArtifactId = entry.artifactId;
        entry.preVariantArtifactRevision = entry.artifactRevision;
        entry.preVariantArtifactPath = entry.artifactPath;
        entry.preVariantSourceChangedBeforeCapture =
            entry.sourceChangedBeforeCapture;
        entry.preVariantPath = entry.localPath;
        entry.preVariantConverted = entry.converted;
        entry.originalFileName = entry.fileName;
        entry.originalMime = entry.mime;
        entry.originalSizeBytes = entry.sizeBytes;
        entry.originalWidth = entry.width;
        entry.originalHeight = entry.height;
    }
    // Only a rendition this feature made is dropped; the undo target stays.
    if (entry.converted && entry.localPath != entry.preVariantPath)
        removeOwnedRendition(entry.localPath);
    entry.localPath = path;
    entry.converted = true;
    entry.animated = false;
    entry.mime = alpha ? QStringLiteral("image/png")
                       : QStringLiteral("image/jpeg");
    entry.fileName = fileName;
    entry.sizeBytes = bytes;
    entry.width = size.width();
    entry.height = size.height();
    entry.state = QStringLiteral("queued");
    entry.error.clear();
    entry.retryable = true;
    // The rendition snapshot goes live; a superseded one is released, the kept original's stays.
    if (hadKeptOriginal && !entry.artifactId.isEmpty()
        && entry.artifactId != entry.preVariantArtifactId)
        m_artifacts->release(entry.artifactId);
    entry.artifactId = capturedId;
    entry.artifactRevision = 1;
    entry.artifactPath = m_artifacts->pathFor(capturedId, 1);
    entry.artifactPending = false;
    entry.sourceChangedBeforeCapture = false;
    // A send already requested keeps going; a size choice must not cancel it.
    return {};
}

bool AttachmentQueueModel::restorePreVariant(Entry &entry)
{
    if (!entry.keptOriginal)
        return false;
    const QString target = entry.preVariantPath;
    if (!target.isEmpty() && !QFileInfo::exists(target))
        return false;
    dropStrip(entry);
    entry.inspection = 0;
    entry.reviewedMode.clear();
    entry.reviewedData.clear();
    entry.reviewedFolder.reset();
    entry.reviewedPath.clear();
    if (entry.converted && entry.localPath != target)
        removeOwnedRendition(entry.localPath);
    entry.localPath = target;
    entry.converted = entry.preVariantConverted;
    entry.animated = false;
    entry.fileName = entry.originalFileName;
    entry.mime = entry.originalMime;
    entry.sizeBytes = entry.originalSizeBytes;
    entry.width = entry.originalWidth;
    entry.height = entry.originalHeight;
    if (m_artifacts && !entry.artifactId.isEmpty()
        && entry.artifactId != entry.preVariantArtifactId)
        m_artifacts->release(entry.artifactId);
    entry.artifactId = entry.preVariantArtifactId;
    entry.artifactRevision = entry.preVariantArtifactRevision;
    entry.artifactPath = entry.preVariantArtifactPath;
    entry.sourceChangedBeforeCapture =
        entry.preVariantSourceChangedBeforeCapture;
    entry.preVariantArtifactId.clear();
    entry.preVariantArtifactRevision = 0;
    entry.preVariantArtifactPath.clear();
    entry.preVariantSourceChangedBeforeCapture = false;
    entry.artifactPending = false;
    entry.keptOriginal = false;
    entry.preVariantPath.clear();
    entry.preVariantConverted = false;
    entry.state = QStringLiteral("queued");
    entry.error.clear();
    entry.retryable = true;
    return true;
}

void AttachmentQueueModel::finishSizeVariantApply(
    int request, const QString &tag, const QVariantMap &result,
    quint64 expectedId, const QString &expectedRendition,
    const QString &expectedPath, qint64 expectedBytes)
{
    int row = -1;
    Entry *found = entryForTag(tag, &row);
    const QString path = result.value(QStringLiteral("path")).toString();
    // Removed, reordered out, superseded by a newer choice or finished after
    // the entry was parked under another tag: nothing owns this rendition.
    if (!found || found->variantApplyRequest != request) {
        removeOwnedRendition(path);
        return;
    }
    Entry &entry = *found;
    entry.variantApplyRequest = 0;
    entry.variantTag.clear();
    const QString error = result.value(QStringLiteral("error")).toString();
    const auto settleWithError = [&](const QString &message) {
        // A queued Send must not fall back to the larger copy the user chose
        // against: fail it with the reason instead.
        if (entry.sendRequested) {
            entry.state = QStringLiteral("failed");
            entry.error = message;
            entry.sendRequested = false;
            entry.retryable = true;
            notifyPrepared(row);
        }
        Q_EMIT sizeVariantApplied(request, message);
    };
    if (!error.isEmpty()) {
        settleWithError(error);
        return;
    }
    if (entry.attachmentId != expectedId
        || entry.localPath != expectedPath
        || entry.sizeBytes != expectedBytes
        || variantRenditionSignature(entry) != expectedRendition
        || entry.state == QLatin1String("dispatching") || entry.posterPending) {
        removeOwnedRendition(path);
        settleWithError(tr(
            "The attachment changed before the smaller copy was ready."));
        return;
    }
    if (exceedsUploadLimit(result.value(QStringLiteral("bytes")).toLongLong())) {
        removeOwnedRendition(path);
        settleWithError(uploadLimitMessage());
        return;
    }
    const QString adoptError = adoptVariantRendition(
        entry, path,
        result.value(QStringLiteral("fileName")).toString(),
        QSize(result.value(QStringLiteral("width")).toInt(),
              result.value(QStringLiteral("height")).toInt()),
        result.value(QStringLiteral("alpha")).toBool(),
        result.value(QStringLiteral("bytes")).toLongLong());
    if (!adoptError.isEmpty()) {
        notifyPrepared(row);
        settleWithError(adoptError);
        return;
    }
    Q_EMIT sizeVariantApplied(request, QString());
    // An outstanding Send waits for the chosen bytes; resume its pump now.
    if (entry.sendRequested)
        notifyPrepared(row);
    else if (row >= 0)
        updateEntry(row);
}

QVariantMap AttachmentQueueModel::applySizeVariantById(quint64 attachmentId,
                                                       const QString &variant,
                                                       const QString &rendition)
{
    int row = -1;
    for (int i = 0; i < m_entries.size(); ++i) {
        if (m_entries.at(i).attachmentId == attachmentId) {
            row = i;
            break;
        }
    }
    if (row < 0)
        return {{QStringLiteral("error"),
                 tr("The attachment is no longer available.")}};
    if (!rendition.isEmpty()
        && variantRenditionSignature(m_entries.at(row)) != rendition)
        return {{QStringLiteral("error"),
                 tr("The attachment changed before the smaller copy was ready.")}};
    return applySizeVariant(row, variant);
}

QVariantMap AttachmentQueueModel::applySizeVariant(int row,
                                                   const QString &variant)
{
    if (row < 0 || row >= m_entries.size())
        return {{QStringLiteral("error"),
                 tr("The attachment is no longer available.")}};
    Entry &entry = m_entries[row];
    if (entry.state == QLatin1String("dispatching") || entry.posterPending)
        return {{QStringLiteral("error"),
                 tr("This image cannot be prepared yet.")}};
    if (variant == QLatin1String("original")) {
        const bool wasPending = entry.variantApplyRequest != 0;
        entry.variantApplyRequest = 0;
        entry.variantTag.clear();
        if (entry.keptOriginal && !restorePreVariant(entry)) {
            // The copy the user chose to keep is gone; a queued Send must not
            // fall back to the rendition it asked to discard.
            const QString message =
                tr("The original file is no longer available.");
            if (entry.sendRequested) {
                entry.state = QStringLiteral("failed");
                entry.error = message;
                entry.sendRequested = false;
                entry.retryable = true;
                notifyPrepared(row);
            } else {
                updateEntry(row);
            }
            return {{QStringLiteral("error"), message}};
        }
        updateEntry(row);
        // Selecting Original settles a preparing choice: resume the Send on
        // the explicitly chosen source so later queued rows can progress.
        if (wasPending && entry.sendRequested)
            notifyPrepared(row);
        return {};
    }
    const SizeVariantSpec *spec = nullptr;
    for (const auto &candidate : kSizeVariantSpecs) {
        if (variant == QLatin1String(candidate.key)) {
            spec = &candidate;
            break;
        }
    }
    if (!spec)
        return {{QStringLiteral("error"),
                 tr("That size choice is not available.")}};
    if (variantSourceChanged(entry))
        return {{QStringLiteral("error"),
                 tr("The attachment changed before the smaller copy was ready.")}};
    const QString sourcePath = variantSourcePath(entry);
    const QByteArray data = sourcePath.isEmpty() ? entry.data : QByteArray();
    const qint64 inputBytes = sourcePath.isEmpty()
        ? data.size() : QFileInfo(sourcePath).size();
    if (inputBytes <= 0 || inputBytes > (qint64(64) << 20))
        return {{QStringLiteral("error"),
                 tr("The resized copy could not be prepared.")}};
    const qint64 originalBytes = entry.keptOriginal
        ? entry.originalSizeBytes : entry.sizeBytes;
    const SourceFingerprint expected = fingerprintForPath(sourcePath);
    const quint64 expectedId = entry.attachmentId;
    const QString expectedRendition = variantRenditionSignature(entry);
    QString base = QFileInfo(entry.fileName).completeBaseName();
    if (base.isEmpty())
        base = QStringLiteral("image");
    const QString dir = convertedDirectory();
    if (dir.isEmpty())
        return {{QStringLiteral("error"),
                 tr("The resized copy could not be saved.")}};
    const QString workDir = QDir(dir).filePath(
        QStringLiteral("edit-%1").arg(m_nextPosterTag++));
    if (!variantNeedsBackground(entry, inputBytes)) {
        stalltrace::noteGuiWork("image-variant-apply", inputBytes);
        const QVariantMap result =
            buildSizeVariant(sourcePath, data, *spec, originalBytes, workDir,
                             base, expected);
        const QString error = result.value(QStringLiteral("error")).toString();
        if (!error.isEmpty())
            return {{QStringLiteral("error"), error}};
        if (exceedsUploadLimit(
                result.value(QStringLiteral("bytes")).toLongLong())) {
            removeOwnedRendition(result.value(QStringLiteral("path")).toString());
            return {{QStringLiteral("error"), uploadLimitMessage()}};
        }
        const QString adoptError = adoptVariantRendition(
            entry,
            result.value(QStringLiteral("path")).toString(),
            result.value(QStringLiteral("fileName")).toString(),
            QSize(result.value(QStringLiteral("width")).toInt(),
                  result.value(QStringLiteral("height")).toInt()),
            result.value(QStringLiteral("alpha")).toBool(),
            result.value(QStringLiteral("bytes")).toLongLong());
        updateEntry(row);
        if (!adoptError.isEmpty())
            return {{QStringLiteral("error"), adoptError}};
        return {};
    }
    const int request = m_nextEditRequest++;
    entry.variantApplyRequest = request;
    entry.variantTag = QStringLiteral("variant:%1").arg(m_nextPosterTag++);
    const QString expectedPath = entry.localPath;
    const qint64 expectedBytes = entry.sizeBytes;
    const QString tag = entry.variantTag;
    QPointer<AttachmentQueueModel> self(this);
    QThreadPool::globalInstance()->start(
        [self, request, tag, spec = *spec, sourcePath, data, originalBytes,
         workDir, base, expected, expectedId, expectedRendition, expectedPath,
         expectedBytes] {
            const QVariantMap result = buildSizeVariant(
                sourcePath, data, spec, originalBytes, workDir, base, expected);
            QMetaObject::invokeMethod(
                QCoreApplication::instance(),
                [self, request, tag, result, expectedId, expectedRendition,
                 expectedPath, expectedBytes] {
                    if (self) {
                        self->finishSizeVariantApply(
                            request, tag, result, expectedId,
                            expectedRendition, expectedPath, expectedBytes);
                    } else {
                        removeOwnedRendition(
                            result.value(QStringLiteral("path")).toString());
                    }
                },
                Qt::QueuedConnection);
        });
    return {{QStringLiteral("pending"), true},
            {QStringLiteral("request"), request}};
}

QVariantMap AttachmentQueueModel::previewSizeVariant(int row,
                                                      const QString &variant)
{
    if (row < 0 || row >= m_entries.size())
        return {{QStringLiteral("error"),
                 tr("The attachment is no longer available.")}};
    Entry &entry = m_entries[row];
    if (!entry.isImage || entry.isSvg || entry.posterPending
        || entry.state == QLatin1String("dispatching"))
        return {{QStringLiteral("error"),
                 tr("This image cannot be prepared yet.")}};
    const bool original = variant == QLatin1String("original");
    if (!original) {
        bool known = false;
        for (const auto &candidate : kSizeVariantSpecs)
            known = known || variant == QLatin1String(candidate.key);
        if (!known)
            return {{QStringLiteral("error"),
                     tr("That size choice is not available.")}};
    }
    if (entry.animated)
        return {{QStringLiteral("error"), tr(
            "Animated images are sent at their original size.")}};
    if (variantSourceChanged(entry))
        return {{QStringLiteral("error"), tr(
            "The attachment changed before the smaller copy was ready.")}};
    const QString sourcePath = variantSourcePath(entry);
    const QByteArray data = sourcePath.isEmpty() ? entry.data : QByteArray();
    const qint64 inputBytes = sourcePath.isEmpty()
        ? data.size() : QFileInfo(sourcePath).size();
    if (inputBytes <= 0 || inputBytes > (qint64(64) << 20))
        return {{QStringLiteral("error"),
                 tr("The resized copy could not be prepared.")}};
    const quint64 attachmentId = entry.attachmentId;
    const QString rendition = variantRenditionSignature(entry);
    const QString key = original ? QStringLiteral("original") : variant;
    const int originalWidth = entry.keptOriginal ? entry.originalWidth
                                                 : entry.width;
    const int originalHeight = entry.keptOriginal ? entry.originalHeight
                                                  : entry.height;
    const SourceFingerprint expected = fingerprintForPath(sourcePath);
    const auto identified = [&](QVariantMap map) {
        map.insert(QStringLiteral("attachmentId"),
                   QVariant::fromValue(attachmentId));
        map.insert(QStringLiteral("rendition"), rendition);
        map.insert(QStringLiteral("variant"), key);
        return map;
    };
    if (!variantNeedsBackground(entry, inputBytes)) {
        return identified(buildVariantPreview(sourcePath, data, key,
                                              originalWidth, originalHeight,
                                              expected));
    }
    const int request = m_nextEditRequest++;
    QPointer<AttachmentQueueModel> self(this);
    QThreadPool::globalInstance()->start([self, request, sourcePath, data, key,
                                          originalWidth, originalHeight,
                                          expected, attachmentId, rendition] {
        const QVariantMap preview = buildVariantPreview(
            sourcePath, data, key, originalWidth, originalHeight, expected);
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [self, request, preview, attachmentId, rendition, key] {
                if (self)
                    self->finishSizeVariantPreview(request, attachmentId,
                                                   rendition, key, preview);
            },
            Qt::QueuedConnection);
    });
    return identified({{QStringLiteral("pending"), true},
                       {QStringLiteral("request"), request}});
}

void AttachmentQueueModel::finishSizeVariantPreview(
    int request, quint64 attachmentId, const QString &rendition,
    const QString &variant, const QVariantMap &preview)
{
    for (Entry &entry : m_entries) {
        if (entry.attachmentId != attachmentId)
            continue;
        if (variantRenditionSignature(entry) != rendition)
            return;
        QVariantMap identified = preview;
        identified.insert(QStringLiteral("attachmentId"),
                          QVariant::fromValue(attachmentId));
        identified.insert(QStringLiteral("rendition"), rendition);
        identified.insert(QStringLiteral("variant"), variant);
        Q_EMIT sizeVariantPreviewReady(request, identified);
        return;
    }
}

void AttachmentQueueModel::removeAt(int row)
{
    if (row < 0 || row >= m_entries.size())
        return;
    if (m_entries.at(row).state == QLatin1String("dispatching"))
        return;
    releaseStaged(m_entries.at(row));
    beginRemoveRows({}, row, row);
    m_entries.removeAt(row);
    endRemoveRows();
    Q_EMIT countChanged();
}

void AttachmentQueueModel::clearAll()
{
    cancelFolderReview();
    if (m_entries.isEmpty())
        return;
    for (const Entry &entry : m_entries)
        releaseStaged(entry);
    beginResetModel();
    m_entries.clear();
    endResetModel();
    Q_EMIT countChanged();
}

QList<AttachmentQueueModel::Entry> AttachmentQueueModel::takeAll()
{
    cancelFolderReview();
    if (m_entries.isEmpty())
        return {};
    beginResetModel();
    QList<Entry> taken = std::exchange(m_entries, {});
    endResetModel();
    Q_EMIT countChanged();
    return taken;
}

void AttachmentQueueModel::restoreEntries(const QList<Entry> &entries)
{
    if (entries.isEmpty())
        return;
    const int first = m_entries.size();
    beginInsertRows({}, first, first + entries.size() - 1);
    m_entries.append(entries);
    endInsertRows();
    Q_EMIT countChanged();
    // A poster or SVG job that finished while the entry was taken out found no
    // row for its tag, so it is asked again.
    for (int row = first; row < m_entries.size(); ++row) {
        if (m_entries.at(row).posterPending)
            startPosterJob(row);
    }
}

void AttachmentQueueModel::discardEntries(const QList<Entry> &entries)
{
    for (const Entry &entry : entries)
        releaseStaged(entry);
}

bool AttachmentQueueModel::spoilerAllowed(const Entry &entry) const
{
    if (!m_client || !m_client->supportsSpoilerMedia() || entry.isSvg)
        return false;
    return (entry.isImage && entry.mime.startsWith(QLatin1String("image/")))
        || entry.isVideo;
}

void AttachmentQueueModel::setSpoilerAt(int row, bool spoiler)
{
    if (row < 0 || row >= m_entries.size())
        return;
    Entry &entry = m_entries[row];
    if (entry.state == QLatin1String("dispatching")
        || entry.state == QLatin1String("unresolved") || entry.spoiler == spoiler)
        return;
    if (spoiler && !spoilerAllowed(entry))
        return;
    entry.spoiler = spoiler;
    updateEntry(row);
}

QString AttachmentQueueModel::altDescriptionAt(int row) const
{
    if (row < 0 || row >= m_entries.size())
        return {};
    return m_entries.at(row).altDescription;
}

void AttachmentQueueModel::setAltDescriptionAt(int row, const QString &text)
{
    if (row < 0 || row >= m_entries.size())
        return;
    Entry &entry = m_entries[row];
    if (entry.altDescription == text)
        return;
    entry.altDescription = text;
    updateEntry(row);
}

void AttachmentQueueModel::retryAt(int row)
{
    if (row < 0 || row >= m_entries.size())
        return;
    Entry &entry = m_entries[row];
    if (entry.state != QLatin1String("failed"))
        return;
    entry.committed = false;
    if (entry.isSvg) {
        entry.state = QStringLiteral("queued");
        entry.error.clear();
        entry.retryable = true;
        entry.posterPending = true;
        entry.posterTag = QStringLiteral("send:%1").arg(m_nextPosterTag++);
        updateEntry(row);
        startSvgConversion(entry);
        return;
    }
    entry.state = QStringLiteral("queued");
    entry.error.clear();
    entry.retryable = true;
    entry.opId = 0;
    entry.sendRequested = false;
    if (entry.artifactId.isEmpty() || entry.artifactPath.isEmpty())
        startArtifactCapture(row);
    else
        updateEntry(row);
}

void AttachmentQueueModel::updateEntry(int row)
{
    if (row < 0 || row >= m_entries.size())
        return;
    const QModelIndex idx = index(row, 0);
    Q_EMIT dataChanged(idx, idx);
}

int AttachmentQueueModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_entries.size());
}

QVariant AttachmentQueueModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_entries.size())
        return {};
    const Entry &e = m_entries.at(index.row());
    switch (role) {
    case FileNameRole:  return e.fileName;
    case LocalUrlRole:
        return e.localPath.isEmpty() ? QUrl() : QUrl::fromLocalFile(e.localPath);
    case MimeRole:      return e.mime;
    case SizeBytesRole: return e.sizeBytes;
    case SizeLabelRole: return humanSize(e.sizeBytes);
    case IsImageRole:   return e.isImage;
    case PreviewSourceRole: {
        if (!e.isImage && !e.isVideo)
            return QString();
        if (e.isSvg)
            return QString();
        if (!e.artifactPath.isEmpty())
            return QUrl::fromLocalFile(e.artifactPath).toString();
        if (!e.stagedToken.isEmpty())
            return QStringLiteral("image://lightning-staged/") + e.stagedToken;
        return QString();
    }
    case StateRole:     return e.state;
    case ErrorRole:     return e.error;
    case RetryableRole: return e.retryable;
    case SpoilerRole:   return e.spoiler;
    case SpoilerAllowedRole: return spoilerAllowed(e);
    case AttachmentIdRole: return QVariant::fromValue(e.attachmentId);
    case AltDescriptionRole: return e.altDescription;
    default:            return {};
    }
}

QHash<int, QByteArray> AttachmentQueueModel::roleNames() const
{
    return {
        { FileNameRole,  "fileName" },
        { LocalUrlRole,  "localUrl" },
        { MimeRole,      "mime" },
        { SizeBytesRole, "sizeBytes" },
        { SizeLabelRole, "sizeLabel" },
        { IsImageRole,   "isImage" },
        { PreviewSourceRole, "previewSource" },
        { StateRole,     "state" },
        { ErrorRole,     "error" },
        { RetryableRole, "retryable" },
        { SpoilerRole,   "spoiler" },
        { SpoilerAllowedRole, "spoilerAllowed" },
        { AttachmentIdRole, "attachmentId" },
        { AltDescriptionRole, "altDescription" },
    };
}

void AttachmentQueueModel::cancelFolderReview()
{
    if (m_folderCancel)
        m_folderCancel->store(true);
    std::exchange(m_folderPermitRequest, {}).cancel();
    std::exchange(m_archivePermitRequest, {}).cancel();
    m_buildingArchive = false;
    m_folderCancel.reset();
    m_folderReview = {};
}

void AttachmentQueueModel::startFolderScan(
    const QString &path, const std::shared_ptr<std::atomic_bool> &flag,
    std::shared_ptr<lightning::WorkPermits::Permit> permit)
{
    QPointer<AttachmentQueueModel> self(this);
    QThreadPool::globalInstance()->start(
        [self, flag, path, permit = std::move(permit)] {
            auto review = folderarchive::scan(path, *flag);
            QMetaObject::invokeMethod(
                QCoreApplication::instance(),
                [self, flag, review = std::move(review)]() mutable {
                    if (!self || flag->load())
                        return;
                    QVariantList files;
                    for (const auto &file : std::as_const(review.files))
                        files.append(QVariantMap{
                            {QStringLiteral("name"), file.name},
                            {QStringLiteral("bytes"), file.bytes.size()}});
                    self->m_folderReview = std::move(review);
                    Q_EMIT self->folderReviewed(
                        files, self->m_folderReview.omissions,
                        self->m_folderReview.error);
                },
                Qt::QueuedConnection);
        });
}

void AttachmentQueueModel::reviewFolder(const QUrl &folder)
{
    cancelFolderReview();
    auto flag = std::make_shared<std::atomic_bool>(false);
    m_folderCancel = flag;
    const QString path = folder.toLocalFile();
    if (!m_workPermits) {
        startFolderScan(path, flag, {});
        return;
    }
    const quint64 requestId = m_workPermits->request(
        false, [this, flag, path](lightning::WorkPermits::Permit permit) {
            m_folderPermitRequest = {};
            if (!m_folderCancel || m_folderCancel != flag)
                return;
            startFolderScan(path, flag,
                            std::make_shared<lightning::WorkPermits::Permit>(
                                std::move(permit)));
        });
    if (m_workPermits->isQueued(requestId))
        m_folderPermitRequest = {m_workPermits, requestId};
}

void AttachmentQueueModel::createFolderArchive(const QStringList &selected)
{
    if (m_buildingArchive)
        return;
    const QString stale = tr("The folder review is no longer available. Choose the folder again.");
    if (!m_folderCancel || !m_folderReview.error.isEmpty() || selected.isEmpty()) {
        Q_EMIT archiveCreated(stale);
        return;
    }
    const auto flag = m_folderCancel;
    const QSet<QString> wanted(selected.begin(), selected.end());
    QList<lightning::logexport::ZipEntry> entries;
    for (const auto &file : std::as_const(m_folderReview.files)) {
        if (wanted.contains(file.name))
            entries.append({file.name, file.bytes});
    }
    if (entries.size() != wanted.size()) {
        Q_EMIT archiveCreated(stale);
        return;
    }
    const QString name = matrix::presentable_name::withoutFormatCharacters(m_folderReview.fileName);
    m_buildingArchive = true;
    if (!m_workPermits) {
        startArchiveWrite(name, entries, flag, {});
        return;
    }
    const quint64 requestId = m_workPermits->request(
        false, [this, entries, flag, name](lightning::WorkPermits::Permit permit) {
            m_archivePermitRequest = {};
            if (!m_buildingArchive || !m_folderCancel
                || m_folderCancel != flag)
                return;
            startArchiveWrite(
                name, entries, flag,
                std::make_shared<lightning::WorkPermits::Permit>(
                    std::move(permit)));
        });
    if (m_workPermits->isQueued(requestId))
        m_archivePermitRequest = {m_workPermits, requestId};
}

void AttachmentQueueModel::startArchiveWrite(
    const QString &name,
    const QList<lightning::logexport::ZipEntry> &entries,
    const std::shared_ptr<std::atomic_bool> &flag,
    std::shared_ptr<lightning::WorkPermits::Permit> permit)
{
    QPointer<AttachmentQueueModel> self(this);
    QThreadPool::globalInstance()->start(
        [self, flag, entries, name, permit = std::move(permit)] {
            if (flag->load())
                return;
            QByteArray zip = lightning::logexport::writeZip(entries, {});
            QMetaObject::invokeMethod(
                QCoreApplication::instance(),
                [self, flag, zip, name] {
                    if (!self || flag->load())
                        return;
                    self->m_buildingArchive = false;
                    if (self->exceedsUploadLimit(zip.size())) {
                        Q_EMIT self->archiveCreated(
                            self->uploadLimitMessage());
                        return;
                    }
                    self->cancelFolderReview();
                    Entry entry;
                    entry.attachmentId = self->m_nextAttachmentId++;
                    entry.fileName = name;
                    entry.mime = QStringLiteral("application/zip");
                    entry.data = zip;
                    entry.sizeBytes = zip.size();
                    const int row = self->rowCount();
                    self->beginInsertRows({}, row, row);
                    self->m_entries.append(entry);
                    self->endInsertRows();
                    Q_EMIT self->countChanged();
                    self->startArtifactCapture(row, bool(self->m_workPermits));
                    Q_EMIT self->archiveCreated(QString());
                },
                Qt::QueuedConnection);
        });
}

quint64 AttachmentQueueModel::inspectPhoto(int row, const QString &mode)
{
    if (row < 0 || row >= rowCount())
        return 0;
    Entry &entry = m_entries[row];
    if (!entry.isImage || entry.isSvg || entry.posterPending
        || entry.artifactPending || entry.sendRequested
        || entry.state == QLatin1String("dispatching")
        || entry.state == QLatin1String("unresolved"))
        return 0;
    const quint64 request = m_nextPosterTag++;
    entry.inspection = request;
    const QString sourcePath = preparedSourcePath(entry);
    entry.inspectionSourceId = entry.artifactId;
    entry.inspectionSourceRevision = entry.artifactRevision;
    const QString root = sourcePath.isEmpty() ? QString() : convertedDirectory();
    QPointer<AttachmentQueueModel> self(this);
    QThreadPool::globalInstance()->start([self, request, mode, root, path = sourcePath,
                                          source = entry.data,
                                          fileName = entry.fileName] {
        constexpr qint64 limit = 16 * 1024 * 1024;
        QVariantMap summary;
        QByteArray bytes = source;
        QByteArray prepared;
        QString copyPath;
        std::shared_ptr<QTemporaryDir> folder;
        if (!path.isEmpty()) {
            QFile file(path);
            if (file.open(QIODevice::ReadOnly) && file.size() <= limit) {
                bytes = file.read(limit + 1);
                if (file.error() != QFileDevice::NoError)
                    bytes.clear();
            }
        }
        if (bytes.isEmpty() || bytes.size() > limit) {
            summary.insert(QStringLiteral("error"), tr("Inspection requires a readable photo of 16 MiB or less."));
        } else {
            // The room receives the entry's name; the staged copy may differ.
            const QString visibleName = fileName.isEmpty()
                ? QFileInfo(path).fileName() : fileName;
            if (!visibleName.isEmpty())
                summary.insert(QStringLiteral("filename"), visibleName);
            const auto result = imagemeta::strip(bytes, imagemeta::modeFromString(mode));
            if (result.status == imagemeta::Status::Failed) {
                summary.insert(QStringLiteral("error"), tr("This photo cannot be sent with the selected metadata policy."));
            } else {
                prepared = result.bytes;
                const auto before = imagemeta::inspectExif(bytes);
                const auto after = imagemeta::inspectExif(prepared);
                const auto state = [&](bool previous, bool remaining) {
                    if (!before.known || !after.known)
                        return tr("Unknown");
                    if (remaining)
                        return tr("Retained");
                    return previous ? tr("Removed") : tr("Unknown");
                };
                summary.insert(QStringLiteral("location"), state(before.location, after.location));
                summary.insert(QStringLiteral("timestamp"), state(before.timestamp, after.timestamp));
                summary.insert(QStringLiteral("device"), state(before.device, after.device));
                summary.insert(QStringLiteral("orientation"), state(before.orientation, after.orientation));
                if (!path.isEmpty()) {
                    if (!root.isEmpty())
                        folder = std::make_shared<QTemporaryDir>(root + QStringLiteral("/review-XXXXXX"));
                    if (folder && folder->isValid())
                        copyPath = folder->filePath(QFileInfo(path).fileName());
                    QFile copy(copyPath);
                    if (copyPath.isEmpty() || !copy.open(QIODevice::WriteOnly)
                        || copy.write(prepared) != prepared.size() || !copy.flush())
                        summary.insert(QStringLiteral("error"), tr("The reviewed copy could not be prepared."));
                }
            }
        }
        QMetaObject::invokeMethod(QCoreApplication::instance(), [self, request, mode, summary, folder,
                                  copyPath, data = path.isEmpty() ? prepared : QByteArray()] {
            if (!self)
                return;
            for (auto &entry : self->m_entries) {
                if (entry.inspection != request || entry.sendRequested
                    || entry.artifactPending
                    || entry.inspectionSourceId != entry.artifactId
                    || entry.inspectionSourceRevision != entry.artifactRevision
                    || entry.state == QLatin1String("dispatching")
                    || entry.state == QLatin1String("unresolved"))
                    continue;
                if (!summary.contains(QStringLiteral("error"))) {
                    entry.reviewedMode = mode;
                    entry.reviewedData = data;
                    entry.reviewedFolder = folder;
                    entry.reviewedPath = copyPath;
                    ++entry.preparedRevision;
                }
                Q_EMIT self->photoInspected(request, summary);
                return;
            }
            Q_EMIT self->photoInspected(request, QVariantMap{{QStringLiteral("error"),
                tr("This attachment changed before inspection finished.")}});
        }, Qt::QueuedConnection);
    });
    return request;
}
