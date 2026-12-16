
#include "app/GuiStallTracer.h"
#include "app/LogExport.h"
#include "matrix/MatrixClient.h"
#include "media/AttachmentArtifact.h"
#include "media/ImageFormatSupport.h"
#include "media/ImageMetadata.h"
#include "media/ImageSendPrep.h"
#include "media/StagedImageStore.h"
#include "media/SvgRasterJob.h"
#include "models/MessageComposer.h"
#include "storage/PortableMode.h"

#include <QBuffer>
#include <QDir>
#include <QDirIterator>
#include <QImage>
#include <QImageReader>
#include <QMimeData>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QtTest/QtTest>

#include <memory>
#include <tuple>
#include <thread>

#ifdef Q_OS_UNIX
#include <csignal>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

class FakeClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;
    using MatrixClient::takeAttachmentSources;

    quint64 nextOp = 1;
    quint64 lastOpId = 0;
    int fileSends = 0;
    int byteSends = 0;
    QString lastMime;
    QString lastFilename;
    qint64 serverLimit = 0;
    bool rejectSends = false;
    bool capturePathBytes = false;
    bool rejectUnreadablePaths = false;
    bool deferredRead = false;
    QString deferredPath;
    quint64 generation = 0;
    QByteArray lastPathBytes;
    QByteArray handedBytes;
    int handoffs = 0;

    quint64 sessionGeneration() const override { return generation; }

    bool readDeferred()
    {
        QFile file(deferredPath);
        if (!file.open(QIODevice::ReadOnly))
            return false;
        lastPathBytes = file.readAll();
        recordBytes(lastPathBytes);
        return true;
    }

    void recordBytes(const QByteArray &bytes)
    {
        if (!capturePathBytes)
            return;
        handedBytes = bytes;
        ++handoffs;
    }
    QByteArray payload() const { return handedBytes; }

    // The real backend reopens a path at dispatch; capture what it would read.
    bool readPath(const QString &path)
    {
        if (!capturePathBytes)
            return true;
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            lastPathBytes.clear();
            return false;
        }
        lastPathBytes = file.readAll();
        recordBytes(lastPathBytes);
        return !lastPathBytes.isEmpty();
    }

    void login(const QString &, const QString &, const QString &) override {}
    void logout() override { Q_EMIT loggedOut(); }
    bool restoreSession() override { return false; }
    bool isLoggedIn() const override { return true; }
    QString userId = QStringLiteral("@me:example.org");
    QString currentUserId() const override { return userId; }
    QString homeserverUrl() const override { return {}; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QList<TimelineEvent> timeline(const QString &) const override { return {}; }
    QString displayNameFor(const QString &, const QString &id) const override { return id; }
    QString avatarMxcFor(const QString &, const QString &) const override { return {}; }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override { return {}; }
    void sendTextMessage(const QString &, const QString &) override {}
    void sendReply(const QString &, const QString &, const QString &) override {}
    void editMessage(const QString &, const QString &, const QString &) override {}
    void redactEvent(const QString &, const QString &, const QString &) override {}
    void toggleReaction(const QString &, const QString &, const QString &) override {}
    void sendTyping(const QString &, bool, int) override {}
    void sendReadReceipt(const QString &, const QString &) override {}
    void sendImage(const QString &, const QString &) override {}
    void sendFile(const QString &, const QString &) override {}
    void loadOlderMessages(const QString &) override {}
    bool canPaginate(const QString &) const override { return false; }
    bool paginating(const QString &) const override { return false; }

    bool supportsAttachmentSend() const override { return true; }
    qint64 maxUploadSize() const override { return serverLimit; }
    QString lastFilePath;
    QStringList sent;
    int lastFileWidth = 0;
    int lastFileHeight = 0;
    quint64 sendAttachment(const QString &room, const QString &path,
                           const QString &filename, const QString &mime,
                           const QString &caption,
                           int width, int height, bool, qint64 durationMs,
                           const QString &replyTo) override
    {
        if (rejectSends)
            return 0;
        if (deferredRead) {
            ++fileSends;
            sent << room + QLatin1Char('|') + path;
            deferredPath = path;
            lastFilePath = path;
            lastFilename = filename;
            lastMime = mime;
            lastOpId = nextOp++;
            return lastOpId;
        }
        if (!readPath(path) && rejectUnreadablePaths)
            return 0;
        ++fileSends;
        sent << room + QLatin1Char('|') + path;
        lastFilePath = path;
        lastFilename = filename;
        lastFileWidth = width;
        lastFileHeight = height;
        lastReplyTo = replyTo;
        lastCaption = caption;
        lastMime = mime;
        lastDurationMs = durationMs;
        lastOpId = nextOp++;
        return lastOpId;
    }
    QString lastReplyTo;
    QString lastCaption;
    QStringList scheduledCaptions;
    QString lastScheduledName;
    quint64 prepareScheduledMedia(const QString &, const QString &,
                                  const QString &localPath, const QByteArray &,
                                  const QString &filename, const QString &,
                                  const QString &caption, int, int, qint64, bool,
                                  bool, const QByteArray &, int, int,
                                  const QString &) override
    {
        if (!readPath(localPath) && rejectUnreadablePaths)
            return 0;
        scheduledCaptions << caption;
        lastScheduledName = filename;
        return nextOp++;
    }
    int threadFileSends = 0;
    QString lastThreadRoot;
    quint64 sendThreadAttachment(const QString &, const QString &root,
                                 const QString &path, const QString &filename,
                                 const QString &mime, const QString &caption,
                                 int width, int height,
                                 bool, qint64, const QString &replyTo) override
    {
        if (deferredRead)
            deferredPath = path;
        else if (!readPath(path) && rejectUnreadablePaths)
            return 0;
        ++threadFileSends;
        lastThreadRoot = root;
        lastFilePath = path;
        lastFilename = filename;
        lastMime = mime;
        lastCaption = caption;
        lastFileWidth = width;
        lastFileHeight = height;
        lastReplyTo = replyTo;
        lastOpId = nextOp++;
        return lastOpId;
    }
    int videoSends = 0;
    QByteArray lastThumbnail;
    int lastThumbWidth = 0;
    int lastThumbHeight = 0;
    int lastVideoWidth = 0;
    int lastVideoHeight = 0;
    qint64 lastDurationMs = 0;
    quint64 sendVideo(const QString &, const QString &path,
                      const QString &filename, const QString &mime,
                      const QString &, int width, int height,
                      qint64 durationMs, const QByteArray &thumbnail,
                      int thumbnailWidth, int thumbnailHeight,
                      const QString &replyTo) override
    {
        if (rejectSends)
            return 0;
        if (!readPath(path) && rejectUnreadablePaths)
            return 0;
        ++videoSends;
        lastReplyTo = replyTo;
        lastMime = mime;
        lastFilename = filename;
        lastVideoWidth = width;
        lastVideoHeight = height;
        lastDurationMs = durationMs;
        lastThumbnail = thumbnail;
        lastThumbWidth = thumbnailWidth;
        lastThumbHeight = thumbnailHeight;
        lastOpId = nextOp++;
        return lastOpId;
    }
    int imageThumbSends = 0;
    int lastImageWidth = 0;
    int lastImageHeight = 0;
    quint64 sendImageWithThumbnail(const QString &, const QString &,
                                   const QString &mime, const QString &,
                                   int width, int height,
                                   const QByteArray &thumbnail,
                                   int thumbnailWidth,
                                   int thumbnailHeight,
                                   const QString &replyTo) override
    {
        if (rejectSends)
            return 0;
        ++imageThumbSends;
        lastReplyTo = replyTo;
        lastMime = mime;
        lastImageWidth = width;
        lastImageHeight = height;
        lastThumbnail = thumbnail;
        lastThumbWidth = thumbnailWidth;
        lastThumbHeight = thumbnailHeight;
        lastOpId = nextOp++;
        return lastOpId;
    }
    bool supportsRoomScopedAttachmentSend() const override { return true; }
    int roomBytesSends = 0;
    quint64 sendAttachmentBytesToRoom(const QString &, const QByteArray &bytes,
                                      const QString &, const QString &mime,
                                      const QString &caption, int,
                                      int) override
    {
        ++roomBytesSends;
        recordBytes(bytes);
        lastBytes = bytes;
        lastMime = mime;
        lastCaption = caption;
        lastOpId = nextOp++;
        return lastOpId;
    }
    bool captionedBytes = false;
    int captionedByteSends = 0;
    QString lastCaptionedRoot;
    bool supportsCaptionedAttachmentBytes() const { return captionedBytes; }
    quint64 sendCaptionedAttachmentBytes(const QString &, const QString &root,
                                         const QByteArray &bytes, const QString &,
                                         const QString &, const QString &caption,
                                         int, int, const QString &replyTo)
    {
        ++captionedByteSends;
        lastCaptionedRoot = root;
        recordBytes(bytes);
        lastBytes = bytes;
        lastCaption = caption;
        lastReplyTo = replyTo;
        lastOpId = nextOp++;
        return lastOpId;
    }
    QByteArray lastBytes;
    quint64 sendAttachmentBytes(const QString &, const QByteArray &bytes,
                                const QString &filename, const QString &mime,
                                int, int, const QString &replyTo) override
    {
        if (rejectSends)
            return 0;
        ++byteSends;
        recordBytes(bytes);
        lastBytes = bytes;
        lastReplyTo = replyTo;
        lastFilename = filename;
        lastMime = mime;
        lastOpId = nextOp++;
        return lastOpId;
    }
    int voiceSends = 0;
    QString lastVoiceRoom;
    quint64 sendVoiceMessage(const QString &roomId, const QString &,
                             const QString &, qint64,
                             const QList<int> &,
                             const QString &replyTo) override
    {
        if (rejectSends)
            return 0;
        ++voiceSends;
        lastReplyTo = replyTo;
        lastVoiceRoom = roomId;
        lastOpId = nextOp++;
        return lastOpId;
    }
};

QString writeFile(const QTemporaryDir &dir, const QString &name,
                  const QByteArray &content)
{
    const QString path = dir.filePath(name);
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return {};
    file.write(content);
    file.close();
    return path;
}

QByteArray tinyPng()
{
    QByteArray png = QByteArray::fromHex(
        "89504e470d0a1a0a0000000d49484452000000010000000108060000001f15c489"
        "0000000d4944415478da63fcff9fa10e0003030101c9fe92ef0000000049454e44"
        "ae426082");
    return png;
}

QByteArray decodablePng()
{
    QImage image(4, 3, QImage::Format_ARGB32);
    image.fill(QColor(20, 120, 220, 200));
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    return bytes;
}

QByteArray tinyMatroskaHeader()
{
    return QByteArray::fromHex(
               "1a45dfa39f428681014282886d6174726f736b61")
        + QByteArray(64, '\0');
}

QByteArray tinyAsfHeader()
{
    return QByteArray::fromHex("3026b2758e66cf11a6d900aa0062ce6c")
        + QByteArray(64, '\0');
}

QByteArray unknownBrandMp4Header()
{
    return QByteArray::fromHex(
               "000000186674797061766331000000006176633169736f6d")
        + QByteArray(64, '\0');
}

QByteArray tinyMp4Header()
{
    return QByteArray::fromHex(
        "000000206674797069736f6d0000020069736f6d69736f32617663316d703431");
}

QByteArray tinyJpeg()
{
    QImage image(2, 1, QImage::Format_RGB32);
    image.fill(Qt::red);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "JPG", 80);
    return bytes;
}

const QByteArray kGpsMarker(24, '\xAB');

// Revisions before the async variant path answered applySizeVariant() with a
// plain error string; the map form is the current API.
QVariantMap applySizeVariantForTest(AttachmentQueueModel *model, int row,
                                    const QString &variant)
{
    QVariantMap result;
    if (QMetaObject::invokeMethod(model, "applySizeVariant",
                                  Q_RETURN_ARG(QVariantMap, result),
                                  Q_ARG(int, row), Q_ARG(QString, variant)))
        return result;
    QString error;
    QMetaObject::invokeMethod(model, "applySizeVariant",
                              Q_RETURN_ARG(QString, error), Q_ARG(int, row),
                              Q_ARG(QString, variant));
    return {{QStringLiteral("error"), error}};
}

QByteArray gradientJpeg(int width, int height, int quality)
{
    QImage image(width, height, QImage::Format_RGB32);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            image.setPixel(x, y, qRgb(x * 7 % 256, y * 11 % 256,
                                      (x + y) % 256));
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "JPG", quality);
    return bytes;
}

QByteArray jpegWithGps()
{
    QImage image(16, 16, QImage::Format_RGB32);
    image.fill(Qt::darkGreen);
    QByteArray jpeg;
    QBuffer buffer(&jpeg);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "JPG", 85);

    QByteArray t("MM\0*\0\0\0\x08", 8);
    t.append("\0\2", 2);
    t.append("\x01\x12\0\3\0\0\0\1\0\1\0\0", 12);
    t.append("\x88\x25\0\4\0\0\0\1\0\0\0\x26", 12);
    t.append("\0\0\0\0", 4);
    t.append("\0\1", 2);
    t.append("\0\2\0\5\0\0\0\3\0\0\0\x38", 12);
    t.append("\0\0\0\0", 4);
    t.append(kGpsMarker);
    QByteArray payload = QByteArray("Exif\0\0", 6) + t;
    QByteArray segment("\xFF\xE1", 2);
    const quint16 len = quint16(payload.size() + 2);
    segment.append(char(len >> 8));
    segment.append(char(len & 0xFF));
    segment.append(payload);
    jpeg.insert(2, segment);
    return jpeg;
}

// A 64x32 stored JPEG, red 16x16 top-left on blue, carrying EXIF `orientation`.
QByteArray rotatedJpeg(int orientation)
{
    QImage image(64, 32, QImage::Format_RGB32);
    image.fill(Qt::blue);
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 16; ++x)
            image.setPixel(x, y, qRgb(255, 0, 0));
    QByteArray jpeg;
    QBuffer buffer(&jpeg);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "JPG", 95);
    QByteArray tiff("MM\0*\0\0\0\x08\0\1\x01\x12\0\3\0\0\0\1", 18);
    tiff.append(char(0));
    tiff.append(char(orientation));
    tiff.append(QByteArray(6, '\0'));
    const QByteArray payload = QByteArray("Exif\0\0", 6) + tiff;
    QByteArray segment("\xFF\xE1", 2);
    segment.append(char((payload.size() + 2) >> 8));
    segment.append(char((payload.size() + 2) & 0xFF));
    jpeg.insert(2, segment + payload);
    return jpeg;
}

// A camera-sized gradient with an EXIF orientation block, so a size choice has
// to count and render the upright picture.
QByteArray rotatedGradientJpeg(int width, int height, int orientation,
                              int quality)
{
    QImage image(width, height, QImage::Format_RGB32);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            image.setPixel(x, y, qRgb(x * 7 % 256, y * 11 % 256,
                                      (x + y) % 256));
    QByteArray jpeg;
    QBuffer buffer(&jpeg);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "JPG", quality);
    QByteArray tiff("MM\0*\0\0\0\x08\0\1\x01\x12\0\3\0\0\0\1", 18);
    tiff.append(char(0));
    tiff.append(char(orientation));
    tiff.append(QByteArray(6, '\0'));
    const QByteArray payload = QByteArray("Exif\0\0", 6) + tiff;
    QByteArray segment("\xFF\xE1", 2);
    segment.append(char((payload.size() + 2) >> 8));
    segment.append(char((payload.size() + 2) & 0xFF));
    jpeg.insert(2, segment + payload);
    return jpeg;
}

QImage renderedUpright(QByteArray bytes)
{
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::ReadOnly);
    QImageReader reader(&buffer);
    reader.setAutoTransform(true);
    return reader.read();
}

bool isRed(QRgb c) { return qRed(c) > 200 && qBlue(c) < 60; }

// Replaces `path` with `replacement` under the same length and mtime on a new
// inode: only a stable file identity can notice.
bool replaceWithSameStatFile(const QTemporaryDir &dir, const QString &path,
                             const QByteArray &replacement)
{
    const QFileInfo before(path);
    if (replacement.size() != before.size())
        return false;
    const QString other = dir.filePath(QStringLiteral("replacement.bin"));
    QFile out(other);
    if (!out.open(QIODevice::WriteOnly))
        return false;
    out.write(replacement);
    out.close();
    if (!out.open(QIODevice::ReadWrite))
        return false;
    const bool stamped = out.setFileTime(before.lastModified(),
                                         QFileDevice::FileModificationTime);
    out.close();
    return stamped && QFile::remove(path) && QFile::rename(other, path);
}

// Two JPEGs that differ only in a comment segment, so their length matches and
// both stay decodable.
QByteArray jpegWithTaggedComment(int width, int height, int quality, char tag)
{
    QByteArray jpeg = gradientJpeg(width, height, quality);
    const QByteArray payload(64, tag);
    QByteArray segment("\xFF\xFE", 2);
    segment.append(char((payload.size() + 2) >> 8));
    segment.append(char((payload.size() + 2) & 0xFF));
    segment += payload;
    jpeg.insert(2, segment);
    return jpeg;
}

QByteArray readAll(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

// A camera-sized photo: 24 MP, ~8 MiB (comment padding stands in for the
// entropy a real photo carries), with the GPS block of jpegWithGps().
QByteArray largeJpegWithGps()
{
    static const QByteArray bytes = [] {
        QImage image(6000, 4000, QImage::Format_RGB32);
        image.fill(Qt::darkCyan);
        QByteArray jpeg;
        QBuffer buffer(&jpeg);
        buffer.open(QIODevice::WriteOnly);
        image.save(&buffer, "JPG", 85);
        const QByteArray small = jpegWithGps();
        const int gpsLength = 2 + ((uchar(small.at(4)) << 8) | uchar(small.at(5)));
        QByteArray inserted = small.mid(2, gpsLength);
        const QByteArray comment(65533, 'x');
        for (int i = 0; i < 128; ++i)
            inserted += QByteArray("\xFF\xFE\xFF\xFF", 4) + comment;
        jpeg.insert(2, inserted);
        return jpeg;
    }();
    return bytes;
}

// A slowly varying photo: large in pixels but highly compressible, so it
// sits under the compressed-byte threshold while exceeding the pixel guard.
QByteArray smoothJpeg(int width, int height, int quality)
{
    QImage image(width, height, QImage::Format_RGB32);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            image.setPixel(x, y, qRgb(x * 255 / qMax(1, width - 1),
                                      y * 255 / qMax(1, height - 1), 96));
    QByteArray bytes;
    QBuffer buffer(&bytes);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "JPG", quality);
    return bytes;
}

// largeJpegWithGps() with one padding-comment byte changed: same length and
// decodable, but not the admitted bytes or inode.
QByteArray largeJpegWithMarker(char marker)
{
    QByteArray bytes = largeJpegWithGps();
    for (int i = 2; i + 5 < bytes.size(); ++i) {
        if (uchar(bytes.at(i)) == 0xFF && uchar(bytes.at(i + 1)) == 0xFE) {
            bytes[i + 4] = marker;
            break;
        }
    }
    return bytes;
}

quint32 pngCrc(const QByteArray &bytes)
{
    quint32 crc = 0xFFFFFFFFu;
    for (const char c : bytes) {
        crc ^= uchar(c);
        for (int k = 0; k < 8; ++k)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc ^ 0xFFFFFFFFu;
}

const QByteArray kPngTextMarker("Comment\0large-png-text", 22);

// A PNG made large by a 2 MiB text chunk, which "all" removes.
QByteArray largePngWithText()
{
    QImage image(64, 48, QImage::Format_ARGB32);
    image.fill(QColor(20, 120, 220, 200));
    QByteArray png;
    QBuffer buffer(&png);
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "PNG");
    const QByteArray body = QByteArray("tEXt") + kPngTextMarker
        + QByteArray(2 * 1024 * 1024, 'p');
    QByteArray chunk;
    const quint32 length = quint32(body.size() - 4);
    for (int shift = 24; shift >= 0; shift -= 8)
        chunk.append(char((length >> shift) & 0xFF));
    chunk += body;
    const quint32 crc = pngCrc(body);
    for (int shift = 24; shift >= 0; shift -= 8)
        chunk.append(char((crc >> shift) & 0xFF));
    png.insert(8 + 25, chunk);
    return png;
}

// A two-frame 1100x1100 GIF (~1.4 MiB).
// A RIFF/WEBP container with the VP8X animation flag: no plugin needs to
// decode a frame for the sniff to classify it.
QByteArray animatedWebp()
{
    QByteArray bytes = QByteArrayLiteral("RIFF") + QByteArray(4, '\0')
        + QByteArrayLiteral("WEBP") + QByteArrayLiteral("VP8X")
        + QByteArray(16, '\0');
    bytes[20] = char(0x02);
    return bytes;
}

// A PNG carrying an acTL chunk before its IDAT: a two-frame APNG whose
// still-image bytes stay decodable, so only the animation marker differs.
QByteArray animatedPng()
{
    QByteArray png = tinyPng();
    QByteArray body("acTL", 4);
    const quint32 frames = 2;
    const quint32 plays = 0;
    for (int shift = 24; shift >= 0; shift -= 8)
        body.append(char((frames >> shift) & 0xFF));
    for (int shift = 24; shift >= 0; shift -= 8)
        body.append(char((plays >> shift) & 0xFF));
    QByteArray chunk;
    const quint32 length = quint32(body.size() - 4);
    for (int shift = 24; shift >= 0; shift -= 8)
        chunk.append(char((length >> shift) & 0xFF));
    chunk += body;
    const quint32 crc = pngCrc(body);
    for (int shift = 24; shift >= 0; shift -= 8)
        chunk.append(char((crc >> shift) & 0xFF));
    png.insert(33, chunk);
    return png;
}

QByteArray largeAnimatedGif()
{
    const int edge = 1100;
    QByteArray g("GIF89a");
    const auto le16 = [&g](int v) {
        g.append(char(v & 0xff));
        g.append(char((v >> 8) & 0xff));
    };
    le16(edge);
    le16(edge);
    g.append(char(0x81));
    g.append('\0');
    g.append('\0');
    for (const QColor c : {QColor(Qt::red), QColor(Qt::blue), QColor(Qt::black),
                           QColor(Qt::black)}) {
        g.append(char(c.red()));
        g.append(char(c.green()));
        g.append(char(c.blue()));
    }
    g.append(QByteArray("\x21\xff\x0bNETSCAPE2.0\x03\x01\x00\x00\x00", 19));
    for (int f = 0; f < 2; ++f) {
        g.append(QByteArray("\x21\xf9\x04\x00\x0a\x00\x00\x00", 8));
        g.append(char(0x2c));
        le16(0);
        le16(0);
        le16(edge);
        le16(edge);
        g.append('\0');
        g.append(char(0x02));
        QByteArray data;
        quint32 acc = 0;
        int bits = 0;
        const auto put = [&](int code) {
            acc |= quint32(code) << bits;
            bits += 3;
            while (bits >= 8) {
                data.append(char(acc & 0xff));
                acc >>= 8;
                bits -= 8;
            }
        };
        for (int p = 0; p < edge * edge; ++p) {
            if (p % 2 == 0)
                put(4);
            put(f);
        }
        put(5);
        if (bits > 0)
            data.append(char(acc & 0xff));
        for (qsizetype off = 0; off < data.size(); off += 255) {
            const QByteArray block = data.mid(off, 255);
            g.append(char(block.size()));
            g.append(block);
        }
        g.append('\0');
    }
    g.append(char(0x3b));
    return g;
}

// Holds every global pool thread so a background job cannot start until
// release().
class PoolHold
{
public:
    PoolHold()
        : m_threads(QThreadPool::globalInstance()->maxThreadCount())
    {
        for (int i = 0; i < m_threads; ++i)
            QThreadPool::globalInstance()->start([this] {
                m_started.release();
                m_gate.acquire();
            });
        m_held = m_started.tryAcquire(m_threads, 10000);
    }
    ~PoolHold() { release(); }
    bool held() const { return m_held; }
    // Lets the queued jobs run, waits for them, then delivers their results.
    void release()
    {
        if (m_released)
            return;
        m_released = true;
        m_gate.release(m_threads);
        QThreadPool::globalInstance()->waitForDone();
        QCoreApplication::processEvents();
    }

private:
    int m_threads;
    QSemaphore m_started;
    QSemaphore m_gate;
    bool m_held = false;
    bool m_released = false;
};

void settlePool()
{
    QThreadPool::globalInstance()->waitForDone();
    QCoreApplication::processEvents();
}

// Stripped copies left under a media scratch root (one subdirectory each).
int strippedCopies(const QString &root)
{
    int count = 0;
    const QStringList owners = QDir(root).entryList(
        {QStringLiteral("lightning-stripped-*")}, QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &owner : owners)
        count += QDir(QDir(root).filePath(owner))
                     .entryList(QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot)
                     .filter(QRegularExpression(QStringLiteral("^[0-9]")))
                     .size();
    return count;
}

void logGuiWork(const char *category)
{
    qInfo("gui-thread work %s: calls=%d bytes=%lld", category,
          stalltrace::guiWorkCalls(category),
          static_cast<long long>(stalltrace::guiWorkBytes(category)));
}

#ifdef Q_OS_UNIX
// Writes past `bytes` fail with EFBIG, as on a full disk.
class FileSizeLimit
{
public:
    explicit FileSizeLimit(rlim_t bytes)
    {
        std::signal(SIGXFSZ, SIG_IGN);
        m_ok = ::getrlimit(RLIMIT_FSIZE, &m_old) == 0;
        rlimit limited = m_old;
        limited.rlim_cur = bytes;
        m_ok = m_ok && ::setrlimit(RLIMIT_FSIZE, &limited) == 0;
    }
    ~FileSizeLimit()
    {
        if (m_ok)
            ::setrlimit(RLIMIT_FSIZE, &m_old);
    }
    bool ok() const { return m_ok; }

private:
    rlimit m_old{};
    bool m_ok = false;
};
#endif

QByteArray redSquareSvg()
{
    return QByteArrayLiteral(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"1600\" "
        "height=\"1200\" viewBox=\"0 0 1600 1200\">"
        "<rect x=\"0\" y=\"0\" width=\"1600\" height=\"1200\" fill=\"#ff0000\"/>"
        "</svg>");
}

QByteArray svgReadingALocalFile(const QString &path)
{
    return QByteArrayLiteral(
               "<svg xmlns=\"http://www.w3.org/2000/svg\" "
               "xmlns:xlink=\"http://www.w3.org/1999/xlink\" width=\"64\" "
               "height=\"64\"><image width=\"64\" height=\"64\" xlink:href=\"")
        + QUrl::fromLocalFile(path).toEncoded()
        + QByteArrayLiteral("\"/></svg>");
}

}

class AttachmentQueueTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void archiveContainsOnlyReviewedSnapshots()
    {
        QTemporaryDir dir;
        QTemporaryDir outside;
        const QString keep = writeFile(dir, QStringLiteral("keep.txt"), "reviewed bytes");
        writeFile(dir, QStringLiteral("omit.txt"), "not selected");
        writeFile(dir, QStringLiteral(".hidden"), "hidden");
        writeFile(dir, QStringLiteral("private.pem"), "excluded");
#ifdef Q_OS_UNIX
        const auto link = QFile::encodeName(dir.filePath(QStringLiteral("linked")));
        QVERIFY(::symlink(QFile::encodeName(outside.path()).constData(), link.constData()) == 0);
        QVERIFY(::mkfifo(QFile::encodeName(dir.filePath(QStringLiteral("pipe"))).constData(), 0600) == 0);
#endif
        FakeClient client;
        AttachmentQueueModel model;
        model.setClient(&client);
        QSignalSpy reviewed(&model, SIGNAL(folderReviewed(QVariantList,QStringList,QString)));
        QVERIFY(reviewed.isValid());
        QSignalSpy created(&model, SIGNAL(archiveCreated(QString)));
        QVERIFY(QMetaObject::invokeMethod(&model, "reviewFolder",
                    Q_ARG(QUrl, QUrl::fromLocalFile(dir.path()))));
        QTRY_COMPARE(reviewed.size(), 1);
        QVERIFY(reviewed.first()[2].toString().isEmpty());
        QCOMPARE(reviewed.first()[0].toList().size(), 2);
        const auto excluded = reviewed.first()[1].toStringList();
        QVERIFY(excluded.contains(QStringLiteral(".hidden")));
        QVERIFY(excluded.contains(QStringLiteral("private.pem")));
#ifdef Q_OS_UNIX
        QVERIFY(excluded.contains(QStringLiteral("linked")));
        QVERIFY(excluded.contains(QStringLiteral("pipe")));
#endif
        writeFile(dir, QStringLiteral("keep.txt"), "changed bytes");
        QVERIFY(QMetaObject::invokeMethod(&model, "createFolderArchive",
                    Q_ARG(QStringList, QStringList{QStringLiteral("keep.txt")})));
        QTRY_COMPARE(created.size(), 1);
        QCOMPARE(model.rowCount(), 1);
        bool ok = false;
        const auto files = lightning::logexport::readZip(model.entries().first().data, &ok);
        QVERIFY(ok);
        QCOMPARE(files.size(), 1);
        QCOMPARE(files.first().name, QStringLiteral("keep.txt"));
        QCOMPARE(files.first().data, QByteArray("reviewed bytes"));
        model.clearAll();
        QCOMPARE(readAll(keep), QByteArray("changed bytes"));
    }

    void archiveLimitIncludesZipHeadersAndCancelInvalidatesReview()
    {
        QTemporaryDir dir;
        writeFile(dir, QStringLiteral("one"), "1");
        AttachmentQueueModel model;
        FakeClient client;
        client.serverLimit = 1;
        model.setClient(&client);
        QSignalSpy reviewed(&model, SIGNAL(folderReviewed(QVariantList,QStringList,QString)));
        QVERIFY(reviewed.isValid());
        QSignalSpy created(&model, SIGNAL(archiveCreated(QString)));
        QVERIFY(QMetaObject::invokeMethod(&model, "reviewFolder",
                    Q_ARG(QUrl, QUrl::fromLocalFile(dir.path()))));
        QTRY_COMPARE(reviewed.size(), 1);
        QVERIFY(QMetaObject::invokeMethod(&model, "createFolderArchive",
                    Q_ARG(QStringList, QStringList{QStringLiteral("one")})));
        QTRY_COMPARE(created.size(), 1);
        QVERIFY(!created.first().first().toString().isEmpty());
        QCOMPARE(model.rowCount(), 0);
        client.serverLimit = 1024;
        QVERIFY(QMetaObject::invokeMethod(&model, "reviewFolder",
                    Q_ARG(QUrl, QUrl::fromLocalFile(dir.path()))));
        QTRY_COMPARE(reviewed.size(), 2);
        QVERIFY(QMetaObject::invokeMethod(&model, "createFolderArchive",
                    Q_ARG(QStringList, QStringList{QStringLiteral("one")})));
        QVERIFY(QMetaObject::invokeMethod(&model, "cancelFolderReview"));
        QThreadPool::globalInstance()->waitForDone();
        QCoreApplication::processEvents();
        QCOMPARE(created.size(), 1);
        QCOMPARE(model.rowCount(), 0);
    }

    void cancelFolderPreparationUsesTheOriginalPermitQueue_data()
    {
        QTest::addColumn<bool>("archive");
        QTest::newRow("scan") << false;
        QTest::newRow("archive") << true;
    }

    void cancelFolderPreparationUsesTheOriginalPermitQueue()
    {
        QFETCH(bool, archive);
        QTemporaryDir directory;
        QVERIFY(!writeFile(directory, QStringLiteral("notes.txt"), "notes").isEmpty());
        auto original = std::make_shared<lightning::WorkPermits>();
        auto replacement = std::make_shared<lightning::WorkPermits>();
        replacement->setOptionalLimit(0);
        replacement->request(false, [](lightning::WorkPermits::Permit) {});
        replacement->request(false, [](lightning::WorkPermits::Permit) {});

        AttachmentQueueModel model;
        model.setWorkPermits(original);
        const QUrl folder = QUrl::fromLocalFile(directory.path());
        QSignalSpy reviewed(&model, &AttachmentQueueModel::folderReviewed);
        if (archive) {
            model.reviewFolder(folder);
            QTRY_COMPARE(reviewed.size(), 1);
        }
        original->setOptionalLimit(0);
        if (archive)
            model.createFolderArchive({QStringLiteral("notes.txt")});
        else
            model.reviewFolder(folder);
        QCOMPARE(original->optionalQueued(), 1);

        model.setWorkPermits(replacement);
        model.cancelFolderReview();
        QCOMPARE(original->optionalQueued(), 0);
        QCOMPARE(replacement->optionalQueued(), 2);
    }

    void inspectedPhotoSendsTheReportedExifBytes_data()
    {
        QTest::addColumn<QString>("mode");
        QTest::newRow("location") << QStringLiteral("location");
        QTest::newRow("all") << QStringLiteral("all");
        QTest::newRow("keep") << QStringLiteral("keep");
    }

    void inspectedPhotoSendsTheReportedExifBytes()
    {
        QFETCH(QString, mode);
        const QByteArray timestamp("2020:01:02 03:04:05", 20);
        QByteArray tiff = QByteArray::fromHex(
            "4d4d002a000000080004"
            "011200030000000100060000"
            "88250004000000010000003e"
            "013200020000001400000068"
            "011000020000000443616d00"
            "00000000"
            "000100020005000000030000005000000000");
        tiff += kGpsMarker;
        tiff += timestamp;
        QByteArray segment = QByteArray::fromHex("ffe1");
        const quint16 length = tiff.size() + 8;
        segment += char(length >> 8);
        segment += char(length);
        segment += QByteArray("Exif\0\0", 6) + tiff;
        QByteArray original = rotatedJpeg(6);
        original.insert(2, segment);

        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setImageMetadataMode(mode);
        QTemporaryDir dir;
        const QString path = writeFile(dir, QStringLiteral("camera.jpg"), original);
        composer.addAttachment(QUrl::fromLocalFile(path));
        QSignalSpy inspected(composer.attachments(), SIGNAL(photoInspected(quint64,QVariantMap)));
        QVERIFY(inspected.isValid());
        quint64 request = 0;
        QVERIFY(QMetaObject::invokeMethod(composer.attachments(), "inspectPhoto",
                    Q_RETURN_ARG(quint64, request), Q_ARG(int, 0), Q_ARG(QString, mode)));
        QVERIFY(request);
        QTRY_COMPARE(inspected.size(), 1);
        const auto summary = inspected.first()[1].toMap();
        QCOMPARE(summary.value("filename").toString(), QStringLiteral("camera.jpg"));
        const bool keepGps = mode == QStringLiteral("keep");
        const bool keepDevice = mode != QStringLiteral("all");
        QCOMPARE(summary.value("location").toString(), keepGps ? QString("Retained") : QString("Removed"));
        QCOMPARE(summary.value("timestamp").toString(), keepDevice ? QString("Retained") : QString("Removed"));
        QCOMPARE(summary.value("device").toString(), summary.value("timestamp").toString());
        QCOMPARE(summary.value("orientation").toString(), QStringLiteral("Retained"));

        writeFile(dir, QStringLiteral("camera.jpg"), tinyPng());
        composer.send();
        QCOMPARE(client.fileSends, 1);
        const auto sent = readAll(client.lastFilePath);
        QCOMPARE(sent.contains(kGpsMarker), keepGps);
        QCOMPARE(sent.contains(timestamp), keepDevice);
        QCOMPARE(sent.contains(QByteArray("Cam\0", 4)), keepDevice);
        QCOMPARE(imagemeta::exifOrientation(sent), 6);
        QCOMPARE(sent, imagemeta::strip(original, imagemeta::modeFromString(mode)).bytes);
    }

    void imageEditUsesSessionScratchWriter()
    {
        const QString sourcePath = QFileInfo(QString::fromUtf8(__FILE__)).dir()
            .absoluteFilePath(QStringLiteral("../src/models/AttachmentQueueModel.cpp"));
        QFile source(sourcePath);
        QVERIFY(source.open(QIODevice::ReadOnly));
        const QByteArray code = source.readAll();
        QVERIFY(code.contains("lightning::scratch::ScratchFile file(path)"));
        QVERIFY(!code.contains("QSaveFile file(path)"));
    }

    void strippedImagesLiveUnderTheMediaScratchRootAndOnlyCrashLeftoversAreSwept()
    {
        QTemporaryDir root;
        QTemporaryDir source;
        QVERIFY(root.isValid() && source.isValid());
        lightning::portable::setMediaScratchRootOverrideForTest(root.path());
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });
        const QString original =
            writeFile(source, QStringLiteral("holiday.jpg"), jpegWithGps());

        QString sub;
        {
            ImageSendPrep prep;
            QString path = original;
            QByteArray data;
            QVERIFY(prep.prepare(QStringLiteral("all"), QStringLiteral("image/jpeg"),
                                 path, data, &sub));
            QVERIFY(path != original);
            QVERIFY(!sub.isEmpty());
            const QString canonicalRoot = QDir(root.path()).canonicalPath();
            QVERIFY2(QFileInfo(path).canonicalFilePath().startsWith(canonicalRoot + QLatin1Char('/')),
                     qPrintable(path));
            QVERIFY(!readAll(path).contains(kGpsMarker));
            const QStringList dirs =
                QDir(root.path()).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
            QCOMPARE(dirs.size(), 1);
            QVERIFY(dirs.at(0).startsWith(QStringLiteral("lightning-stripped-")));

            // A live instance's directory survives the startup sweep.
            QCOMPARE(lightning::portable::cleanStaleTempDirs(
                         QDateTime::currentDateTimeUtc().addDays(2)), 0);
            QVERIFY(QFileInfo::exists(path));
        }
        QCOMPARE(QDir(root.path()).entryList(QDir::Dirs | QDir::NoDotAndDotDot),
                 QStringList());

        // A crashed run's directory (no live holder) is swept.
        const QString crashed =
            QDir(root.path()).filePath(QStringLiteral("lightning-stripped-crash1"));
        QVERIFY(QDir().mkpath(crashed + QStringLiteral("/1")));
        QCOMPARE(lightning::portable::cleanStaleTempDirs(
                     QDateTime::currentDateTimeUtc().addDays(2)), 1);
        QVERIFY(!QFileInfo::exists(crashed));
        QCOMPARE(readAll(original), jpegWithGps());
    }

    void editedImagePreviewIsExactlyTheSentFileAndOriginalSurvives()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray original = jpegWithGps();
        const QString path = writeFile(dir, QStringLiteral("holiday.jpg"), original);
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();
        const QVariantList stroke{QVariantMap{{QStringLiteral("x"), 0.1},
                                             {QStringLiteral("y"), 0.1}},
                                  QVariantMap{{QStringLiteral("x"), 0.9},
                                             {QStringLiteral("y"), 0.9}}};
        const QVariantMap preview = queue->renderImageEdit(
            0, 0.0, 0.0, 0.5, 1.0, 1, true, QVariantList{stroke});
        QVERIFY(preview.contains(QStringLiteral("url")));
        const QString previewPath = preview.value(QStringLiteral("url"))
                                        .toUrl().toLocalFile();
        const QByteArray previewBytes = readAll(previewPath);
        QVERIFY(previewBytes.startsWith("\xFF\xD8\xFF"));
        QVERIFY(!previewBytes.contains("Exif"));
        QVERIFY(!previewBytes.contains(kGpsMarker));
        QImage edited;
        QVERIFY(edited.loadFromData(previewBytes));
        QCOMPARE(edited.size(), QSize(8, 16));
        QVERIFY(queue->commitImageEdit(0));
        QCOMPARE(queue->entries().at(0).mime, QStringLiteral("image/jpeg"));
        QCOMPARE(queue->entries().at(0).fileName, QStringLiteral("holiday.jpg"));
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.lastMime, QStringLiteral("image/jpeg"));
        QCOMPARE(client.lastFileWidth, edited.width());
        QCOMPARE(client.lastFileHeight, edited.height());
        QCOMPARE(readAll(client.lastFilePath), previewBytes);
        QCOMPARE(readAll(path), original);
    }

    void cancellingImageEditKeepsTheOriginalQueued()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QString path = writeFile(dir, QStringLiteral("photo.png"), decodablePng());
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();
        const QVariantMap preview = queue->renderImageEdit(
            0, 0, 0, 1, 1, 0, false, {});
        const QString previewPath = preview.value(QStringLiteral("url"))
                                        .toUrl().toLocalFile();
        QVERIFY(QFileInfo::exists(previewPath));
        queue->cancelImageEdit(0);
        QVERIFY(!QFileInfo::exists(previewPath));
        QCOMPARE(queue->entries().at(0).localPath, path);
        QCOMPARE(readAll(path), decodablePng());
    }

    void cropAfterRotationUsesDisplayedEdges()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QImage source(4, 4, QImage::Format_ARGB32);
        source.fill(Qt::blue);
        for (int y = 0; y < 4; ++y)
            source.setPixelColor(3, y, Qt::red);
        QByteArray bytes;
        QBuffer buffer(&bytes);
        QVERIFY(buffer.open(QIODevice::WriteOnly));
        QVERIFY(source.save(&buffer, "PNG"));
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("edges.png"), bytes)));
        auto *queue = composer.attachments();
        const QVariantMap preview = queue->renderImageEdit(
            0, 0, 0, 1, 0.5, 1, false, {});
        QImage result(preview.value(QStringLiteral("url")).toUrl().toLocalFile());
        QCOMPARE(result.size(), QSize(4, 2));
        for (int y = 0; y < result.height(); ++y)
            for (int x = 0; x < result.width(); ++x)
                QCOMPARE(result.pixelColor(x, y), QColor(Qt::blue));
    }

    void editedPngDropsEmbeddedTextButKeepsTransparency()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QImage source(8, 8, QImage::Format_ARGB32);
        source.fill(Qt::transparent);
        source.setPixelColor(3, 3, Qt::red);
        source.setText(QStringLiteral("Location"),
                       QStringLiteral("private location marker"));
        QByteArray encoded;
        QBuffer buffer(&encoded);
        QVERIFY(buffer.open(QIODevice::WriteOnly));
        QVERIFY(source.save(&buffer, "PNG"));
        buffer.close();
        QVERIFY(encoded.contains("private location marker"));
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("photo.png"), encoded)));
        auto *queue = composer.attachments();
        const QVariantMap preview = queue->renderImageEdit(
            0, 0, 0, 1, 1, 0, false, {});
        const QByteArray sent = readAll(preview.value(QStringLiteral("url"))
                                            .toUrl().toLocalFile());
        QVERIFY(!sent.contains("private location marker"));
        QImage decoded;
        QVERIFY(decoded.loadFromData(sent));
        QCOMPARE(decoded.pixelColor(0, 0).alpha(), 0);
        QCOMPARE(decoded.pixelColor(3, 3), QColor(Qt::red));
    }

    void anAccessibleDescriptionBecomesTheCaptionWhenNoTextIsTyped()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("login.png"), decodablePng())));
        auto *queue = composer.attachments();
        QString readBack;
        QVERIFY(QMetaObject::invokeMethod(
            queue, "setAltDescriptionAt",
            Q_ARG(int, 0),
            Q_ARG(QString, QStringLiteral("A screenshot of the sign-in screen"))));
        QVERIFY(QMetaObject::invokeMethod(
            queue, "altDescriptionAt", Q_RETURN_ARG(QString, readBack),
            Q_ARG(int, 0)));
        QCOMPARE(readBack, QStringLiteral("A screenshot of the sign-in screen"));

        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.lastCaption, QStringLiteral("A screenshot of the sign-in screen"));
        QVERIFY(client.lastFilePath.endsWith(QStringLiteral("login.png")));
        QCOMPARE(composer.text(), QString());
    }

    void typedTextStillWinsOverTheDescription()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setSendTextAsCaption(true);
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("login.png"), decodablePng())));
        auto *queue = composer.attachments();
        QVERIFY(QMetaObject::invokeMethod(
            queue, "setAltDescriptionAt",
            Q_ARG(int, 0),
            Q_ARG(QString, QStringLiteral("A screenshot of the sign-in screen"))));
        composer.setText(QStringLiteral("look at this"));
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.lastCaption, QStringLiteral("look at this"));
    }

    void editedImageKeepsThreadCaptionAndReplyRouting()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setThreadTargetRootId(QStringLiteral("$root:example.org"));
        composer.setSendTextAsCaption(true);
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("photo.png"), decodablePng())));
        auto *queue = composer.attachments();
        QVERIFY(queue->renderImageEdit(0, 0, 0, 1, 1, 1, false, {})
                    .contains(QStringLiteral("url")));
        QVERIFY(queue->commitImageEdit(0));
        composer.beginReply(QStringLiteral("$reply:example.org"),
                            QStringLiteral("Alice"), QStringLiteral("hello"),
                            QString(), QStringLiteral("$root:example.org"));
        composer.setText(QStringLiteral("edited"));
        composer.send();
        QCOMPARE(client.threadFileSends, 1);
        QCOMPARE(client.fileSends, 0);
        QCOMPARE(client.lastThreadRoot, QStringLiteral("$root:example.org"));
        QCOMPARE(client.lastReplyTo, QStringLiteral("$reply:example.org"));
        QCOMPARE(client.lastCaption, QStringLiteral("edited"));
        QCOMPARE(client.lastMime, QStringLiteral("image/png"));
    }

    void rejectsDirectoriesEmptyAndMissing()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QSignalSpy rejected(&composer, &MessageComposer::attachmentRejected);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        composer.addAttachment(QUrl::fromLocalFile(dir.path()));
        QCOMPARE(rejected.count(), 1);

        const QString empty = writeFile(dir, QStringLiteral("empty.bin"), {});
        composer.addAttachment(QUrl::fromLocalFile(empty));
        QCOMPARE(rejected.count(), 2);

        composer.addAttachment(
            QUrl::fromLocalFile(dir.filePath(QStringLiteral("missing.bin"))));
        QCOMPARE(rejected.count(), 3);

        composer.addAttachment(QUrl(QStringLiteral("https://example.org/x")));
        QCOMPARE(rejected.count(), 4);

        QCOMPARE(composer.attachments()->rowCount(), 0);
    }

    void enforcesServerUploadLimit()
    {
        FakeClient client;
        client.serverLimit = 8;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QSignalSpy rejected(&composer, &MessageComposer::attachmentRejected);

        QTemporaryDir dir;
        const QString big =
            writeFile(dir, QStringLiteral("big.bin"), QByteArray(64, 'x'));
        composer.addAttachment(QUrl::fromLocalFile(big));
        QCOMPARE(rejected.count(), 1);
        QCOMPARE(composer.attachments()->rowCount(), 0);
    }

    void unknownServerLimitDoesNotRejectLocally()
    {
        FakeClient client;
        client.serverLimit = 0;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QSignalSpy rejected(&composer, &MessageComposer::attachmentRejected);

        QTemporaryDir dir;
        QFile f(dir.filePath(QStringLiteral("huge.bin")));
        QVERIFY(f.open(QIODevice::WriteOnly));
        QVERIFY(f.resize(101ll * 1024 * 1024));
        f.close();

        composer.addAttachment(QUrl::fromLocalFile(f.fileName()));
        QCOMPARE(rejected.count(), 0);
        QCOMPARE(composer.attachments()->rowCount(), 1);
    }

    void exactlyAtServerLimitIsAllowed()
    {
        FakeClient client;
        client.serverLimit = 64;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QSignalSpy rejected(&composer, &MessageComposer::attachmentRejected);

        QTemporaryDir dir;
        const QString exact =
            writeFile(dir, QStringLiteral("exact.bin"), QByteArray(64, 'x'));
        composer.addAttachment(QUrl::fromLocalFile(exact));
        QCOMPARE(rejected.count(), 0);
        QCOMPARE(composer.attachments()->rowCount(), 1);

        const QString over =
            writeFile(dir, QStringLiteral("over.bin"), QByteArray(65, 'x'));
        composer.addAttachment(QUrl::fromLocalFile(over));
        QCOMPARE(rejected.count(), 1);
        QCOMPARE(composer.attachments()->rowCount(), 1);
    }

    void voiceMessageIsPreflightedAgainstServerLimit()
    {
        FakeClient client;
        client.serverLimit = 16;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QSignalSpy rejected(&composer, &MessageComposer::attachmentRejected);

        QTemporaryDir dir;
        const QString rec =
            writeFile(dir, QStringLiteral("voice.ogg"), QByteArray(64, 'v'));
        composer.sendVoiceMessage(rec, QStringLiteral("audio/ogg"), 1200,
                                  QVariantList{});
        QCOMPARE(rejected.count(), 1);
        QCOMPARE(client.voiceSends, 0);
        QVERIFY(!QFile::exists(rec));
    }

    void lateVoiceFailureDoesNotBleedIntoAnotherRoom()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!a:example.org"));

        QTemporaryDir dir;
        const QString rec =
            writeFile(dir, QStringLiteral("voice.ogg"), QByteArray(8, 'v'));
        composer.sendVoiceMessage(rec, QStringLiteral("audio/ogg"), 900,
                                  QVariantList{});
        QCOMPARE(client.voiceSends, 1);
        const quint64 op = client.lastOpId;

        composer.setRoomId(QStringLiteral("!b:example.org"));
        QSignalSpy rejected(&composer, &MessageComposer::attachmentRejected);
        Q_EMIT client.attachmentQueueFinished(op, QStringLiteral("!a:example.org"),
                                              false, QString());
        QCOMPARE(rejected.count(), 0);
        QVERIFY(!QFile::exists(rec));
    }

    void voiceFailureInCurrentRoomIsStillReported()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!a:example.org"));

        QTemporaryDir dir;
        const QString rec =
            writeFile(dir, QStringLiteral("voice.ogg"), QByteArray(8, 'v'));
        composer.sendVoiceMessage(rec, QStringLiteral("audio/ogg"), 900,
                                  QVariantList{});
        const quint64 op = client.lastOpId;

        QSignalSpy rejected(&composer, &MessageComposer::attachmentRejected);
        Q_EMIT client.attachmentQueueFinished(op, QStringLiteral("!a:example.org"),
                                              false, QString());
        QCOMPARE(rejected.count(), 1);
        QVERIFY(!QFile::exists(rec));
    }

    void detectsMimeFromContentNotExtension()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));

        QTemporaryDir dir;
        const QString disguised =
            writeFile(dir, QStringLiteral("actually-a-png.txt"), tinyPng());
        composer.addAttachment(QUrl::fromLocalFile(disguised));
        QCOMPARE(composer.attachments()->rowCount(), 1);
        const QModelIndex idx = composer.attachments()->index(0, 0);
        QCOMPARE(composer.attachments()
                     ->data(idx, AttachmentQueueModel::MimeRole).toString(),
                 QStringLiteral("image/png"));
        QVERIFY(composer.attachments()
                    ->data(idx, AttachmentQueueModel::IsImageRole).toBool());
    }

    void chipNameLosesBidiControls()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QString path = writeFile(
            dir, QStringLiteral("r\u202Etxt.exe\u202C.txt"), tinyPng());
        composer.addAttachment(QUrl::fromLocalFile(path));
        QCOMPARE(composer.attachments()->rowCount(), 1);
        QCOMPARE(composer.attachments()
                     ->data(composer.attachments()->index(0, 0),
                            AttachmentQueueModel::FileNameRole).toString(),
                 QStringLiteral("rtxt.exe.txt"));
    }

    QString renameOne(AttachmentQueueModel *queue, int row, const QString &base)
    {
        QString error;
        QMetaObject::invokeMethod(queue, "renameAt", Q_RETURN_ARG(QString, error),
                                  Q_ARG(int, row), Q_ARG(QString, base));
        return error;
    }

    void renameAtEditsTheOutgoingNameAndKeepsTheExtension()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QString path =
            writeFile(dir, QStringLiteral("IMG_0001.jpg"), tinyPng());
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();

        QCOMPARE(renameOne(queue, 0, QStringLiteral("verano café")), QString());
        QCOMPARE(queue->data(queue->index(0, 0),
                             AttachmentQueueModel::FileNameRole).toString(),
                 QStringLiteral("verano café.jpg"));
        // The source file keeps its own name and bytes.
        QCOMPARE(queue->entries().at(0).localPath, path);
        QCOMPARE(readAll(path), tinyPng());
    }

    void renameResetRestoresTheSourceName()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("IMG_0001.jpg"), tinyPng())));
        auto *queue = composer.attachments();

        QCOMPARE(renameOne(queue, 0, QStringLiteral("sunset")), QString());
        QCOMPARE(queue->data(queue->index(0, 0),
                             AttachmentQueueModel::FileNameRole).toString(),
                 QStringLiteral("sunset.jpg"));
        QString original;
        QMetaObject::invokeMethod(queue, "originalBaseNameAt",
                                  Q_RETURN_ARG(QString, original),
                                  Q_ARG(int, 0));
        QCOMPARE(original, QStringLiteral("IMG_0001"));

        QCOMPARE(renameOne(queue, 0, original), QString());
        QCOMPARE(queue->data(queue->index(0, 0),
                             AttachmentQueueModel::FileNameRole).toString(),
                 QStringLiteral("IMG_0001.jpg"));
    }

    void renameRefusesSeparatorsReservedNamesAndOversizedNames()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("plan.txt"), QByteArray("hi"))));
        auto *queue = composer.attachments();
        const QString original = queue->entries().at(0).fileName;

        for (const QString &bad : { QStringLiteral("a/b"), QStringLiteral("a\\b"),
                                    QStringLiteral("a:b"), QStringLiteral("CON"),
                                    QStringLiteral("con"), QStringLiteral("Lpt4"),
                                    QString(), QStringLiteral(" "),
                                    QString(300, QLatin1Char('a')) }) {
            QVERIFY2(!renameOne(queue, 0, bad).isEmpty(),
                     qPrintable(QStringLiteral("renaming to %1 was allowed")
                                    .arg(bad)));
        }
        QCOMPARE(queue->entries().at(0).fileName, original);
        // Two rows may share a display name: the name is not an identity.
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("other.txt"), QByteArray("ho"))));
        QCOMPARE(renameOne(queue, 1, QStringLiteral("plan")), QString());
        QCOMPARE(queue->entries().at(1).fileName, QStringLiteral("plan.txt"));
    }

    void renamedAttachmentSendsUnderTheEditedName()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QString path =
            writeFile(dir, QStringLiteral("IMG_0001.jpg"), tinyPng());
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();
        QCOMPARE(renameOne(queue, 0, QStringLiteral("sunset")), QString());

        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.lastFilename, QStringLiteral("sunset.jpg"));
        // The send reads the reviewed copy; the source keeps its own bytes.
        QVERIFY(client.lastFilePath != path);
        QCOMPARE(readAll(client.lastFilePath), tinyPng());
        QCOMPARE(readAll(path), tinyPng());
    }

    void aScheduledSendAndARetryKeepTheEditedName()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("IMG_0001.jpg"), tinyPng())));
        auto *queue = composer.attachments();
        QCOMPARE(renameOne(queue, 0, QStringLiteral("sunset")), QString());

        const QVariantMap prepared = composer.prepareAttachmentsForSchedule(
            QStringLiteral("!room:example.org"), QString(), {});
        QCOMPARE(client.lastScheduledName, QStringLiteral("sunset.jpg"));
        const QVariantList media = prepared.value(QStringLiteral("media")).toList();
        QCOMPARE(media.size(), 1);

        Q_EMIT client.attachmentQueueFinished(
            media.first().toMap().value(QStringLiteral("op")).toULongLong(),
            QStringLiteral("!room:example.org"), false,
            QStringLiteral("rejected"));
        QCOMPARE(queue->data(queue->index(0, 0),
                             AttachmentQueueModel::StateRole).toString(),
                 QStringLiteral("failed"));
        queue->retryAt(0);
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.lastFilename, QStringLiteral("sunset.jpg"));
    }

    void duplicatePathIsRejected()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QSignalSpy rejected(&composer, &MessageComposer::attachmentRejected);

        QTemporaryDir dir;
        const QString path =
            writeFile(dir, QStringLiteral("doc.bin"), QByteArray(16, 'a'));
        composer.addAttachment(QUrl::fromLocalFile(path));
        composer.addAttachment(QUrl::fromLocalFile(path));
        QCOMPARE(composer.attachments()->rowCount(), 1);
        QCOMPARE(rejected.count(), 1);
    }

    void sendDispatchesThenRemovesOnSuccess()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));

        QTemporaryDir dir;
        const QString path =
            writeFile(dir, QStringLiteral("photo.png"), tinyPng());
        composer.addAttachment(QUrl::fromLocalFile(path));
        QVERIFY(composer.canSend());

        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(composer.attachments()->rowCount(), 1);

        Q_EMIT client.attachmentQueueFinished(
            client.lastOpId, QStringLiteral("!room:example.org"), true, {}, true, QStringLiteral("txn-test"));
        QCOMPARE(composer.attachments()->rowCount(), 0);
    }

    void aFileReplacedAfterReviewIsNotSentInstead()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray reviewed = QByteArrayLiteral("reviewed attachment v1\n")
            + QByteArray(48, 'a');
        const QString path =
            writeFile(dir, QStringLiteral("notes.txt"), reviewed);
        composer.addAttachment(QUrl::fromLocalFile(path));
        const QByteArray replacement =
            QByteArrayLiteral("replacement content\n") + QByteArray(60, 'b');
        QVERIFY(writeFile(dir, QStringLiteral("notes.txt"), replacement)
                == path);
        QVERIFY(replacement.size() != reviewed.size());
        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.payload(), reviewed);
    }

    void aFileRewrittenAtTheSameLengthAfterReviewIsNotSentInstead()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray reviewed(64, 'a');
        const QString path =
            writeFile(dir, QStringLiteral("payload.bin"), reviewed);
        composer.addAttachment(QUrl::fromLocalFile(path));
        const QByteArray replacement(64, 'b');
        QVERIFY(writeFile(dir, QStringLiteral("payload.bin"), replacement)
                == path);
        QCOMPARE(replacement.size(), reviewed.size());
        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.payload(), reviewed);
    }

    void aThreadFileReplacedAfterReviewIsNotSentInstead()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setThreadTargetRootId(QStringLiteral("$root:example.org"));
        QTemporaryDir dir;
        const QByteArray reviewed = QByteArrayLiteral("thread attachment\n")
            + QByteArray(32, 'a');
        const QString path =
            writeFile(dir, QStringLiteral("notes.txt"), reviewed);
        composer.addAttachment(QUrl::fromLocalFile(path));
        const QByteArray replacement =
            QByteArrayLiteral("thread replacement\n") + QByteArray(40, 'b');
        QVERIFY(writeFile(dir, QStringLiteral("notes.txt"), replacement)
                == path);
        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.threadFileSends, 1);
        QCOMPARE(client.payload(), reviewed);
    }

    void aFileDeletedAfterReviewStillSendsTheReviewedBytes()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray reviewed = QByteArrayLiteral("reviewed attachment\n");
        const QString path =
            writeFile(dir, QStringLiteral("notes.txt"), reviewed);
        composer.addAttachment(QUrl::fromLocalFile(path));
        QVERIFY(QFile::remove(path));
        client.capturePathBytes = true;
        client.rejectUnreadablePaths = true;
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.payload(), reviewed);
    }

    void aMetadataStrippedImageIsStrippedFromTheReplacedFile()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray reviewed = jpegWithGps();
        const QString path =
            writeFile(dir, QStringLiteral("holiday.jpg"), reviewed);
        composer.addAttachment(QUrl::fromLocalFile(path));
        const QByteArray replacement = rotatedJpeg(1);
        QVERIFY(writeFile(dir, QStringLiteral("holiday.jpg"), replacement)
                == path);
        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.fileSends, 1);
        const QByteArray expected = imagemeta::strip(
            reviewed, imagemeta::modeFromString(QStringLiteral("location")))
                                        .bytes;
        QCOMPARE(client.payload(), expected);
    }

    void aVideoMutatedDuringPosterPreparationIsNotSentInstead()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray reviewed =
            tinyMatroskaHeader() + QByteArrayLiteral("reviewed video");
        const QString path =
            writeFile(dir, QStringLiteral("clip.mkv"), reviewed);
        QString tag;
        composer.attachments()->setPosterRequestHook(
            [&tag, path](const QString &captured, const QString &source) {
                tag = captured;
                QVERIFY(source != path);
                // The poster job is still outstanding while the source changes.
                QFile file(path);
                QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
                file.write(tinyMatroskaHeader()
                           + QByteArrayLiteral("replacement video"));
            });
        composer.addAttachment(QUrl::fromLocalFile(path));
        QVERIFY(!tag.isEmpty());
        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.videoSends, 0);
        composer.attachments()->applyPoster(tag, tinyJpeg(), QSize(320, 180),
                                            QSize(1920, 1080), 4200);
        QCOMPARE(client.videoSends, 1);
        QCOMPARE(client.payload(), reviewed);
    }

    void aScheduledFileKeepsTheReviewedBytesNotAReplacement()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setSendTextAsCaption(true);
        QTemporaryDir dir;
        const QByteArray reviewed = QByteArrayLiteral("scheduled attachment\n")
            + QByteArray(24, 'a');
        const QString path =
            writeFile(dir, QStringLiteral("notes.txt"), reviewed);
        composer.addAttachment(QUrl::fromLocalFile(path));
        const QByteArray replacement =
            QByteArrayLiteral("scheduled replacement\n") + QByteArray(30, 'b');
        QVERIFY(writeFile(dir, QStringLiteral("notes.txt"), replacement)
                == path);
        client.capturePathBytes = true;
        composer.setText(QStringLiteral("later"));
        const QVariantMap prepared = composer.prepareAttachmentsForSchedule(
            QStringLiteral("!room:example.org"), QStringLiteral("later"), {});
        QCOMPARE(prepared.value(QStringLiteral("media")).toList().size(), 1);
        QCOMPARE(client.scheduledCaptions,
                 QStringList{ QStringLiteral("later") });
        QCOMPARE(client.payload(), reviewed);
    }

    void anEditedImageRenditionSurvivesItsSourceRewrite()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QString path = writeFile(dir, QStringLiteral("holiday.jpg"),
                                       jpegWithGps());
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();
        const QVariantList stroke{QVariantMap{{QStringLiteral("x"), 0.1},
                                             {QStringLiteral("y"), 0.1}},
                                  QVariantMap{{QStringLiteral("x"), 0.9},
                                             {QStringLiteral("y"), 0.9}}};
        const QVariantMap preview = queue->renderImageEdit(
            0, 0.0, 0.0, 0.5, 1.0, 1, true, QVariantList{stroke});
        QVERIFY(preview.contains(QStringLiteral("url")));
        const QByteArray rendition = readAll(
            preview.value(QStringLiteral("url")).toUrl().toLocalFile());
        QVERIFY(!rendition.isEmpty());
        QVERIFY(queue->commitImageEdit(0));
        QVERIFY(writeFile(dir, QStringLiteral("holiday.jpg"), rotatedJpeg(1))
                == path);

        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.payload(), rendition);
    }

    void anInspectedPhotoRenditionSurvivesItsSourceRewrite()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray original = jpegWithGps();
        const QString path =
            writeFile(dir, QStringLiteral("camera.jpg"), original);
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();
        QSignalSpy inspected(queue, SIGNAL(photoInspected(quint64,QVariantMap)));
        QVERIFY(inspected.isValid());
        quint64 request = 0;
        QVERIFY(QMetaObject::invokeMethod(queue, "inspectPhoto",
                    Q_RETURN_ARG(quint64, request), Q_ARG(int, 0),
                    Q_ARG(QString, QStringLiteral("location"))));
        QVERIFY(request);
        QTRY_COMPARE(inspected.size(), 1);
        QVERIFY(!inspected.first()[1].toMap().contains(QStringLiteral("error")));
        const QByteArray expected = imagemeta::strip(
            original, imagemeta::modeFromString(QStringLiteral("location")))
                                        .bytes;
        QVERIFY(writeFile(dir, QStringLiteral("camera.jpg"), rotatedJpeg(1))
                == path);

        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.payload(), expected);
    }

    void artifactSurvivesUntilAcceptedCallback()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray reviewed = QByteArrayLiteral("reviewed bytes\n")
            + QByteArray(32, 'a');
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("notes.txt"), reviewed)));
        auto *model = composer.attachments();
        const QString artifact = model->entries().at(0).artifactPath;
        QVERIFY(!artifact.isEmpty());
        QVERIFY(QFileInfo::exists(artifact));

        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.payload(), reviewed);
        // Clearing the tray while the send is in flight must not unpublish
        // the bytes the SDK is still reading.
        model->clearAll();
        QVERIFY2(QFileInfo::exists(artifact),
                 "the artifact was freed before the accepted callback");
        QCOMPARE(model->rowCount(), 0);

        Q_EMIT client.attachmentQueueFinished(
            client.lastOpId, QStringLiteral("!room:example.org"), true, {},
            true, QStringLiteral("txn-accepted"));
        QVERIFY2(!QFileInfo::exists(artifact),
                 "the artifact outlived its accepted callback");
        QCOMPARE(model->artifactStoreForTest()->ownedFileCountForTest(), 0);
    }

    void duplicateAcceptedCallbackIsHarmless()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("a.bin"), QByteArray(24, 'a'))));
        auto *model = composer.attachments();
        composer.send();
        QCOMPARE(client.fileSends, 1);

        const quint64 op = client.lastOpId;
        Q_EMIT client.attachmentQueueFinished(
            op, QStringLiteral("!room:example.org"), true, {}, true,
            QStringLiteral("txn-duplicate"));
        QCOMPARE(model->rowCount(), 0);
        Q_EMIT client.attachmentQueueFinished(
            op, QStringLiteral("!room:example.org"), true, {}, true,
            QStringLiteral("txn-duplicate"));
        QCOMPARE(model->rowCount(), 0);
        QCOMPARE(model->artifactStoreForTest()->ownedFileCountForTest(), 0);
        QCOMPARE(client.fileSends, 1);
    }

    void anAcceptedResultTakesTheTrayRowOverExactlyOnce()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        composer.setRoomId(room);
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("a.bin"), QByteArray(24, 'a'))));
        auto *model = composer.attachments();
        const QString artifact = model->entries().at(0).artifactPath;
        composer.send();
        QCOMPARE(client.fileSends, 1);
        const quint64 op = client.lastOpId;

        // The SDK queue has the job; this result is ownership, not delivery.
        Q_EMIT client.attachmentQueueFinished(
            op, room, false, QString(), true, QStringLiteral("txn-accepted"));
        QCOMPARE(model->rowCount(), 0);
        QVERIFY2(!QFileInfo::exists(artifact),
                 "the accepted tray row kept its artifact");

        // A duplicate accepted result for the same op adds no row and resends
        // nothing.
        Q_EMIT client.attachmentQueueFinished(
            op, room, true, QString(), true, QStringLiteral("txn-accepted"));
        QCOMPARE(model->rowCount(), 0);
        QCOMPARE(client.fileSends, 1);
    }

    void failedEnqueueKeepsRetryableArtifact()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray reviewed = QByteArrayLiteral("reviewed bytes\n");
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("notes.txt"), reviewed)));
        auto *model = composer.attachments();
        const QString artifact = model->entries().at(0).artifactPath;
        QVERIFY(!artifact.isEmpty());

        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.fileSends, 1);
        Q_EMIT client.attachmentQueueFinished(
            client.lastOpId, QStringLiteral("!room:example.org"), false,
            QStringLiteral("rejected"));
        QCOMPARE(model->rowCount(), 1);
        QCOMPARE(model->entries().at(0).state, QStringLiteral("failed"));
        QVERIFY(model->entries().at(0).retryable);
        QVERIFY2(QFileInfo::exists(artifact),
                 "a refused enqueue discarded the retryable artifact");

        model->retryAt(0);
        composer.send();
        QCOMPARE(client.fileSends, 2);
        QCOMPARE(client.payload(), reviewed);
    }

    void accountSwitchBeforeCallbackDoesNotFreeOrLeak()
    {
        FakeClient client;
        client.deferredRead = true;
        client.capturePathBytes = true;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("a.bin"), QByteArray(24, 'a'))));
        auto *model = composer.attachments();
        const QString artifact = model->entries().at(0).artifactPath;
        QVERIFY(!artifact.isEmpty());
        composer.send();
        QCOMPARE(client.fileSends, 1);

        // Account detach clears the caches while the old handle may still be
        // reading its copy.
        composer.discardAllAttachments();
        QVERIFY2(QFileInfo::exists(artifact),
                 "the artifact was freed during an account switch");
        Q_EMIT client.sendsAbandoned();
        QVERIFY2(QFileInfo::exists(artifact),
                 "UI detach freed a source the backend may still read");
        QVERIFY(client.readDeferred());
        QCOMPARE(client.payload(), QByteArray(24, 'a'));
        Q_EMIT client.backendRetired(client.generation);
        QVERIFY2(!QFileInfo::exists(artifact),
                 "the retired backend never released its copy");
        QCOMPARE(model->artifactStoreForTest()->ownedFileCountForTest(), 0);
    }

    void aDelayedReaderKeepsTheArtifactUntilBackendRetirement_data()
    {
        QTest::addColumn<bool>("thread");
        QTest::newRow("room") << false;
        QTest::newRow("inline-thread") << true;
    }

    void aDelayedReaderKeepsTheArtifactUntilBackendRetirement()
    {
        QFETCH(bool, thread);
        FakeClient client;
        client.generation = 11;
        client.deferredRead = true;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        if (thread)
            composer.setThreadTargetRootId(QStringLiteral("$root:example.org"));
        QTemporaryDir dir;
        const QByteArray reviewed = QByteArrayLiteral("reviewed bytes\n")
            + QByteArray(32, 'a');
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("notes.txt"), reviewed)));
        auto *model = composer.attachments();
        const QString oldArtifact = model->entries().at(0).artifactPath;
        QVERIFY(!oldArtifact.isEmpty());

        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.fileSends + client.threadFileSends, 1);
        QCOMPARE(client.threadFileSends, thread ? 1 : 0);
        QCOMPARE(client.payload(), QByteArray());

        // Detach the UI: the reader has not run yet.
        Q_EMIT client.sendsAbandoned();
        QCOMPARE(model->entries().at(0).state, QStringLiteral("unresolved"));
        QVERIFY(!model->entries().at(0).retryable);
        QVERIFY(!model->entries().at(0).error.isEmpty());
        model->retryAt(0);
        composer.send();
        QCOMPARE(client.fileSends + client.threadFileSends, 1);
        QVERIFY2(QFileInfo::exists(oldArtifact),
                 "UI detach removed a source before the reader ran");
        QVERIFY(client.readDeferred());
        QCOMPARE(client.payload(), reviewed);

        // A new session's artifact must survive the old generation's retirement.
        client.generation = 12;
        client.deferredRead = true;
        const QByteArray fresh = QByteArrayLiteral("new session bytes\n");
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("fresh.txt"), fresh)));
        composer.send();
        QCOMPARE(client.fileSends + client.threadFileSends, 2);
        const QString newArtifact = model->entries().at(1).artifactPath;
        QVERIFY(!newArtifact.isEmpty());
        QVERIFY(newArtifact != oldArtifact);

        Q_EMIT client.sendsAbandoned();
        QCOMPARE(model->entries().at(1).state, QStringLiteral("unresolved"));
        Q_EMIT client.backendRetired(11);
        QVERIFY2(!QFileInfo::exists(oldArtifact),
                 "retiring generation 11 left its artifact behind");
        QVERIFY2(QFileInfo::exists(newArtifact),
                 "retiring generation 11 released a newer session's artifact");

        QVERIFY(client.readDeferred());
        QCOMPARE(client.payload(), fresh);
        Q_EMIT client.attachmentQueueFinished(
            client.lastOpId, QStringLiteral("!room:example.org"), true, {},
            true, QStringLiteral("txn-new"));
        QVERIFY(!QFileInfo::exists(newArtifact));
    }

    void dispatchSurvivesComposerDestructionUntilTerminal_data()
    {
        QTest::addColumn<int>("rendition");
        QTest::newRow("artifact") << 0;
        QTest::newRow("stripped-rendition") << 1;
        QTest::newRow("inspected-rendition") << 2;
    }

    void dispatchSurvivesComposerDestructionUntilTerminal()
    {
        QFETCH(int, rendition);
        const bool strip = rendition != 0;
        FakeClient client;
        client.deferredRead = true;
        client.capturePathBytes = true;
        const QString room = QStringLiteral("!room:example.org");
        QTemporaryDir dir;
        const QByteArray original = strip ? jpegWithGps() : QByteArray("reviewed");
        const QByteArray expected = strip
            ? imagemeta::strip(original, imagemeta::modeFromString(QStringLiteral("all"))).bytes
            : original;
        QString artifact;
        {
            MessageComposer composer;
            composer.setClient(&client);
            composer.setRoomId(room);
            composer.setImageMetadataMode(QStringLiteral("all"));
            composer.addAttachment(QUrl::fromLocalFile(writeFile(
                dir, strip ? QStringLiteral("photo.jpg") : QStringLiteral("note.txt"), original)));
            auto *queue = composer.attachments();
            artifact = queue->entries().at(0).artifactPath;
            if (rendition == 2) {
                QSignalSpy inspected(queue, &AttachmentQueueModel::photoInspected);
                QVERIFY(queue->inspectPhoto(0, QStringLiteral("all")));
                QTRY_COMPARE(inspected.size(), 1);
                QVERIFY(!inspected.first()[1].toMap().contains(QStringLiteral("error")));
                QVERIFY(QFileInfo::exists(queue->entries().at(0).reviewedPath));
            }
            composer.send();
            QCOMPARE(client.fileSends, 1);
        }
        QVERIFY(QFileInfo::exists(artifact));
        QVERIFY(client.readDeferred());
        QCOMPARE(client.payload(), expected);
        Q_EMIT client.attachmentQueueFinished(client.lastOpId, room, true, {},
                                               true, QStringLiteral("txn-destroyed-composer"));
        QVERIFY(!QFileInfo::exists(artifact));
        QVERIFY(!QFileInfo::exists(client.deferredPath));
    }

    // A size-variant rendition is captured as its own retained artifact, so a
    // deferred reader still gets the counted rendition bytes after the
    // composer that adopted it is gone.
    void aVariantSendSurvivesComposerDestructionWithTheCountedRendition()
    {
        FakeClient client;
        client.deferredRead = true;
        client.capturePathBytes = true;
        const QString room = QStringLiteral("!room:example.org");
        QTemporaryDir dir;
        const QString path = writeFile(dir, QStringLiteral("photo.jpg"),
                                       gradientJpeg(1200, 800, 95));
        QString renditionArtifact;
        QByteArray renditionBytes;
        {
            MessageComposer composer;
            composer.setClient(&client);
            composer.setRoomId(room);
            composer.setImageMetadataMode(QStringLiteral("keep"));
            composer.addAttachment(QUrl::fromLocalFile(path));
            auto *queue = composer.attachments();
            const QVariantMap applied = applySizeVariantForTest(
                queue, 0, QStringLiteral("balanced"));
            settlePool();
            QVERIFY2(applied.value(QStringLiteral("error")).toString().isEmpty(),
                     qPrintable(applied.value(QStringLiteral("error")).toString()));
            const auto &entry = queue->entries().first();
            QVERIFY(entry.converted);
            QVERIFY(entry.localPath != path);
            renditionBytes = readAll(entry.localPath);
            QVERIFY(!renditionBytes.isEmpty());
            renditionArtifact = entry.artifactPath;
            QVERIFY2(!renditionArtifact.isEmpty(),
                     "the rendition has no retained artifact of its own");
            QCOMPARE(readAll(renditionArtifact), renditionBytes);
            composer.send();
            QCOMPARE(client.fileSends, 1);
            QCOMPARE(client.deferredPath, renditionArtifact);
        }
        QVERIFY(QFileInfo::exists(renditionArtifact));
        QVERIFY(client.readDeferred());
        QCOMPARE(client.payload(), renditionBytes);
        Q_EMIT client.attachmentQueueFinished(client.lastOpId, room, true, {},
                                               true, QStringLiteral("txn-variant"));
        QVERIFY(!QFileInfo::exists(renditionArtifact));
    }

    // The same retention for a plain image edit: the edited rendition's
    // artifact is what a deferred reader receives after destruction.
    void anEditedSendSurvivesComposerDestructionWithTheEditedBytes()
    {
        FakeClient client;
        client.deferredRead = true;
        client.capturePathBytes = true;
        const QString room = QStringLiteral("!room:example.org");
        QTemporaryDir dir;
        const QString path = writeFile(dir, QStringLiteral("wide.jpg"),
                                       gradientJpeg(1200, 400, 95));
        QString editedArtifact;
        QByteArray editedBytes;
        {
            MessageComposer composer;
            composer.setClient(&client);
            composer.setRoomId(room);
            composer.setImageMetadataMode(QStringLiteral("keep"));
            composer.addAttachment(QUrl::fromLocalFile(path));
            auto *queue = composer.attachments();
            const QVariantMap preview = queue->renderImageEdit(
                0, 0.5, 0.0, 1.0, 1.0, 0, false, {});
            QVERIFY(preview.contains(QStringLiteral("url")));
            QVERIFY(queue->commitImageEdit(0));
            const auto &entry = queue->entries().first();
            QVERIFY(entry.converted);
            editedBytes = readAll(entry.localPath);
            QVERIFY(!editedBytes.isEmpty());
            editedArtifact = entry.artifactPath;
            QVERIFY2(!editedArtifact.isEmpty(),
                     "the edited rendition has no retained artifact");
            QCOMPARE(readAll(editedArtifact), editedBytes);
            composer.send();
            QCOMPARE(client.fileSends, 1);
            QCOMPARE(client.deferredPath, editedArtifact);
        }
        QVERIFY(QFileInfo::exists(editedArtifact));
        QVERIFY(client.readDeferred());
        QCOMPARE(client.payload(), editedBytes);
        Q_EMIT client.attachmentQueueFinished(client.lastOpId, room, true, {},
                                               true, QStringLiteral("txn-edited"));
        QVERIFY(!QFileInfo::exists(editedArtifact));
    }

    // A rendition whose retained capture fails is refused at adoption: the
    // apply reports the failure, the entry fails honestly, and no send ever
    // uploads the uncaptured rendition.
    void aSizeVariantWhoseRenditionCaptureFailsIsRefused()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setImageMetadataMode(QStringLiteral("keep"));
        QTemporaryDir dir;
        const QString path = writeFile(dir, QStringLiteral("photo.jpg"),
                                       gradientJpeg(640, 480, 95));
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();
        auto *store = queue->artifactStoreForTest();
        QVERIFY(store);
        store->setShortReadAfterForTest(0);
        const auto applied =
            applySizeVariantForTest(queue, 0, QStringLiteral("balanced"));
        store->setShortReadAfterForTest(-1);
        QVERIFY2(applied.value(QStringLiteral("error")).toString()
                     .contains(QStringLiteral("could not be prepared")),
                 qPrintable(applied.value(QStringLiteral("error"))
                                .toString()));
        const auto &entry = queue->entries().first();
        QCOMPARE(entry.state, QStringLiteral("failed"));
        QVERIFY2(entry.error.contains(
                     QStringLiteral("could not be prepared")),
                 qPrintable(entry.error));
        QVERIFY(!entry.sendRequested);
        QCOMPARE(entry.localPath, path);
        QVERIFY(!entry.converted);
        QVERIFY(!entry.artifactPath.isEmpty());

        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.fileSends, 0);
    }

    // The background adoption path must announce the failure like any other
    // preparation: entryPrepared fires even though the failed choice cleared
    // the queued send, so a waiting pump never stalls on a dead row.
    void aBackgroundSizeVariantWhoseCaptureFailsNotifiesTheFailure()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setImageMetadataMode(QStringLiteral("keep"));
        QTemporaryDir dir;
        const QString path = writeFile(dir, QStringLiteral("photo.jpg"),
                                       largeJpegWithGps());
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();
        auto *store = queue->artifactStoreForTest();
        QVERIFY(store);
        QSignalSpy applied(queue, SIGNAL(sizeVariantApplied(int, QString)));
        QSignalSpy prepared(queue, SIGNAL(entryPrepared(int)));

        store->setShortReadAfterForTest(0);
        const QVariantMap pending = applySizeVariantForTest(
            queue, 0, QStringLiteral("balanced"));
        QVERIFY2(pending.value(QStringLiteral("pending")).toBool(),
                 qPrintable(pending.value(QStringLiteral("error"))
                                .toString()));
        settlePool();
        store->setShortReadAfterForTest(-1);

        QCOMPARE(applied.count(), 1);
        QVERIFY2(applied.at(0).at(1).toString().contains(
                     QStringLiteral("could not be prepared")),
                 qPrintable(applied.at(0).at(1).toString()));
        QVERIFY2(prepared.count() >= 1,
                 "the failed background choice never notified entryPrepared");
        const auto &entry = queue->entries().first();
        QCOMPARE(entry.state, QStringLiteral("failed"));
        QVERIFY(!entry.sendRequested);

        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.fileSends, 0);
    }

    // A >16 MiB capture still in flight when a size variant adopts must
    // resolve into the kept pre-variant snapshot when it finishes, so
    // restoring Original sends the completed reviewed bytes.
    void restoringOriginalResolvesACaptureFinishedAfterTheVariantAdopted()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setImageMetadataMode(QStringLiteral("keep"));
        QTemporaryDir dir;
        const QByteArray original =
            rotatedJpeg(6) + QByteArray(17 * 1024 * 1024, 'p');
        const QString path =
            writeFile(dir, QStringLiteral("photo.jpg"), original);
        auto *queue = composer.attachments();
        AttachmentArtifactStore *store = queue->artifactStoreForTest();
        QSemaphore entered;
        QSemaphore release;
        bool held = false;
        store->setChunkHookForTest([&](qint64) {
            if (held)
                return;
            held = true;
            entered.release();
            release.acquire();
        });
        const auto unblock = qScopeGuard([&] {
            release.release();
            store->setChunkHookForTest({});
        });

        composer.addAttachment(QUrl::fromLocalFile(path));
        QVERIFY(entered.tryAcquire(1, 10000));
        QVERIFY(queue->entries().at(0).artifactPending);

        const QVariantMap applied = applySizeVariantForTest(
            queue, 0, QStringLiteral("balanced"));
        QVERIFY2(applied.value(QStringLiteral("error")).toString().isEmpty(),
                 qPrintable(applied.value(QStringLiteral("error")).toString()));
        release.release();
        store->setChunkHookForTest({});
        settlePool();
        QTRY_VERIFY_WITH_TIMEOUT(queue->entries().at(0).converted, 20000);
        QVERIFY(!queue->entries().at(0).preVariantArtifactId.isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(
            !queue->entries().at(0).preVariantArtifactPath.isEmpty(), 20000);

        const QVariantMap restored = applySizeVariantForTest(
            queue, 0, QStringLiteral("original"));
        QVERIFY2(restored.value(QStringLiteral("error")).toString().isEmpty(),
                 qPrintable(restored.value(QStringLiteral("error"))
                                .toString()));
        const auto &entry = queue->entries().first();
        QVERIFY(!entry.converted);
        QVERIFY(!entry.artifactPath.isEmpty());
        QVERIFY(entry.artifactRevision > 0);
        QVERIFY2(QFileInfo::exists(entry.artifactPath),
                 "the restored artifact is the pending capture, not a path");
        QCOMPARE(readAll(entry.artifactPath), original);

        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.payload(), original);
    }

    // The same pending capture, finished while the entry is parked in
    // another room's tray: the taken-artifact lookup must still resolve it
    // into the kept pre-variant snapshot.
    void restoringOriginalResolvesACaptureFinishedWhileParked()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setImageMetadataMode(QStringLiteral("keep"));
        QTemporaryDir dir;
        const QByteArray original =
            rotatedJpeg(6) + QByteArray(17 * 1024 * 1024, 'p');
        const QString path =
            writeFile(dir, QStringLiteral("photo.jpg"), original);
        auto *queue = composer.attachments();
        AttachmentArtifactStore *store = queue->artifactStoreForTest();
        QSemaphore entered;
        QSemaphore release;
        bool held = false;
        store->setChunkHookForTest([&](qint64) {
            if (held)
                return;
            held = true;
            entered.release();
            release.acquire();
        });
        const auto unblock = qScopeGuard([&] {
            release.release();
            store->setChunkHookForTest({});
        });

        composer.addAttachment(QUrl::fromLocalFile(path));
        QVERIFY(entered.tryAcquire(1, 10000));
        QVERIFY(queue->entries().at(0).artifactPending);

        const QVariantMap applied = applySizeVariantForTest(
            queue, 0, QStringLiteral("balanced"));
        QVERIFY2(applied.value(QStringLiteral("error")).toString().isEmpty(),
                 qPrintable(applied.value(QStringLiteral("error")).toString()));
        settlePool();
        QTRY_VERIFY_WITH_TIMEOUT(queue->entries().at(0).converted, 20000);
        QVERIFY(!queue->entries().at(0).preVariantArtifactId.isEmpty());
        QVERIFY(queue->entries().at(0).preVariantArtifactPath.isEmpty());

        composer.setRoomId(QStringLiteral("!other:example.org"));
        QCOMPARE(queue->rowCount(), 0);
        QSignalSpy taken(queue,
                         SIGNAL(takenEntryPrepared()));
        release.release();
        store->setChunkHookForTest({});
        settlePool();
        QTRY_VERIFY_WITH_TIMEOUT(taken.count() >= 1, 20000);

        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTRY_COMPARE_WITH_TIMEOUT(queue->rowCount(), 1, 20000);
        QTRY_VERIFY_WITH_TIMEOUT(
            !queue->entries().at(0).preVariantArtifactPath.isEmpty(), 20000);

        const QVariantMap restored = applySizeVariantForTest(
            queue, 0, QStringLiteral("original"));
        QVERIFY2(restored.value(QStringLiteral("error")).toString().isEmpty(),
                 qPrintable(restored.value(QStringLiteral("error"))
                                .toString()));
        const auto &entry = queue->entries().first();
        QVERIFY(!entry.converted);
        QVERIFY2(!entry.artifactPath.isEmpty(),
                 "the parked capture never resolved into the original");
        QVERIFY(entry.artifactRevision > 0);
        QVERIFY2(QFileInfo::exists(entry.artifactPath),
                 "the restored artifact path does not exist");
        QCOMPARE(readAll(entry.artifactPath), original);

        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.payload(), original);
    }

    void independentClientsWithSameGenerationRetireIndependently()
    {
        FakeClient first;
        FakeClient second;
        first.generation = second.generation = 21;
        first.deferredRead = second.deferredRead = true;
        QTemporaryDir dir;
        MessageComposer a;
        MessageComposer b;
        a.setClient(&first);
        b.setClient(&second);
        a.setRoomId(QStringLiteral("!room:example.org"));
        b.setRoomId(QStringLiteral("!room:example.org"));
        a.addAttachment(QUrl::fromLocalFile(writeFile(dir, QStringLiteral("a.txt"), "first")));
        b.addAttachment(QUrl::fromLocalFile(writeFile(dir, QStringLiteral("b.txt"), "second")));
        a.send();
        b.send();
        QCOMPARE(first.fileSends, 1);
        QCOMPARE(second.fileSends, 1);
        Q_EMIT first.sendsAbandoned();
        Q_EMIT second.sendsAbandoned();
        Q_EMIT first.backendRetired(21);
        QVERIFY(!QFileInfo::exists(first.deferredPath));
        QVERIFY(second.readDeferred());
        QCOMPARE(second.lastPathBytes, QByteArray("second"));
        Q_EMIT second.backendRetired(21);
        QVERIFY(!QFileInfo::exists(second.deferredPath));
    }

    void retirementWorkerOwnsSourceWithoutGuiCallback()
    {
        auto client = std::make_unique<FakeClient>();
        client->generation = 42;
        client->deferredRead = true;
        QTemporaryDir dir;
        {
            MessageComposer composer;
            composer.setClient(client.get());
            composer.setRoomId(QStringLiteral("!room:example.org"));
            composer.addAttachment(QUrl::fromLocalFile(writeFile(
                dir, QStringLiteral("note.txt"), "worker bytes")));
            composer.send();
            QCOMPARE(client->fileSends, 1);
            Q_EMIT client->sendsAbandoned();
        }
        const QString path = client->deferredPath;
        auto retiring = client->takeAttachmentSources(42);
        QCOMPARE(retiring.size(), 1);
        client.reset();
        QByteArray bytes;
        std::thread worker([retiring = std::move(retiring), path, &bytes]() mutable {
            bytes = readAll(path);
            retiring.clear();
        });
        worker.join();
        QCOMPARE(bytes, QByteArray("worker bytes"));
        QVERIFY(!QFileInfo::exists(path));
    }

    void aSymlinkSourceRetargetedAfterReviewStillSendsTheReviewedBytes()
    {
#ifdef Q_OS_UNIX
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray reviewed = QByteArrayLiteral("reviewed target\n")
            + QByteArray(20, 'a');
        const QString target =
            writeFile(dir, QStringLiteral("target.bin"), reviewed);
        const QString other =
            writeFile(dir, QStringLiteral("other.bin"), QByteArray(30, 'b'));
        const QString link = dir.filePath(QStringLiteral("link.bin"));
        QVERIFY(::symlink(QFile::encodeName(target).constData(),
                          QFile::encodeName(link).constData()) == 0);
        composer.addAttachment(QUrl::fromLocalFile(link));
        QVERIFY(QFile::remove(link));
        QVERIFY(::symlink(QFile::encodeName(other).constData(),
                          QFile::encodeName(link).constData()) == 0);

        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.payload(), reviewed);
#endif
    }

    void anInPlaceMutationAfterReviewStillSendsTheReviewedBytes()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray reviewed(48, 'a');
        const QString path =
            writeFile(dir, QStringLiteral("payload.bin"), reviewed);
        composer.addAttachment(QUrl::fromLocalFile(path));
        QFile mutated(path);
        QVERIFY(mutated.open(QIODevice::ReadWrite));
        QCOMPARE(mutated.write(QByteArray(48, 'b')), qint64(48));
        mutated.close();
        QCOMPARE(QFileInfo(path).size(), qint64(reviewed.size()));

        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.payload(), reviewed);
    }

    void anUnreadableSourceAfterReviewStillSendsTheReviewedBytes()
    {
#ifdef Q_OS_UNIX
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray reviewed = QByteArrayLiteral("reviewed bytes\n");
        const QString path =
            writeFile(dir, QStringLiteral("notes.txt"), reviewed);
        composer.addAttachment(QUrl::fromLocalFile(path));
        const QFileDevice::Permissions before =
            QFileInfo(path).permissions();
        const auto restore = qScopeGuard([path, before] {
            QFile::setPermissions(path, before);
        });
        QVERIFY(QFile::setPermissions(path, QFileDevice::Permissions()));

        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.payload(), reviewed);
#endif
    }

    void aMisleadingExtensionDoesNotChangeTheSentMime()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("actually-text.png"),
                      QByteArrayLiteral("plain text, not a picture\n"))));
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.lastMime, QStringLiteral("text/plain"));
    }

    void aSourceRemovedAfterAcceptedEnqueueLeavesNoArtifact()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QString path =
            writeFile(dir, QStringLiteral("notes.txt"), QByteArrayLiteral("x\n"));
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *model = composer.attachments();
        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.fileSends, 1);
        Q_EMIT client.attachmentQueueFinished(
            client.lastOpId, QStringLiteral("!room:example.org"), true, {},
            true, QStringLiteral("txn-source-gone"));
        QVERIFY(QFile::remove(path));
        QCOMPARE(model->rowCount(), 0);
        QCOMPARE(model->artifactStoreForTest()->ownedFileCountForTest(), 0);
    }

    void aPastedImageBytesAreTheReviewedBytes()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QVERIFY(composer.attachments()
                    ->addImageData(tinyPng(), QStringLiteral("image/png"), 1, 1)
                    .isEmpty());

        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.byteSends, 1);
        QCOMPARE(client.payload(), tinyPng());
    }

    void anAttachmentSentWhileReplyingCarriesTheReplyAndSpendsIt()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));

        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("photo.png"), tinyPng())));
        composer.beginReply(QStringLiteral("$target:example.org"),
                            QStringLiteral("Alice"), QStringLiteral("hello"),
                            QString());
        QVERIFY(composer.isReplying());

        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.lastReplyTo, QStringLiteral("$target:example.org"));
        QVERIFY(!composer.isReplying());
        QVERIFY(composer.replyingToEventId().isEmpty());
    }

    void anAttachmentSentWithoutAReplyIsPlain()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("photo.png"), tinyPng())));
        client.lastReplyTo = QStringLiteral("stale");
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QVERIFY(client.lastReplyTo.isEmpty());
    }

    void theMetadataModeDefaultsToLocationAndNeverFallsToKeep()
    {
        MessageComposer composer;
        QCOMPARE(composer.imageMetadataMode(), QStringLiteral("location"));
        composer.setImageMetadataMode(QStringLiteral("keep"));
        QCOMPARE(composer.imageMetadataMode(), QStringLiteral("keep"));
        composer.setImageMetadataMode(QStringLiteral("from-the-future"));
        QCOMPARE(composer.imageMetadataMode(), QStringLiteral("location"));
    }

    void aPickedPhotoIsSentWithoutItsLocationAndTheOriginalIsUntouched()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray original = jpegWithGps();
        const QString path =
            writeFile(dir, QStringLiteral("holiday.jpg"), original);
        QVERIFY(original.contains(kGpsMarker));
        composer.addAttachment(QUrl::fromLocalFile(path));
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QVERIFY(client.lastFilePath != path);
        QCOMPARE(QFileInfo(client.lastFilePath).fileName(),
                 QStringLiteral("holiday.jpg"));
        const QByteArray sent = readAll(client.lastFilePath);
        QVERIFY(!sent.isEmpty());
        QVERIFY(!sent.contains(kGpsMarker));
        QVERIFY(!imagemeta::containsLocation(sent));
        QImage image;
        QVERIFY(image.loadFromData(sent));
        QCOMPARE(readAll(path), original);

        const QString copy = client.lastFilePath;
        Q_EMIT client.attachmentQueueFinished(
            client.lastOpId, QStringLiteral("!room:example.org"), true,
            QString(), true, QStringLiteral("txn-test"));
        QVERIFY(!QFileInfo::exists(copy));
    }

    void keepSendsTheOriginalFileUntouched()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setImageMetadataMode(QStringLiteral("keep"));
        QTemporaryDir dir;
        const QString path =
            writeFile(dir, QStringLiteral("holiday.jpg"), jpegWithGps());
        composer.addAttachment(QUrl::fromLocalFile(path));
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QVERIFY(client.lastFilePath != path);
        QCOMPARE(readAll(client.lastFilePath), readAll(path));
    }

    void removeAllAlsoDropsTheRestOfTheExif()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setImageMetadataMode(QStringLiteral("all"));
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("holiday.jpg"), jpegWithGps())));
        composer.send();
        QCOMPARE(client.fileSends, 1);
        const QByteArray sent = readAll(client.lastFilePath);
        QVERIFY(!sent.contains("Exif"));
    }

    void aPastedPhotoIsStrippedToo()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        const QByteArray original = jpegWithGps();
        QVERIFY(composer.attachments()->addImageData(
                    original, QStringLiteral("image/jpeg"), 16, 16)
                    .isEmpty());
        composer.send();
        QCOMPARE(client.byteSends, 1);
        QVERIFY(!client.lastBytes.isEmpty());
        QVERIFY(!client.lastBytes.contains(kGpsMarker));
        QVERIFY(client.lastBytes.size() <= original.size());
    }

    void aPhotoWhoseMetadataCannotBeRemovedIsNotSent()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        QByteArray broken = jpegWithGps();
        broken.chop(20);
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("broken.jpg"), broken)));
        composer.send();
        QCOMPARE(client.fileSends, 0);
        QCOMPARE(composer.attachments()->entries().size(), 1);
        QCOMPARE(composer.attachments()->entries().first().state,
                 QStringLiteral("failed"));
        composer.setImageMetadataMode(QStringLiteral("keep"));
        composer.attachments()->retryAt(0);
        composer.send();
        QCOMPARE(client.fileSends, 1);
    }

    void nonImagesAreNotTouched()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QString doc =
            writeFile(dir, QStringLiteral("doc.bin"), QByteArray(16, 'a'));
        composer.addAttachment(QUrl::fromLocalFile(doc));
        composer.send();
        QVERIFY(client.lastFilePath != doc);
        QCOMPARE(readAll(client.lastFilePath), QByteArray(16, 'a'));
    }

    void aCaptionedAttachmentKeepsItsCaptionAndItsReply()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setSendTextAsCaption(true);
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("photo.png"), tinyPng())));
        composer.beginReply(QStringLiteral("$target:example.org"),
                            QStringLiteral("Alice"), QStringLiteral("hello"),
                            QString());
        composer.setText(QStringLiteral("look at this"));

        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.lastCaption, QStringLiteral("look at this"));
        QCOMPARE(client.lastReplyTo, QStringLiteral("$target:example.org"));
    }

    void sendLaterNeverCaptionsARowAnEarlierSendAlreadyTook()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setSendTextAsCaption(true);
        QTemporaryDir dir;
        for (const char *name : { "a.png", "b.png" })
            composer.addAttachment(QUrl::fromLocalFile(
                writeFile(dir, QLatin1String(name), tinyPng())));
        composer.send();
        // a.png is out; b.png waits behind it as part of that earlier Send.
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(composer.attachments()->rowCount(), 2);
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("c.png"), tinyPng())));

        const QVariantMap prepared = composer.prepareAttachmentsForSchedule(
            QStringLiteral("!room:example.org"), QStringLiteral("later"), {});
        const QVariantList media = prepared.value(QStringLiteral("media")).toList();
        QCOMPARE(media.size(), 1);
        QCOMPARE(client.scheduledCaptions, QStringList{ QStringLiteral("later") });
        QVERIFY(prepared.value(QStringLiteral("captioned")).toBool());

        Q_EMIT client.attachmentQueueFinished(
            client.lastOpId, QStringLiteral("!room:example.org"), true, {}, true, QStringLiteral("txn-test"));
        QCOMPARE(client.fileSends, 2);
        QCOMPARE(client.lastCaption, QString());
    }

    void anInlineThreadAttachmentTakesTheTextAsItsCaption()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setSendTextAsCaption(true);
        composer.setThreadTargetRootId(QStringLiteral("$root:example.org"));
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("photo.png"), tinyPng())));
        composer.setText(QStringLiteral("look at this"));

        composer.send();
        QCOMPARE(client.threadFileSends, 1);
        QCOMPARE(client.lastThreadRoot, QStringLiteral("$root:example.org"));
        QCOMPARE(client.lastCaption, QStringLiteral("look at this"));
        QCOMPARE(composer.text(), QString());
    }

    void aRoomOnlyMentionStillTakesTheCaption()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setSendTextAsCaption(true);
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("photo.png"), tinyPng())));

        QVERIFY(composer.takeTextAsCaption(
            QStringLiteral("@room look at this"),
            QStringList{ QStringLiteral("@room") }));
        QCOMPARE(composer.attachments()->entries().first().caption,
                 QStringLiteral("@room look at this"));
        QVERIFY(!composer.takeTextAsCaption(
            QStringLiteral("hi @alice"),
            QStringList{ QStringLiteral("@alice:example.org") }));
    }

    void anAttachmentTakesARoomMentionAsItsCaption()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setSendTextAsCaption(true);
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("photo.png"), tinyPng())));
        composer.setText(QStringLiteral("@room look at this"));

        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.lastCaption, QStringLiteral("@room look at this"));
        QCOMPARE(composer.text(), QString());
    }

    void aPastedImageInAReplyOrThreadIsOneCaptionedEvent()
    {
        for (const QString &root : { QString(), QStringLiteral("$root:example.org") }) {
            FakeClient client;
            client.captionedBytes = true;
            MessageComposer composer;
            composer.setClient(&client);
            composer.setRoomId(QStringLiteral("!room:example.org"));
            composer.setSendTextAsCaption(true);
            composer.setThreadTargetRootId(root);
            QVERIFY(composer.attachments()->addImageData(
                        tinyPng(), QStringLiteral("image/png"), 1, 1).isEmpty());
            composer.beginReply(QStringLiteral("$target:example.org"),
                                QStringLiteral("Alice"), QStringLiteral("hello"),
                                QString(), root);
            composer.setText(QStringLiteral("look at this"));
            composer.send();
            QCOMPARE(client.captionedByteSends, 1);
            QCOMPARE(client.byteSends, 0);
            QCOMPARE(client.lastCaptionedRoot, root);
            QCOMPARE(client.lastCaption, QStringLiteral("look at this"));
            QCOMPARE(client.lastReplyTo, QStringLiteral("$target:example.org"));
            QCOMPARE(composer.text(), QString());
        }
    }

    // A backend without the captioned bytes send keeps the text as its own
    // reply rather than losing either.
    void aPastedImageInAReplyKeepsItsTextSeparate()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setSendTextAsCaption(true);
        QVERIFY(composer.attachments()->addImageData(
                    tinyPng(), QStringLiteral("image/png"), 1, 1).isEmpty());
        composer.beginReply(QStringLiteral("$target:example.org"),
                            QStringLiteral("Alice"), QStringLiteral("hello"),
                            QString());
        composer.setText(QStringLiteral("look at this"));
        composer.send();
        QCOMPARE(client.byteSends, 1);
        QCOMPARE(client.lastReplyTo, QStringLiteral("$target:example.org"));
    }

    void aVideoThatWaitsForItsPosterStillCarriesTheReply()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QString capturedTag;
        composer.attachments()->setPosterRequestHook(
            [&capturedTag](const QString &tag, const QString &) {
                capturedTag = tag;
            });
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("clip.mp4"), tinyMp4Header())));
        QVERIFY(!capturedTag.isEmpty());
        composer.beginReply(QStringLiteral("$target:example.org"),
                            QStringLiteral("Alice"), QStringLiteral("hello"),
                            QString());

        composer.send();
        QCOMPARE(client.videoSends, 0);
        QVERIFY(!composer.isReplying());

        composer.attachments()->applyPoster(capturedTag, tinyJpeg(),
                                            QSize(320, 180), QSize(1920, 1080),
                                            4200);
        QCOMPARE(client.videoSends, 1);
        QCOMPARE(client.lastReplyTo, QStringLiteral("$target:example.org"));
    }

    void aClipboardImageAndAVoiceMessageCarryTheReplyToo()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QVERIFY(composer.attachments()->addImageData(
                    tinyPng(), QStringLiteral("image/png"), 1, 1).isEmpty());
        composer.beginReply(QStringLiteral("$bytes:example.org"),
                            QStringLiteral("Alice"), QStringLiteral("hello"),
                            QString());
        composer.send();
        QCOMPARE(client.byteSends, 1);
        QCOMPARE(client.lastReplyTo, QStringLiteral("$bytes:example.org"));

        QTemporaryDir dir;
        const QString rec =
            writeFile(dir, QStringLiteral("rec.ogg"), QByteArray(32, 'v'));
        composer.beginReply(QStringLiteral("$voice:example.org"),
                            QStringLiteral("Alice"), QStringLiteral("hello"),
                            QString());
        composer.setText(QStringLiteral("draft stays"));
        composer.sendVoiceMessage(rec, QStringLiteral("audio/ogg"), 1200,
                                  QVariantList{ 10, 20, 30 });
        QCOMPARE(client.voiceSends, 1);
        QCOMPARE(client.lastReplyTo, QStringLiteral("$voice:example.org"));
        QVERIFY(!composer.isReplying());
        QCOMPARE(composer.text(), QStringLiteral("draft stays"));
    }

    void aClipboardImageTakesTheTextAsItsCaption()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setSendTextAsCaption(true);
        QVERIFY(composer.attachments()->addImageData(
                    tinyPng(), QStringLiteral("image/png"), 1, 1).isEmpty());
        composer.setText(QStringLiteral("look at this"));
        composer.send();
        QCOMPARE(client.roomBytesSends, 1);
        QCOMPARE(client.byteSends, 0);
        QCOMPARE(client.lastCaption, QStringLiteral("look at this"));
    }

    void failedDispatchIsRetryable()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));

        QTemporaryDir dir;
        const QString path =
            writeFile(dir, QStringLiteral("doc.bin"), QByteArray(16, 'a'));
        composer.addAttachment(QUrl::fromLocalFile(path));
        composer.send();
        QCOMPARE(client.fileSends, 1);

        Q_EMIT client.attachmentQueueFinished(
            client.lastOpId, QStringLiteral("!room:example.org"), false,
            QStringLiteral("rejected"));
        QCOMPARE(composer.attachments()->rowCount(), 1);
        const QModelIndex idx = composer.attachments()->index(0, 0);
        QCOMPARE(composer.attachments()
                     ->data(idx, AttachmentQueueModel::StateRole).toString(),
                 QStringLiteral("failed"));

        composer.attachments()->retryAt(0);
        composer.send();
        QCOMPARE(client.fileSends, 2);
    }

    void audioSendCarriesItsDecodedDuration()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));

        QString capturedTag;
        composer.attachments()->setPosterRequestHook(
            [&capturedTag](const QString &tag, const QString &path) {
                QVERIFY(!path.isEmpty());
                capturedTag = tag;
            });

        QTemporaryDir dir;
        const QString path = writeFile(dir, QStringLiteral("song.mp3"),
                                       QByteArray("ID3\x03\x00\x00\x00", 7)
                                           + QByteArray(64, '\x00'));
        composer.addAttachment(QUrl::fromLocalFile(path));
        QCOMPARE(composer.attachments()->rowCount(), 1);
        QVERIFY2(!capturedTag.isEmpty(),
                 "an audio attachment was never decoded, so nothing could "
                 "have learned its duration");

        composer.attachments()->applyPoster(capturedTag, {}, {}, {}, 185000);
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.lastDurationMs, 185000);
    }

    void audioThatCannotBeDecodedStillSends()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QString capturedTag;
        composer.attachments()->setPosterRequestHook(
            [&capturedTag](const QString &tag, const QString &) {
                capturedTag = tag;
            });
        QTemporaryDir dir;
        const QString path = writeFile(dir, QStringLiteral("broken.ogg"),
                                       QByteArray("not really ogg"));
        composer.addAttachment(QUrl::fromLocalFile(path));
        composer.attachments()->applyPoster(capturedTag, {}, {}, {}, 0);
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.lastDurationMs, 0);
    }

    void videoSendCarriesExtractedPoster()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));

        QString capturedTag;
        composer.attachments()->setPosterRequestHook(
            [&capturedTag](const QString &tag, const QString &path) {
                QVERIFY(!path.isEmpty());
                capturedTag = tag;
            });

        QTemporaryDir dir;
        const QString path =
            writeFile(dir, QStringLiteral("clip.mp4"), tinyMp4Header());
        composer.addAttachment(QUrl::fromLocalFile(path));
        QCOMPARE(composer.attachments()->rowCount(), 1);
        QCOMPARE(composer.attachments()
                     ->data(composer.attachments()->index(0, 0),
                            AttachmentQueueModel::MimeRole)
                     .toString(),
                 QStringLiteral("video/mp4"));
        QVERIFY(!capturedTag.isEmpty());

        composer.send();
        QCOMPARE(client.videoSends, 0);
        QCOMPARE(client.fileSends, 0);

        const QByteArray poster = tinyJpeg();
        QVERIFY(!poster.isEmpty());
        composer.attachments()->applyPoster(capturedTag, poster, QSize(320, 180),
                                            QSize(1920, 1080), 4200);

        QCOMPARE(client.videoSends, 1);
        QCOMPARE(client.fileSends, 0);
        QCOMPARE(client.lastMime, QStringLiteral("video/mp4"));
        QCOMPARE(client.lastThumbnail, poster);
        QCOMPARE(client.lastThumbWidth, 320);
        QCOMPARE(client.lastThumbHeight, 180);
        QCOMPARE(client.lastVideoWidth, 1920);
        QCOMPARE(client.lastVideoHeight, 1080);
        QCOMPARE(client.lastDurationMs, 4200);
        QCOMPARE(client.lastThumbWidth * client.lastVideoHeight,
                 client.lastThumbHeight * client.lastVideoWidth);
    }

    void removingAnAttachmentCancelsItsPosterJobAndParkingDoesNot()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        AttachmentQueueModel *model = composer.attachments();
        QStringList requested;
        QStringList cancelled;
        model->setPosterRequestHook(
            [&requested](const QString &tag, const QString &) { requested.append(tag); });
        model->setPosterCancelHook(
            [&cancelled](const QString &tag) { cancelled.append(tag); });

        QTemporaryDir dir;
        for (int i = 0; i < 5; ++i)
            composer.addAttachment(QUrl::fromLocalFile(writeFile(
                dir, QStringLiteral("clip%1.mp4").arg(i), tinyMp4Header())));
        QCOMPARE(model->rowCount(), 5);
        QCOMPARE(requested.size(), 5);
        const QStringList tags = requested;

        model->applyPoster(tags.at(4), {}, {}, {}, 1000);
        model->removeAt(4);
        model->removeAt(0);
        model->removeAt(0);
        QCOMPARE(cancelled, (QStringList{tags.at(0), tags.at(1)}));

        const QList<AttachmentQueueModel::Entry> taken = model->takeAll();
        QCOMPARE(taken.size(), 2);
        QCOMPARE(cancelled.size(), 2);
        model->restoreEntries(taken);
        QCOMPARE(cancelled.size(), 2);
        QCOMPARE(requested.mid(5), (QStringList{tags.at(2), tags.at(3)}));

        composer.discardAllAttachments();
        QCOMPARE(model->rowCount(), 0);
        QCOMPARE(cancelled, (QStringList{tags.at(0), tags.at(1), tags.at(2), tags.at(3)}));
    }

    void videoSendsWithoutPosterWhenExtractionFails()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));

        QString capturedTag;
        composer.attachments()->setPosterRequestHook(
            [&capturedTag](const QString &tag, const QString &) {
                capturedTag = tag;
            });

        QTemporaryDir dir;
        const QString path =
            writeFile(dir, QStringLiteral("broken.mp4"), tinyMp4Header());
        composer.addAttachment(QUrl::fromLocalFile(path));
        composer.send();
        QCOMPARE(client.videoSends, 0);

        composer.attachments()->applyPoster(capturedTag, {}, {}, {}, 0);

        QCOMPARE(client.videoSends, 1);
        QVERIFY(client.lastThumbnail.isEmpty());
        QCOMPARE(client.lastThumbWidth, 0);
        QCOMPARE(client.lastThumbHeight, 0);
        QCOMPARE(client.lastVideoWidth, 0);
        QCOMPARE(client.lastVideoHeight, 0);
        QCOMPARE(client.lastDurationMs, 0);
    }

    void posterWithoutSendRequestDoesNotDispatch()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));

        QString capturedTag;
        composer.attachments()->setPosterRequestHook(
            [&capturedTag](const QString &tag, const QString &) {
                capturedTag = tag;
            });

        QTemporaryDir dir;
        const QString path =
            writeFile(dir, QStringLiteral("clip.mp4"), tinyMp4Header());
        composer.addAttachment(QUrl::fromLocalFile(path));

        composer.attachments()->applyPoster(capturedTag, tinyJpeg(),
                                            QSize(64, 36), QSize(640, 360), 1000);
        QCOMPARE(client.videoSends, 0);
        QCOMPARE(composer.attachments()->rowCount(), 1);

        composer.send();
        QCOMPARE(client.videoSends, 1);

        composer.attachments()->applyPoster(capturedTag, tinyJpeg(),
                                            QSize(64, 36), QSize(640, 360), 1000);
        QCOMPARE(client.videoSends, 1);
    }

    void posterForRemovedEntryIsIgnored()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.attachments()->setPosterRequestHook(
            [](const QString &, const QString &) {});

        QTemporaryDir dir;
        const QString path =
            writeFile(dir, QStringLiteral("clip.mp4"), tinyMp4Header());
        composer.addAttachment(QUrl::fromLocalFile(path));
        composer.attachments()->removeAt(0);
        QCOMPARE(composer.attachments()->rowCount(), 0);

        composer.attachments()->applyPoster(QStringLiteral("send:1"), tinyJpeg(),
                                            QSize(64, 36), QSize(640, 360), 1000);
        QCOMPARE(client.videoSends, 0);
    }

    void nonVideoAttachmentsNeverRequestAPoster()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));

        int posterRequests = 0;
        composer.attachments()->setPosterRequestHook(
            [&posterRequests](const QString &, const QString &) {
                ++posterRequests;
            });

        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("photo.png"), tinyPng())));
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("doc.bin"), QByteArray(16, 'a'))));
        QCOMPARE(posterRequests, 0);

        composer.send();
        QCOMPARE(posterRequests, 0);
        QCOMPARE(client.fileSends, 1);
        Q_EMIT client.attachmentQueueFinished(
            client.lastOpId, QStringLiteral("!room:example.org"), true, {}, true, QStringLiteral("txn-test"));
        QCOMPARE(client.fileSends, 2);
        QCOMPARE(client.videoSends, 0);
    }

    void staleCompletionIsIgnored()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));

        QTemporaryDir dir;
        const QString path =
            writeFile(dir, QStringLiteral("doc.bin"), QByteArray(16, 'a'));
        composer.addAttachment(QUrl::fromLocalFile(path));
        composer.send();

        Q_EMIT client.attachmentQueueFinished(
            9999, QStringLiteral("!room:example.org"), true, {}, true, QStringLiteral("txn-test"));
        QCOMPARE(composer.attachments()->rowCount(), 1);
    }

    void roomSwitchAndLogoutClearQueue()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!a:example.org"));

        QTemporaryDir dir;
        const QString path =
            writeFile(dir, QStringLiteral("doc.bin"), QByteArray(16, 'a'));
        composer.addAttachment(QUrl::fromLocalFile(path));
        QCOMPARE(composer.attachments()->rowCount(), 1);

        composer.setRoomId(QStringLiteral("!b:example.org"));
        QCOMPARE(composer.attachments()->rowCount(), 0);

        composer.addAttachment(QUrl::fromLocalFile(path));
        QCOMPARE(composer.attachments()->rowCount(), 1);
        client.logout();
        QCOMPARE(composer.attachments()->rowCount(), 0);
    }

    void pastedImageDataQueuesWithoutTempFile()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));

        const QString reason = composer.attachments()->addImageData(
            tinyPng(), QStringLiteral("image/png"), 1, 1);
        QVERIFY(reason.isEmpty());
        QCOMPARE(composer.attachments()->rowCount(), 1);

        composer.send();
        QCOMPARE(client.byteSends, 1);
        QCOMPARE(client.lastFilename, QStringLiteral("pasted-image.png"));
        QCOMPARE(client.lastMime, QStringLiteral("image/png"));
    }

    void init() { lightning::svgraster::hooks() = {}; }
    void cleanup()
    {
        lightning::svgraster::hooks() = {};
    }

    void svgScreenRefusesAnythingThatReachesOutsideTheDocument()
    {
        using lightning::svgraster::screen;
        const QByteArray head =
            "<svg xmlns=\"http://www.w3.org/2000/svg\" "
            "xmlns:xlink=\"http://www.w3.org/1999/xlink\" width=\"10\" "
            "height=\"10\">";
        const QByteArray tail = "</svg>";
        const auto wrap = [&](const QByteArray &body) {
            return head + body + tail;
        };

        const QList<std::pair<QByteArray, QString>> refused = {
            { wrap("<image href=\"/home/user/private.png\"/>"),
              QStringLiteral("external_image") },
            { wrap("<image xlink:href=\"data:image/png;base64,AAAA\"/>"),
              QStringLiteral("external_image") },
            { wrap("<s:image xmlns:s=\"http://www.w3.org/2000/svg\" "
                   "href=\"private.png\"/>"),
              QStringLiteral("external_image") },
            { wrap("<filter id=\"f\"><feImage href=\"private.png\"/></filter>"),
              QStringLiteral("external_image") },
            { wrap("<use xlink:href=\"other.svg#a\"/>"),
              QStringLiteral("external_reference") },
            { wrap("<font-face><font-face-src><font-face-uri "
                   "xlink:href=\"font.svg\"/></font-face-src></font-face>"),
              QStringLiteral("external_reference") },
            { wrap("<rect fill=\"url(pattern.png)\"/>"),
              QStringLiteral("external_reference") },
            { wrap("<rect style=\"fill: url( 'file:///x.png' )\"/>"),
              QStringLiteral("external_reference") },
            { wrap("<style>@import 'x.css';</style>"),
              QStringLiteral("external_reference") },
            { wrap("<style><![CDATA[rect { fill: url(x.png) }]]></style>"),
              QStringLiteral("external_reference") },
            { wrap("<style>rect {}<x/>@import 'x.css';</style>"),
              QStringLiteral("external_reference") },
            { QByteArray("<!DOCTYPE svg [<!ENTITY e \"") + QByteArray(4000, 'a')
                  + QByteArray("\">]>")
                  + wrap("<desc t=\"" + QByteArray("&e;").repeated(1000)
                         + "\"/>"),
              QStringLiteral("entities") },
            { QByteArray("<?xml version=\"1.0\"?><!DOCTYPE svg [<!ENTITY e "
                         "SYSTEM \"file:///etc/passwd\">]>")
                  + wrap("<text>&e;</text>"),
              QStringLiteral("entities") },
            { QByteArray("<?xml-stylesheet href=\"x.css\"?>") + wrap(""),
              QStringLiteral("processing_instruction") },
            { QByteArray("\x1f\x8b", 2) + QByteArray(30, '\x08'),
              QStringLiteral("compressed") },
            { QByteArray("<html><body/></html>"), QStringLiteral("not_svg") },
            { wrap("<rect>"), QStringLiteral("malformed") },
            { QByteArray(), QStringLiteral("empty") },
            { QByteArray(lightning::svgraster::kMaxSourceBytes + 1, ' '),
              QStringLiteral("too_large") },
            { wrap(QByteArray("<g>").repeated(64) + QByteArray("</g>").repeated(64)),
              QStringLiteral("too_deep") },
            { wrap(QByteArray("<rect/>").repeated(lightning::svgraster::kMaxElements)),
              QStringLiteral("too_many_elements") },
        };
        for (const auto &[bytes, reason] : refused)
            QCOMPARE(screen(bytes), reason);

        const QList<QByteArray> accepted = {
            redSquareSvg(),
            wrap("<defs><linearGradient id=\"g\"/></defs>"
                 "<rect fill=\"url(#g)\"/><use xlink:href=\"#g\"/>"),
            wrap("<a xlink:href=\"https://example.org/\"><rect/></a>"),
            QByteArray("<!DOCTYPE svg [<!ENTITY w \"10\">]>")
                + wrap("<rect width=\"&w;\" height=\"&w;\"/>"),
        };
        for (const QByteArray &bytes : accepted)
            QCOMPARE(screen(bytes), QString());
    }

    void aPickedSvgIsUploadedAsAPngNeverAsSvg()
    {
        if (!lightning::svgraster::available())
            QSKIP("built without Qt SVG (LIGHTNING_HAVE_QT_SVG unset)");
        lightning::svgraster::hooks().inProcess = true;
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        AttachmentQueueModel *model = composer.attachments();

        QTemporaryDir dir;
        const QString svgPath =
            writeFile(dir, QStringLiteral("logo.svg"), redSquareSvg());
        composer.addAttachment(QUrl::fromLocalFile(svgPath));
        QCOMPARE(model->rowCount(), 1);
        QVERIFY(model->data(model->index(0, 0),
                            AttachmentQueueModel::PreviewSourceRole)
                    .toString().isEmpty());
        composer.send();
        QCOMPARE(client.fileSends, 0);

        QTRY_COMPARE_WITH_TIMEOUT(client.fileSends, 1, 10000);
        QCOMPARE(client.imageThumbSends, 0);
        QCOMPARE(client.videoSends, 0);
        QCOMPARE(client.byteSends, 0);
        QCOMPARE(client.lastMime, QStringLiteral("image/png"));
        QVERIFY(client.lastFilePath.endsWith(QStringLiteral("/logo.png")));
        QVERIFY(client.lastFilePath != svgPath);

        QFile file(client.lastFilePath);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray bytes = file.readAll();
        QCOMPARE(lightning::imagefmt::sniffRasterMime(bytes),
                 QStringLiteral("image/png"));
        const QImage decoded = QImage::fromData(bytes, "PNG");
        QCOMPARE(decoded.size(), QSize(1600, 1200));
        QCOMPARE(client.lastFileWidth, 1600);
        QCOMPARE(client.lastFileHeight, 1200);
        QCOMPARE(decoded.pixelColor(800, 600), QColor(Qt::red));

        QCOMPARE(model->data(model->index(0, 0), AttachmentQueueModel::FileNameRole)
                     .toString(), QStringLiteral("logo.png"));
        QCOMPARE(model->data(model->index(0, 0), AttachmentQueueModel::MimeRole)
                     .toString(), QStringLiteral("image/png"));
        QCOMPARE(model->data(model->index(0, 0), AttachmentQueueModel::SizeBytesRole)
                     .toLongLong(), qint64(bytes.size()));
    }

    void aTinySvgIsConvertedAtTheAttachmentFloor()
    {
        if (!lightning::svgraster::available())
            QSKIP("built without Qt SVG (LIGHTNING_HAVE_QT_SVG unset)");
        lightning::svgraster::hooks().inProcess = true;
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(writeFile(
            dir, QStringLiteral("icon.svg"),
            QByteArrayLiteral("<svg xmlns=\"http://www.w3.org/2000/svg\" "
                              "viewBox=\"0 0 24 12\"><rect width=\"24\" "
                              "height=\"12\"/></svg>"))));
        composer.send();
        QTRY_COMPARE_WITH_TIMEOUT(client.fileSends, 1, 10000);
        QCOMPARE(client.lastFileWidth, 1024);
        QCOMPARE(client.lastFileHeight, 512);
        QCOMPARE(QImage(client.lastFilePath).size(), QSize(1024, 512));
    }

    void aRefusedSvgFailsWithItsReasonAndSendsNothing()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        AttachmentQueueModel *model = composer.attachments();

        QTemporaryDir dir;
        const QString secret =
            writeFile(dir, QStringLiteral("private.png"), tinyPng());
        composer.addAttachment(QUrl::fromLocalFile(writeFile(
            dir, QStringLiteral("trap.svg"), svgReadingALocalFile(secret))));
        QCOMPARE(model->rowCount(), 1);
        composer.send();
        QTRY_COMPARE_WITH_TIMEOUT(
            model->data(model->index(0, 0), AttachmentQueueModel::StateRole)
                .toString(),
            QStringLiteral("failed"), 10000);
        const QString error =
            model->data(model->index(0, 0), AttachmentQueueModel::ErrorRole)
                .toString();
        QVERIFY2(error.contains(QStringLiteral("links to other files")),
                 qPrintable(error));
        QVERIFY(!model->data(model->index(0, 0),
                             AttachmentQueueModel::RetryableRole).toBool());
        QCOMPARE(client.fileSends, 0);
        QCOMPARE(client.imageThumbSends, 0);
        QCOMPARE(client.byteSends, 0);
    }

    void aGzippedSvgIsRefusedWithTheGzipReasonAndSendsNothing()
    {
        lightning::svgraster::hooks().inProcess = true;
        const QByteArray gzipped =
            QByteArray("\x1f\x8b", 2) + QByteArray(30, '\x08');
        QCOMPARE(lightning::svgraster::screen(gzipped),
                 QStringLiteral("compressed"));
        for (const QString &name : {QStringLiteral("benign.svgz"),
                                    QStringLiteral("renamed.svg")}) {
            FakeClient client;
            MessageComposer composer;
            composer.setClient(&client);
            composer.setRoomId(QStringLiteral("!room:example.org"));
            AttachmentQueueModel *model = composer.attachments();
            QTemporaryDir dir;
            composer.addAttachment(QUrl::fromLocalFile(
                writeFile(dir, name, gzipped)));
            QCOMPARE(model->rowCount(), 1);
            composer.send();
            QTRY_COMPARE_WITH_TIMEOUT(
                model->data(model->index(0, 0),
                            AttachmentQueueModel::StateRole).toString(),
                QStringLiteral("failed"), 10000);
            QCOMPARE(model->data(model->index(0, 0),
                                 AttachmentQueueModel::ErrorRole).toString(),
                     lightning::svgraster::userMessage(
                         QStringLiteral("compressed")));
            QVERIFY2(!model->data(model->index(0, 0),
                                  AttachmentQueueModel::RetryableRole).toBool(),
                     qPrintable(name));
            QCOMPARE(client.fileSends, 0);
            QCOMPARE(client.imageThumbSends, 0);
            QCOMPARE(client.byteSends, 0);
        }
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("archive.gz"), gzipped)));
        composer.send();
        QTRY_COMPARE_WITH_TIMEOUT(client.fileSends, 1, 10000);
    }

    void aHostileEntitySvgFailsRetryableAndRetryRefusesAgain()
    {
        lightning::svgraster::hooks().inProcess = true;
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        AttachmentQueueModel *model = composer.attachments();

        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(writeFile(
            dir, QStringLiteral("hostile.svg"),
            QByteArrayLiteral(
                "<?xml version=\"1.0\"?>"
                "<!DOCTYPE svg [<!ENTITY xxe SYSTEM \"file:///etc/passwd\">]>"
                "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"10\" "
                "height=\"10\"><text>&xxe;</text></svg>"))));
        QCOMPARE(model->rowCount(), 1);
        composer.send();
        QTRY_COMPARE_WITH_TIMEOUT(
            model->data(model->index(0, 0), AttachmentQueueModel::StateRole)
                .toString(),
            QStringLiteral("failed"), 10000);
        const QString error =
            model->data(model->index(0, 0), AttachmentQueueModel::ErrorRole)
                .toString();
        QCOMPARE(error,
                 lightning::svgraster::userMessage(QStringLiteral("entities")));
        QVERIFY2(error.endsWith(QStringLiteral("convert.")),
                 qPrintable(error));
        QVERIFY2(model->data(model->index(0, 0),
                             AttachmentQueueModel::RetryableRole).toBool(),
                 "a refused hostile SVG offers no Retry");
        QCOMPARE(client.fileSends, 0);
        QCOMPARE(client.imageThumbSends, 0);
        QCOMPARE(client.byteSends, 0);

        model->retryAt(0);
        composer.send();
        QTRY_COMPARE_WITH_TIMEOUT(
            model->data(model->index(0, 0), AttachmentQueueModel::StateRole)
                .toString(),
            QStringLiteral("failed"), 10000);
        QCOMPARE(model->data(model->index(0, 0),
                             AttachmentQueueModel::ErrorRole).toString(),
                 error);
        QVERIFY(model->data(model->index(0, 0),
                            AttachmentQueueModel::RetryableRole).toBool());
        QCOMPARE(client.fileSends, 0);
        QCOMPARE(client.imageThumbSends, 0);
        QCOMPARE(client.byteSends, 0);
    }

    void aMalformedHostileSvgFailsRetryableAndRetryRefusesAgain()
    {
        lightning::svgraster::hooks().inProcess = true;
        const QByteArray hostile =
            QByteArrayLiteral("<svg xmlns=\"http://www.w3.org/2000/svg\">"
                              "<!ENTITY xxe SYSTEM \"file:///etc/passwd\">"
                              "<rect width=\"24\" height=\"24\"/></svg>");
        QCOMPARE(lightning::svgraster::screen(hostile),
                 QStringLiteral("malformed"));
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        AttachmentQueueModel *model = composer.attachments();

        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("hostile.svg"), hostile)));
        QCOMPARE(model->rowCount(), 1);
        composer.send();
        QTRY_COMPARE_WITH_TIMEOUT(
            model->data(model->index(0, 0), AttachmentQueueModel::StateRole)
                .toString(),
            QStringLiteral("failed"), 10000);
        const QString error =
            model->data(model->index(0, 0), AttachmentQueueModel::ErrorRole)
                .toString();
        QCOMPARE(error,
                 lightning::svgraster::userMessage(QStringLiteral("malformed")));
        QVERIFY2(model->data(model->index(0, 0),
                             AttachmentQueueModel::RetryableRole).toBool(),
                 "a refused malformed hostile SVG offers no Retry");
        QCOMPARE(client.fileSends, 0);
        QCOMPARE(client.imageThumbSends, 0);
        QCOMPARE(client.byteSends, 0);

        model->retryAt(0);
        composer.send();
        QTRY_COMPARE_WITH_TIMEOUT(
            model->data(model->index(0, 0), AttachmentQueueModel::StateRole)
                .toString(),
            QStringLiteral("failed"), 10000);
        QCOMPARE(model->data(model->index(0, 0),
                             AttachmentQueueModel::ErrorRole).toString(),
                 error);
        QVERIFY(model->data(model->index(0, 0),
                            AttachmentQueueModel::RetryableRole).toBool());
        QCOMPARE(client.fileSends, 0);
        QCOMPARE(client.imageThumbSends, 0);
        QCOMPARE(client.byteSends, 0);
    }

    void aConvertedSvgPastTheUploadLimitFails()
    {
        if (!lightning::svgraster::available())
            QSKIP("built without Qt SVG (LIGHTNING_HAVE_QT_SVG unset)");
        lightning::svgraster::hooks().inProcess = true;
        FakeClient client;
        client.serverLimit = 200;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        AttachmentQueueModel *model = composer.attachments();
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(writeFile(
            dir, QStringLiteral("big.svg"),
            QByteArrayLiteral("<svg xmlns=\"http://www.w3.org/2000/svg\" "
                              "viewBox=\"0 0 8 8\"><circle cx=\"4\" cy=\"4\" "
                              "r=\"3\"/></svg>"))));
        QCOMPARE(model->rowCount(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(
            model->data(model->index(0, 0), AttachmentQueueModel::StateRole)
                .toString(),
            QStringLiteral("failed"), 10000);
        QVERIFY(model->data(model->index(0, 0), AttachmentQueueModel::ErrorRole)
                    .toString().contains(QStringLiteral("upload limit")));
    }

    void theSameSvgCannotBeQueuedTwice()
    {
        if (!lightning::svgraster::available())
            QSKIP("built without Qt SVG (LIGHTNING_HAVE_QT_SVG unset)");
        lightning::svgraster::hooks().inProcess = true;
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        AttachmentQueueModel *model = composer.attachments();
        QTemporaryDir dir;
        const QUrl url = QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("logo.svg"), redSquareSvg()));
        QVERIFY(model->addFile(url).isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(!model->entries().at(0).posterPending, 10000);
        QVERIFY(!model->entries().at(0).isSvg);
        QVERIFY(!model->addFile(url).isEmpty());
        QCOMPARE(model->rowCount(), 1);
    }

    void removingAnEntryDeletesItsConvertedPngButNeverTheSource()
    {
        if (!lightning::svgraster::available())
            QSKIP("built without Qt SVG (LIGHTNING_HAVE_QT_SVG unset)");
        lightning::svgraster::hooks().inProcess = true;
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        AttachmentQueueModel *model = composer.attachments();
        QTemporaryDir dir;
        const QString svgPath =
            writeFile(dir, QStringLiteral("logo.svg"), redSquareSvg());
        QVERIFY(model->addFile(QUrl::fromLocalFile(svgPath)).isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(!model->entries().at(0).posterPending, 10000);
        const QString png = model->entries().at(0).localPath;
        QVERIFY(QFileInfo::exists(png));
        QVERIFY(png != svgPath);
        model->removeAt(0);
        QVERIFY(!QFileInfo::exists(png));
        QVERIFY(QFileInfo::exists(svgPath));
    }

    void receivedSvgStaysRefused()
    {
        const QByteArray svg = redSquareSvg();
        QVERIFY(lightning::imagefmt::sniffRasterMime(svg).isEmpty());
        QVERIFY(lightning::imagefmt::sniffRasterMime(
                    QByteArray("<?xml version=\"1.0\"?>") + svg).isEmpty());
        if (lightning::svgraster::available()) {
            const auto result = lightning::svgraster::rasterize(
                svg, lightning::svgraster::attachmentPolicy());
            QCOMPARE(lightning::imagefmt::sniffRasterMime(result.png),
                     QStringLiteral("image/png"));
        }
    }

    void detectMimeNarrowsAGenericContainerByItsExtension()
    {
        QTemporaryDir dir;
        struct Case {
            const char *name;
            QByteArray bytes;
            const char *expected;
        };
        const Case cases[] = {
            {"recording.mkv", tinyMatroskaHeader(), "video/x-matroska"},
            {"RECORDING.MKV", tinyMatroskaHeader(), "video/x-matroska"},
            {"album.mka", tinyMatroskaHeader(), "audio/x-matroska"},
            {"clip.wmv", tinyAsfHeader(), "video/x-ms-wmv"},
            {"song.wma", tinyAsfHeader(), "audio/x-ms-wma"},
            {"picture.mkv", tinyPng(), "image/png"},
            {"clip.mp4", tinyMp4Header(), "video/mp4"},
            {"camera.mp4", unknownBrandMp4Header(), "video/mp4"},
            {"no-extension", tinyMatroskaHeader(), "application/x-matroska"},
        };
        for (const Case &c : cases) {
            const QString path =
                writeFile(dir, QString::fromLatin1(c.name), c.bytes);
            QVERIFY(!path.isEmpty());
            QCOMPARE(AttachmentQueueModel::detectMime(path),
                     QString::fromLatin1(c.expected));
        }
        const QString playlist = writeFile(
            dir, QStringLiteral("list.vlc"),
            QByteArrayLiteral("song one.mp3\nsong two.mp3\n"));
        QVERIFY(!AttachmentQueueModel::detectMime(playlist)
                     .startsWith(QLatin1String("audio/")));
        const QString archive = writeFile(
            dir, QStringLiteral("bundle.yt"),
            QByteArrayLiteral("PK\x03\x04") + QByteArray(64, '\0'));
        QCOMPARE(AttachmentQueueModel::detectMime(archive),
                 QStringLiteral("application/zip"));
    }

    void aPickedMatroskaVideoIsSentAsAVideo()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QString capturedTag;
        composer.attachments()->setPosterRequestHook(
            [&capturedTag](const QString &tag, const QString &) {
                capturedTag = tag;
            });

        QTemporaryDir dir;
        const QString path = writeFile(dir, QStringLiteral("obs-recording.mkv"),
                                       tinyMatroskaHeader());
        composer.addAttachment(QUrl::fromLocalFile(path));
        QCOMPARE(composer.attachments()->rowCount(), 1);
        QVERIFY2(!capturedTag.isEmpty(),
                 "a Matroska video was never postered: it was not classified "
                 "as a video");
        composer.send();
        const QByteArray poster = tinyJpeg();
        composer.attachments()->applyPoster(capturedTag, poster, QSize(320, 180),
                                            QSize(1920, 1080), 9000);
        QCOMPARE(client.videoSends, 1);
        QCOMPARE(client.fileSends, 0);
        QCOMPARE(client.lastMime, QStringLiteral("video/x-matroska"));
        QCOMPARE(client.lastThumbnail, poster);
        QCOMPARE(client.lastDurationMs, 9000);
    }

    void aPickedMatroskaOrWmaAudioIsSentAsAudio()
    {
        for (const auto &[name, bytes, mime] :
             {std::tuple{"album.mka", tinyMatroskaHeader(), "audio/x-matroska"},
              std::tuple{"song.wma", tinyAsfHeader(), "audio/x-ms-wma"}}) {
            FakeClient client;
            MessageComposer composer;
            composer.setClient(&client);
            composer.setRoomId(QStringLiteral("!room:example.org"));
            QString capturedTag;
            composer.attachments()->setPosterRequestHook(
                [&capturedTag](const QString &tag, const QString &) {
                    capturedTag = tag;
                });
            QTemporaryDir dir;
            const QString path =
                writeFile(dir, QString::fromLatin1(name), bytes);
            composer.addAttachment(QUrl::fromLocalFile(path));
            QVERIFY2(!capturedTag.isEmpty(),
                     "audio was never decoded for its duration: it was not "
                     "classified as audio");
            composer.attachments()->applyPoster(capturedTag, {}, {}, {}, 61000);
            composer.send();
            QCOMPARE(client.fileSends, 1);
            QCOMPARE(client.videoSends, 0);
            QCOMPARE(client.lastMime, QString::fromLatin1(mime));
            QCOMPARE(client.lastDurationMs, 61000);
        }
    }

    void aLocalhostFileUrlIsTheLocalPath()
    {
        QTemporaryDir dir;
        const QString path = writeFile(dir, QStringLiteral("a b#1.bin"),
                                       QByteArray(16, 'a'));
        QUrl localhost = QUrl::fromLocalFile(path);
        localhost.setHost(QStringLiteral("LocalHost"));
        QVERIFY(!QFileInfo(localhost.toLocalFile()).isReadable());
        QCOMPARE(AttachmentQueueModel::normalizeDroppedUrl(localhost)
                     .toLocalFile(),
                 path);
        const QUrl sloppy = QUrl::fromEncoded(
            QUrl::fromLocalFile(dir.path()).toEncoded()
            + QByteArrayLiteral("/a%20b#1.bin"));
        QCOMPARE(sloppy.fragment(), QStringLiteral("1.bin"));
        QCOMPARE(AttachmentQueueModel::normalizeDroppedUrl(sloppy)
                     .toLocalFile(),
                 path);
        const QUrl web(QStringLiteral("https://example.org/a#b"));
        QCOMPARE(AttachmentQueueModel::normalizeDroppedUrl(web), web);

        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QSignalSpy rejected(&composer, &MessageComposer::attachmentRejected);
        composer.addDroppedAttachments({localhost}, QString());
        QCOMPARE(rejected.count(), 0);
        QCOMPARE(composer.attachments()->rowCount(), 1);
    }

    void thePortalKeyIsReadWithOrWithoutItsNul()
    {
        QCOMPARE(AttachmentQueueModel::portalKeyFrom(
                     QByteArray("12345\0", 6)),
                 QStringLiteral("12345"));
        QCOMPARE(AttachmentQueueModel::portalKeyFrom("12345"),
                 QStringLiteral("12345"));
        QCOMPARE(AttachmentQueueModel::portalKeyFrom({}), QString());
        QMimeData mime;
        QCOMPARE(AttachmentQueueModel::portalKeyFromMimeData(&mime), QString());
        mime.setData(QStringLiteral("application/vnd.portal.files"),
                     QByteArray("legacy\0", 7));
        QCOMPARE(AttachmentQueueModel::portalKeyFromMimeData(&mime),
                 QStringLiteral("legacy"));
        mime.setData(QStringLiteral("application/vnd.portal.filetransfer"),
                     "current");
        QCOMPARE(AttachmentQueueModel::portalKeyFromMimeData(&mime),
                 QStringLiteral("current"));
    }

    void documentPortalUrlsAreClassifiedWithoutHostPathGuessing()
    {
#ifdef Q_OS_LINUX
        const QUrl exported(QStringLiteral(
            "file:///run/user/1000/doc/abcdef/photo%20one.png"));
        QVERIFY(AttachmentQueueModel::isDocumentPortalUrl(exported));
        AttachmentQueueModel model;
        QList<QUrl> resolved;
        AttachmentQueueModel::resolveDroppedUrls(
            {exported}, {}, &model,
            [&](const QList<QUrl> &urls) { resolved = urls; });
        QCOMPARE(resolved, (QList<QUrl>{exported}));
        QVERIFY(!AttachmentQueueModel::isDocumentPortalUrl(QUrl(
            QStringLiteral("file:///run/user/1000/doc/../private/photo.png"))));
#endif
        QVERIFY(!AttachmentQueueModel::isDocumentPortalUrl(QUrl(
            QStringLiteral("file:///home/user/photo.png"))));
        QVERIFY(!AttachmentQueueModel::isDocumentPortalUrl(QUrl(
            QStringLiteral("https://example.org/run/user/1000/doc/abc"))));
    }

    void aSandboxedDropIsResolvedThroughThePortal()
    {
        const auto reset = qScopeGuard([] {
            AttachmentQueueModel::setPortalRetrieveHook({});
        });
        QTemporaryDir dir;
        const QString exported = writeFile(dir, QStringLiteral("clip.bin"),
                                           QByteArray(32, 'v'));
        const QUrl hostPath = QUrl::fromLocalFile(
            dir.filePath(QStringLiteral("not-in-the-sandbox/clip.bin")));
        QStringList askedKeys;
        AttachmentQueueModel::setPortalRetrieveHook(
            [&](const QString &key,
                std::function<void(bool, const QStringList &)> done) {
                askedKeys.append(key);
                done(true, {exported});
            });

        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QSignalSpy rejected(&composer, &MessageComposer::attachmentRejected);
        composer.addDroppedAttachments({hostPath}, QStringLiteral("key-1"));
        QCOMPARE(askedKeys, QStringList{QStringLiteral("key-1")});
        QCOMPARE(rejected.count(), 0);
        QCOMPARE(composer.attachments()->rowCount(), 1);
        QCOMPARE(composer.attachments()
                     ->data(composer.attachments()->index(0, 0),
                            AttachmentQueueModel::LocalUrlRole)
                     .toUrl()
                     .toLocalFile(),
                 exported);

        composer.attachments()->clearAll();
        const QString readable = writeFile(dir, QStringLiteral("here.bin"),
                                           QByteArray(8, 'h'));
        composer.addDroppedAttachments({QUrl::fromLocalFile(readable)},
                                       QStringLiteral("key-2"));
        QCOMPARE(askedKeys, (QStringList{QStringLiteral("key-1"),
                                        QStringLiteral("key-2")}));
        QCOMPARE(composer.attachments()->rowCount(), 1);
        QCOMPARE(composer.attachments()
                     ->data(composer.attachments()->index(0, 0),
                            AttachmentQueueModel::LocalUrlRole)
                     .toUrl().toLocalFile(), exported);

        composer.attachments()->clearAll();
        composer.addDroppedAttachments({QUrl::fromLocalFile(readable)}, {});
        QCOMPARE(askedKeys.size(), 2);
        QCOMPARE(composer.attachments()->rowCount(), 1);
        QCOMPARE(composer.attachments()
                     ->data(composer.attachments()->index(0, 0),
                            AttachmentQueueModel::LocalUrlRole)
                     .toUrl().toLocalFile(), readable);
    }

    void aPortalFailureOrALateAnswerIsHandled()
    {
        const auto reset = qScopeGuard([] {
            AttachmentQueueModel::setPortalRetrieveHook({});
            AttachmentQueueModel::setSandboxKindForTesting({});
        });
        AttachmentQueueModel::setSandboxKindForTesting(QStringLiteral("flatpak"));
        std::function<void(bool, const QStringList &)> pending;
        AttachmentQueueModel::setPortalRetrieveHook(
            [&](const QString &,
                std::function<void(bool, const QStringList &)> done) {
                pending = std::move(done);
            });
        QTemporaryDir dir;
        const QUrl hostPath = QUrl::fromLocalFile(
            dir.filePath(QStringLiteral("elsewhere/clip.bin")));

        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QSignalSpy rejected(&composer, &MessageComposer::attachmentRejected);

        composer.addDroppedAttachments({hostPath}, QStringLiteral("k"));
        QVERIFY(pending);
        pending(false, {});
        QCOMPARE(rejected.count(), 1);
        QVERIFY2(rejected.at(0).at(0).toString().contains(
                     QLatin1String("sandbox")),
                 qPrintable(rejected.at(0).at(0).toString()));
        QCOMPARE(composer.attachments()->rowCount(), 0);

        pending = nullptr;
        composer.addDroppedAttachments({hostPath}, QString());
        QVERIFY(!pending);
        QCOMPARE(rejected.count(), 2);

        const QString exported = writeFile(dir, QStringLiteral("late.bin"),
                                           QByteArray(8, 'l'));
        composer.addDroppedAttachments({hostPath}, QStringLiteral("k2"));
        QVERIFY(pending);
        composer.setRoomId(QStringLiteral("!other:example.org"));
        pending(true, {exported});
        QCOMPARE(composer.attachments()->rowCount(), 0);
        QCOMPARE(rejected.count(), 2);
    }

    void aLatePortalAnswerNeverCrossesIntoAnotherAccount()
    {
        const auto reset = qScopeGuard([] {
            AttachmentQueueModel::setPortalRetrieveHook({});
        });
        std::function<void(bool, const QStringList &)> pending;
        AttachmentQueueModel::setPortalRetrieveHook(
            [&](const QString &,
                std::function<void(bool, const QStringList &)> done) {
                pending = std::move(done);
            });
        QTemporaryDir dir;
        const QString exported = writeFile(dir, QStringLiteral("late.bin"),
                                           QByteArray(8, 'l'));
        const QUrl hostPath = QUrl::fromLocalFile(
            dir.filePath(QStringLiteral("elsewhere/clip.bin")));
        const QString room = QStringLiteral("!room:example.org");

        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(room);

        composer.addDroppedAttachments({hostPath}, QStringLiteral("k1"));
        QVERIFY(pending);
        client.userId = QStringLiteral("@someone-else:example.org");
        pending(true, {exported});
        QCOMPARE(composer.attachments()->rowCount(), 0);

        pending = nullptr;
        composer.addDroppedAttachments({hostPath}, QStringLiteral("k2"));
        QVERIFY(pending);
        client.logout();
        composer.setRoomId(room);
        pending(true, {exported});
        QCOMPARE(composer.attachments()->rowCount(), 0);

        QSignalSpy resolved(&composer,
                            &MessageComposer::droppedAttachmentsResolved);
        pending = nullptr;
        composer.addDroppedAttachments({hostPath}, QStringLiteral("k3"));
        QVERIFY(pending);
        pending(true, {exported});
        QCOMPARE(composer.attachments()->rowCount(), 1);
        QCOMPARE(resolved.count(), 1);
    }

    void aLargePhotoIsStrippedOffTheGuiThreadAndKeepsTheTrayOrder()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        QVERIFY(root.isValid() && dir.isValid());
        lightning::portable::setMediaScratchRootOverrideForTest(root.path());
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        const QByteArray original = largeJpegWithGps();
        QVERIFY(original.size() > 8 * 1024 * 1024);
        const QString big = writeFile(dir, QStringLiteral("camera.jpg"), original);
        const QString small =
            writeFile(dir, QStringLiteral("small.jpg"), jpegWithGps());
        composer.addAttachment(QUrl::fromLocalFile(big));
        composer.addAttachment(QUrl::fromLocalFile(small));

        stalltrace::resetGuiWork();
        composer.send();
        logGuiWork("image-send-prep");
        QCOMPARE(stalltrace::guiWorkCalls("image-send-prep"), 0);
        QCOMPARE(stalltrace::guiWorkBytes("image-send-prep"), qint64(0));
        // The small photo waits behind the large one.
        QCOMPARE(client.fileSends, 0);
        QTRY_COMPARE_WITH_TIMEOUT(client.fileSends, 1, 30000);
        QCOMPARE(stalltrace::guiWorkCalls("image-send-prep"), 0);
        QCOMPARE(QFileInfo(client.lastFilePath).fileName(),
                 QStringLiteral("camera.jpg"));
        QVERIFY(client.lastFilePath != big);
        const QByteArray sent = readAll(client.lastFilePath);
        QVERIFY(!sent.contains(kGpsMarker));
        QVERIFY(!imagemeta::containsLocation(sent));
        QCOMPARE(readAll(big), original);

        const QString copy = client.lastFilePath;
        Q_EMIT client.attachmentQueueFinished(
            client.lastOpId, QStringLiteral("!room:example.org"), true, {}, true, QStringLiteral("txn-test"));
        QVERIFY(!QFileInfo::exists(copy));
        QCOMPARE(client.fileSends, 2);
        QCOMPARE(QFileInfo(client.lastFilePath).fileName(),
                 QStringLiteral("small.jpg"));
        // Below the threshold the strip stays inline.
        QCOMPARE(stalltrace::guiWorkCalls("image-send-prep"), 1);
    }

    void aLargePastedPngAndALargeAnimatedGifAreReadOffTheGuiThread()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        QVERIFY(root.isValid() && dir.isValid());
        lightning::portable::setMediaScratchRootOverrideForTest(root.path());
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setImageMetadataMode(QStringLiteral("all"));

        const QByteArray png = largePngWithText();
        QVERIFY(png.size() > 2 * 1024 * 1024);
        QVERIFY(composer.attachments()
                    ->addImageData(png, QStringLiteral("image/png"), 64, 48)
                    .isEmpty());
        stalltrace::resetGuiWork();
        composer.send();
        logGuiWork("image-send-prep");
        QCOMPARE(stalltrace::guiWorkBytes("image-send-prep"), qint64(0));
        QTRY_COMPARE_WITH_TIMEOUT(client.byteSends, 1, 30000);
        QVERIFY(!client.lastBytes.contains(kPngTextMarker));
        QVERIFY(client.lastBytes.size() < 64 * 1024);
        QImage decoded;
        QVERIFY(decoded.loadFromData(client.lastBytes));
        QCOMPARE(decoded.size(), QSize(64, 48));
        Q_EMIT client.attachmentQueueFinished(
            client.lastOpId, QStringLiteral("!room:example.org"), true, {}, true, QStringLiteral("txn-test"));

        // A format with no editable metadata goes out as it is.
        const QString gif =
            writeFile(dir, QStringLiteral("loop.gif"), largeAnimatedGif());
        QVERIFY(QFileInfo(gif).size() > ImageSendPrep::kBackgroundBytes);
        composer.addAttachment(QUrl::fromLocalFile(gif));
        stalltrace::resetGuiWork();
        composer.send();
        logGuiWork("image-send-prep");
        QCOMPARE(stalltrace::guiWorkBytes("image-send-prep"), qint64(0));
        QTRY_COMPARE_WITH_TIMEOUT(client.fileSends, 1, 30000);
        QVERIFY(client.lastFilePath != gif);
        QCOMPARE(readAll(client.lastFilePath), readAll(gif));
        QCOMPARE(strippedCopies(root.path()), 0);
    }

    void aStripThatOutlivesItsRowIsDeletedAndNeverSent()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        QVERIFY(root.isValid() && dir.isValid());
        lightning::portable::setMediaScratchRootOverrideForTest(root.path());
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        const QString roomA = QStringLiteral("!a:example.org");
        const QString roomB = QStringLiteral("!b:example.org");
        composer.setRoomId(roomA);
        const QString big =
            writeFile(dir, QStringLiteral("camera.jpg"), largeJpegWithGps());

        // Removed while stripping.
        composer.addAttachment(QUrl::fromLocalFile(big));
        {
            PoolHold hold;
            QVERIFY(hold.held());
            composer.send();
            QCOMPARE(composer.attachments()->rowCount(), 1);
            composer.attachments()->removeAt(0);
            QCOMPARE(composer.attachments()->rowCount(), 0);
        }
        settlePool();
        QCOMPARE(client.fileSends, 0);
        QCOMPARE(strippedCopies(root.path()), 0);

        // The room changes while stripping: the row was sent, so it goes to
        // the room it was sent from without the user returning, ahead of the
        // row queued behind it, and nothing leaves before the strip lands.
        const QString small =
            writeFile(dir, QStringLiteral("small.jpg"), jpegWithGps());
        composer.addAttachment(QUrl::fromLocalFile(big));
        composer.addAttachment(QUrl::fromLocalFile(small));
        {
            PoolHold hold;
            QVERIFY(hold.held());
            composer.send();
            composer.setRoomId(roomB);
            QCOMPARE(composer.attachments()->rowCount(), 0);
            QCOMPARE(client.fileSends, 0);
        }
        settlePool();
        QCOMPARE(client.fileSends, 2);
        QCOMPARE(client.sent.size(), 2);
        QVERIFY(client.sent.at(0).startsWith(roomA + QLatin1Char('|')));
        QVERIFY(client.sent.at(1).startsWith(roomA + QLatin1Char('|')));
        QVERIFY(client.sent.at(0).endsWith(QStringLiteral("/camera.jpg")));
        QVERIFY(client.sent.at(1).endsWith(QStringLiteral("/small.jpg")));
        QVERIFY(!client.sent.contains(roomA + QLatin1Char('|') + big));
        QVERIFY(!client.sent.contains(roomA + QLatin1Char('|') + small));
        const QString bigCopy = client.sent.at(0).section(QLatin1Char('|'), 1);
        QVERIFY(!readAll(bigCopy).contains(kGpsMarker));
        QCOMPARE(strippedCopies(root.path()), 2);
        for (quint64 op = client.lastOpId - 1; op <= client.lastOpId; ++op)
            Q_EMIT client.attachmentQueueFinished(op, roomA, true, {},
                true, QStringLiteral("txn-%1").arg(op));
        QCOMPARE(strippedCopies(root.path()), 0);
        composer.setRoomId(roomA);
        QCOMPARE(composer.attachments()->rowCount(), 0);
        QCOMPARE(client.fileSends, 2);
        client.sent.clear();
        client.fileSends = 0;

        // Back before the first strip ran: the restarted strip and the stale
        // one never share a copy, and the stale one never deletes the sent one.
        composer.addAttachment(QUrl::fromLocalFile(big));
        {
            PoolHold hold;
            QVERIFY(hold.held());
            composer.send();
            composer.setRoomId(roomB);
            composer.setRoomId(roomA);
        }
        settlePool();
        QTRY_COMPARE_WITH_TIMEOUT(client.fileSends, 1, 30000);
        settlePool();
        QCOMPARE(client.fileSends, 1);
        QVERIFY(QFileInfo::exists(client.lastFilePath));
        QVERIFY(!readAll(client.lastFilePath).contains(kGpsMarker));
        QCOMPARE(strippedCopies(root.path()), 1);
    }

    void aStripThatCannotWriteFailsHonestlyAndLeavesNothing()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        QVERIFY(root.isValid() && dir.isValid());
        lightning::portable::setMediaScratchRootOverrideForTest(root.path());
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        const QString big =
            writeFile(dir, QStringLiteral("camera.jpg"), largeJpegWithGps());
        const auto expectFailed = [&](const char *why) {
            QTRY_VERIFY2_WITH_TIMEOUT(
                composer.attachments()->entries().value(0).state
                    == QLatin1String("failed"),
                why, 30000);
            QVERIFY2(composer.attachments()->entries().at(0).error.contains(
                         QStringLiteral("Photo details could not be removed")),
                     why);
            QVERIFY2(client.fileSends == 0, why);
            QVERIFY2(strippedCopies(root.path()) == 0, why);
        };

#ifdef Q_OS_UNIX
        composer.addAttachment(QUrl::fromLocalFile(big));
        {
            FileSizeLimit full(64 * 1024);
            QVERIFY(full.ok());
            composer.send();
            settlePool();
        }
        expectFailed("disk full");
        if (QTest::currentTestFailed())
            return;
        composer.attachments()->removeAt(0);
#endif

        // The scratch directory vanishes while the strip is queued.
        composer.addAttachment(QUrl::fromLocalFile(big));
        {
            PoolHold hold;
            QVERIFY(hold.held());
            composer.send();
            const QStringList owners = QDir(root.path()).entryList(
                {QStringLiteral("lightning-stripped-*")}, QDir::Dirs);
            QCOMPARE(owners.size(), 1);
            QVERIFY(QDir(QDir(root.path()).filePath(owners.at(0)))
                        .removeRecursively());
        }
        expectFailed("scratch directory removed");
        if (QTest::currentTestFailed())
            return;
        QCOMPARE(QDir(root.path()).entryList(
                     {QStringLiteral("lightning-stripped-*")},
                     QDir::Dirs | QDir::NoDotAndDotDot),
                 QStringList());

        // Retrying once the storage is back sends the stripped copy.
        composer.attachments()->retryAt(0);
        composer.send();
        QTRY_COMPARE_WITH_TIMEOUT(client.fileSends, 1, 30000);
        QVERIFY(!readAll(client.lastFilePath).contains(kGpsMarker));
    }

    void aLargeImageEditRendersOffTheGuiThread()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QString big =
            writeFile(dir, QStringLiteral("camera.jpg"), largeJpegWithGps());
        composer.addAttachment(QUrl::fromLocalFile(big));
        auto *queue = composer.attachments();
        QSignalSpy rendered(queue, SIGNAL(imageEditRendered(int,QVariantMap)));

        stalltrace::resetGuiWork();
        const QVariantMap first = queue->renderImageEdit(
            0, 0.0, 0.0, 1.0, 1.0, 1, false, {});
        const QVariantMap second = queue->renderImageEdit(
            0, 0.0, 0.0, 0.5, 1.0, 0, false, {});
        logGuiWork("image-edit");
        QCOMPARE(stalltrace::guiWorkCalls("image-edit"), 0);
        QCOMPARE(stalltrace::guiWorkBytes("image-edit"), qint64(0));
        QVERIFY(first.value(QStringLiteral("pending")).toBool());
        QVERIFY(second.value(QStringLiteral("pending")).toBool());
        // Nothing can be committed until the latest render lands.
        QVERIFY(!queue->commitImageEdit(0));
        settlePool();
        QCOMPARE(stalltrace::guiWorkCalls("image-edit"), 0);
        // The superseded render is dropped with its file.
        QCOMPARE(rendered.count(), 1);
        QCOMPARE(rendered.at(0).at(0).toInt(),
                 second.value(QStringLiteral("request")).toInt());
        const QVariantMap result = rendered.at(0).at(1).toMap();
        const QString preview =
            result.value(QStringLiteral("url")).toUrl().toLocalFile();
        QVERIFY(QFileInfo::exists(preview));
        QCOMPARE(result.value(QStringLiteral("width")).toInt(), 2048);
        QVERIFY(result.value(QStringLiteral("height")).toInt() > 2700);
        const QDir converted = QFileInfo(preview).dir().absolutePath()
            + QStringLiteral("/..");
        QCOMPARE(converted.entryList({QStringLiteral("edit-*")}, QDir::Dirs).size(), 1);
        QVERIFY(!readAll(preview).contains(kGpsMarker));

        // Cancelled while rendering: the late file is deleted.
        QVERIFY(queue->renderImageEdit(0, 0.1, 0.1, 0.9, 0.9, 0, true, {})
                    .value(QStringLiteral("pending")).toBool());
        queue->cancelImageEdit(0);
        settlePool();
        QCOMPARE(rendered.count(), 1);
        QCOMPARE(converted.entryList({QStringLiteral("edit-*")}, QDir::Dirs).size(), 0);

        // An animated GIF renders off the thread too and says it was animated.
        const QString gif =
            writeFile(dir, QStringLiteral("loop.gif"), largeAnimatedGif());
        composer.addAttachment(QUrl::fromLocalFile(gif));
        QVERIFY(queue->renderImageEdit(1, 0.0, 0.0, 1.0, 1.0, 0, false, {})
                    .value(QStringLiteral("pending")).toBool());
        settlePool();
        QCOMPARE(rendered.count(), 2);
        QCOMPARE(rendered.at(1).at(1).toMap().value(QStringLiteral("animated")).toBool(),
                 true);
        QVERIFY(queue->commitImageEdit(1));
        QCOMPARE(stalltrace::guiWorkCalls("image-edit"), 0);
    }

    void sizeVariantsReportRealCountsAndStayOffTheGuiThreadForLargePhotos()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray smallBytes = gradientJpeg(640, 480, 95);
        const QString smallPath = writeFile(dir, QStringLiteral("pic.jpg"),
                                            smallBytes);
        composer.addAttachment(QUrl::fromLocalFile(smallPath));
        auto *queue = composer.attachments();

        stalltrace::resetGuiWork();
        QVariantMap counts;
        QVERIFY(QMetaObject::invokeMethod(queue, "sizeVariants",
                                          Q_RETURN_ARG(QVariantMap, counts),
                                          Q_ARG(int, 0)));
        logGuiWork("image-variants");
        QCOMPARE(stalltrace::guiWorkCalls("image-variants"), 1);
        QCOMPARE(counts.value(QStringLiteral("available")).toBool(), true);
        const qint64 originalBytes =
            counts.value(QStringLiteral("originalBytes")).toLongLong();
        QCOMPARE(originalBytes, qint64(smallBytes.size()));
        const QVariantMap balanced = counts.value(QStringLiteral("balanced")).toMap();
        QVERIFY2(balanced.value(QStringLiteral("bytes")).toLongLong()
                     < originalBytes,
                 "Balanced must be a real reduction for this photo");
        QCOMPARE(balanced.value(QStringLiteral("over")).toBool(), false);
        const QVariantMap smaller = counts.value(QStringLiteral("smaller")).toMap();
        QVERIFY(smaller.value(QStringLiteral("bytes")).toLongLong()
                <= balanced.value(QStringLiteral("bytes")).toLongLong());
        QCOMPARE(balanced.value(QStringLiteral("width")).toInt(), 640);
        QCOMPARE(balanced.value(QStringLiteral("height")).toInt(), 480);

        const QString big = writeFile(dir, QStringLiteral("camera.jpg"),
                                      largeJpegWithGps());
        composer.addAttachment(QUrl::fromLocalFile(big));
        QSignalSpy ready(queue, SIGNAL(sizeVariantsReady(int, QVariantMap)));
        stalltrace::resetGuiWork();
        QVariantMap pending;
        QVERIFY(QMetaObject::invokeMethod(queue, "sizeVariants",
                                          Q_RETURN_ARG(QVariantMap, pending),
                                          Q_ARG(int, 1)));
        QCOMPARE(stalltrace::guiWorkCalls("image-variants"), 0);
        QVERIFY(pending.value(QStringLiteral("pending")).toBool());
        settlePool();
        QCOMPARE(ready.count(), 1);
        QCOMPARE(ready.at(0).at(0).toInt(),
                 pending.value(QStringLiteral("request")).toInt());
        const QVariantMap bigCounts = ready.at(0).at(1).toMap();
        QCOMPARE(bigCounts.value(QStringLiteral("available")).toBool(), true);
        const QVariantMap bigBalanced =
            bigCounts.value(QStringLiteral("balanced")).toMap();
        QCOMPARE(bigBalanced.value(QStringLiteral("width")).toInt(), 2560);
        QVERIFY(bigBalanced.value(QStringLiteral("height")).toInt() > 1700);
        QVERIFY(bigBalanced.value(QStringLiteral("bytes")).toLongLong()
                < bigCounts.value(QStringLiteral("originalBytes")).toLongLong());
    }

    void applyingASizeVariantSendsTheRenditionAndTheOriginalIsRestorable()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setImageMetadataMode(QStringLiteral("keep"));
        QTemporaryDir dir;
        const QByteArray originalBytes = gradientJpeg(640, 480, 95);
        const QString path = writeFile(dir, QStringLiteral("pic.jpg"),
                                       originalBytes);
        auto *queue = composer.attachments();

        // The chosen rendition is what gets uploaded, byte for byte.
        composer.addAttachment(QUrl::fromLocalFile(path));
        QVariantMap applied = applySizeVariantForTest(queue, 0,
                                                      QStringLiteral("balanced"));
        QVERIFY2(applied.value(QStringLiteral("error")).toString().isEmpty(),
                 qPrintable(applied.value(QStringLiteral("error")).toString()));
        QVERIFY(!applied.value(QStringLiteral("pending")).toBool());
        const auto &sent = queue->entries().first();
        QVERIFY(sent.localPath != path);
        QVERIFY(sent.localPath.endsWith(QStringLiteral(".jpg")));
        QCOMPARE(sent.mime, QStringLiteral("image/jpeg"));
        QVERIFY(sent.sourcePath.isEmpty());
        QVERIFY(sent.converted);
        QCOMPARE(readAll(path), originalBytes);
        const qint64 renditionBytes = sent.sizeBytes;
        QCOMPARE(QFileInfo(sent.localPath).size(), renditionBytes);
        QCOMPARE(readAll(path), originalBytes);

        const QByteArray renditionData = readAll(sent.localPath);
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(readAll(client.lastFilePath), renditionData);
        QCOMPARE(readAll(client.lastFilePath).size(), int(renditionBytes));
        Q_EMIT client.attachmentQueueFinished(
            client.lastOpId, QStringLiteral("!room:example.org"), true, {});

        // Re-applying re-encodes the same bytes: no repeated quality loss.
        composer.addAttachment(QUrl::fromLocalFile(path));
        applied = applySizeVariantForTest(queue, 0, QStringLiteral("balanced"));
        QVERIFY(applied.value(QStringLiteral("error")).toString().isEmpty());
        applied = applySizeVariantForTest(queue, 0, QStringLiteral("balanced"));
        QVERIFY(applied.value(QStringLiteral("error")).toString().isEmpty());
        QCOMPARE(queue->entries().first().sizeBytes, renditionBytes);
        queue->removeAt(0);

        // Original is restorable and sends the untouched file.
        composer.addAttachment(QUrl::fromLocalFile(path));
        applied = applySizeVariantForTest(queue, 0, QStringLiteral("balanced"));
        QVERIFY(applied.value(QStringLiteral("error")).toString().isEmpty());
        applied = applySizeVariantForTest(queue, 0, QStringLiteral("original"));
        QVERIFY(applied.value(QStringLiteral("error")).toString().isEmpty());
        const auto &restored = queue->entries().first();
        QVERIFY(!restored.converted);
        QVERIFY(!restored.keptOriginal);
        QCOMPARE(restored.localPath, path);
        QCOMPARE(restored.mime, QStringLiteral("image/jpeg"));
        QCOMPARE(restored.sizeBytes, qint64(originalBytes.size()));
        composer.send();
        QCOMPARE(client.fileSends, 2);
        QVERIFY(client.lastFilePath.endsWith(QStringLiteral("pic.jpg")));
        QCOMPARE(readAll(client.lastFilePath), originalBytes);
    }

    // The size choices describe the picture the user reviewed, never the pre-edit
    // file an image edit keeps for its own undo.
    void aSizeVariantKeepsTheEditedCropAndUndoRestoresIt()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setImageMetadataMode(QStringLiteral("keep"));
        QTemporaryDir dir;
        const QByteArray original = gradientJpeg(1200, 400, 95);
        const QString path = writeFile(dir, QStringLiteral("wide.jpg"),
                                       original);
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();

        const QVariantMap preview = queue->renderImageEdit(
            0, 0.5, 0.0, 1.0, 1.0, 0, false, {});
        QVERIFY(preview.contains(QStringLiteral("url")));
        QVERIFY(queue->commitImageEdit(0));
        const QString editedPath = queue->entries().first().localPath;
        const QByteArray editedBytes = readAll(editedPath);
        QVERIFY(editedPath != path);
        QCOMPARE(queue->entries().first().width, 600);
        QCOMPARE(queue->entries().first().height, 400);
        QCOMPARE(queue->entries().first().sourcePath, path);

        QVariantMap applied = applySizeVariantForTest(queue, 0,
                                                      QStringLiteral("smaller"));
        QVERIFY2(applied.value(QStringLiteral("error")).toString().isEmpty(),
                 qPrintable(applied.value(QStringLiteral("error")).toString()));
        QVERIFY(!applied.value(QStringLiteral("pending")).toBool());
        const auto &variant = queue->entries().first();
        QCOMPARE(variant.width, 600);
        QCOMPARE(variant.height, 400);
        QVERIFY(QFileInfo::exists(editedPath));
        QCOMPARE(readAll(editedPath), editedBytes);
        QCOMPARE(readAll(path), original);

        applied = applySizeVariantForTest(queue, 0, QStringLiteral("original"));
        QVERIFY(applied.value(QStringLiteral("error")).toString().isEmpty());
        const auto &restored = queue->entries().first();
        QCOMPARE(restored.localPath, editedPath);
        QCOMPARE(restored.width, 600);
        QCOMPARE(restored.height, 400);
        QCOMPARE(readAll(restored.localPath), editedBytes);

        applied = applySizeVariantForTest(queue, 0, QStringLiteral("smaller"));
        QVERIFY(applied.value(QStringLiteral("error")).toString().isEmpty());
        const QString rendition = queue->entries().first().localPath;
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(readAll(client.lastFilePath), readAll(rendition));
        QImage uploaded;
        QVERIFY(uploaded.loadFromData(readAll(client.lastFilePath)));
        QCOMPARE(uploaded.size(), QSize(600, 400));
        QCOMPARE(readAll(client.lastFilePath), readAll(rendition));
    }

    // Re-opening the choices after a rendition must still measure against the
    // pre-variant rendition, not against the rendition already chosen.
    void aSecondSizeChoiceQueryStillReportsThePreVariantBytes()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray original = gradientJpeg(1200, 400, 95);
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("wide.jpg"), original)));
        auto *queue = composer.attachments();

        QVariantMap first;
        QVERIFY(QMetaObject::invokeMethod(queue, "sizeVariants",
                                          Q_RETURN_ARG(QVariantMap, first),
                                          Q_ARG(int, 0)));
        const qint64 originalBytes =
            first.value(QStringLiteral("originalBytes")).toLongLong();
        QCOMPARE(originalBytes, qint64(original.size()));

        const QVariantMap applied =
            applySizeVariantForTest(queue, 0, QStringLiteral("smaller"));
        QVERIFY(applied.value(QStringLiteral("error")).toString().isEmpty());
        QVERIFY(queue->entries().first().sizeBytes < originalBytes);

        QVariantMap second;
        QVERIFY(QMetaObject::invokeMethod(queue, "sizeVariants",
                                          Q_RETURN_ARG(QVariantMap, second),
                                          Q_ARG(int, 0)));
        QCOMPARE(second.value(QStringLiteral("originalBytes")).toLongLong(),
                 originalBytes);
        QCOMPARE(second.value(QStringLiteral("originalLabel")).toString(),
                 AttachmentQueueModel::humanSize(originalBytes));
        const QVariantMap balanced =
            second.value(QStringLiteral("balanced")).toMap();
        QCOMPARE(balanced.value(QStringLiteral("over")).toBool(), false);
        QCOMPARE(balanced.value(QStringLiteral("bytes")).toLongLong(),
                 first.value(QStringLiteral("balanced")).toMap()
                     .value(QStringLiteral("bytes")).toLongLong());
    }

    void aLargeSizeVariantIsPreparedOffTheGuiThreadAndUploadsItsCountedBytes()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        QVERIFY(root.isValid() && dir.isValid());
        lightning::portable::setMediaScratchRootOverrideForTest(root.path());
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setImageMetadataMode(QStringLiteral("keep"));
        const QString path = writeFile(dir, QStringLiteral("camera.jpg"),
                                       largeJpegWithGps());
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();

        QSignalSpy countsReady(queue,
                               SIGNAL(sizeVariantsReady(int, QVariantMap)));
        QVariantMap pendingCounts;
        QVERIFY(QMetaObject::invokeMethod(queue, "sizeVariants",
                                          Q_RETURN_ARG(QVariantMap, pendingCounts),
                                          Q_ARG(int, 0)));
        QVERIFY(pendingCounts.value(QStringLiteral("pending")).toBool());
        settlePool();
        QCOMPARE(countsReady.count(), 1);
        const QVariantMap counts = countsReady.at(0).at(1).toMap();
        const qint64 balancedBytes = counts.value(QStringLiteral("balanced"))
                                         .toMap()
                                         .value(QStringLiteral("bytes"))
                                         .toLongLong();
        QVERIFY(balancedBytes > 0);

        QSignalSpy applied(queue,
                           SIGNAL(sizeVariantApplied(int, QString)));
        stalltrace::resetGuiWork();
        const QVariantMap result =
            applySizeVariantForTest(queue, 0, QStringLiteral("balanced"));
        QCOMPARE(stalltrace::guiWorkCalls("image-variant-apply"), 0);
        QVERIFY(result.value(QStringLiteral("pending")).toBool());
        QVERIFY(result.value(QStringLiteral("error")).toString().isEmpty());
        settlePool();
        QCOMPARE(applied.count(), 1);
        QCOMPARE(applied.at(0).at(0).toInt(),
                 result.value(QStringLiteral("request")).toInt());
        QCOMPARE(applied.at(0).at(1).toString(), QString());
        QCOMPARE(queue->entries().first().sizeBytes, balancedBytes);
        QCOMPARE(QFileInfo(queue->entries().first().localPath).size(),
                 balancedBytes);

        const QString rendition = queue->entries().first().localPath;
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(readAll(client.lastFilePath), readAll(rendition));
        QCOMPARE(readAll(client.lastFilePath).size(), int(balancedBytes));
    }

    // An edit after a size choice must replace the reviewed baseline, or the
    // "Original"/"Balanced" choices would send the pre-edit picture.
    void anEditAfterASizeChoiceBecomesTheNewOriginal()
    {
        for (const QString &finalChoice :
             {QStringLiteral("balanced"), QStringLiteral("original")}) {
            FakeClient client;
            MessageComposer composer;
            composer.setClient(&client);
            composer.setRoomId(QStringLiteral("!room:example.org"));
            composer.setImageMetadataMode(QStringLiteral("keep"));
            QTemporaryDir dir;
            const QString path = writeFile(dir, QStringLiteral("wide.jpg"),
                                           gradientJpeg(1200, 400, 95));
            composer.addAttachment(QUrl::fromLocalFile(path));
            auto *queue = composer.attachments();

            QVariantMap applied = applySizeVariantForTest(
                queue, 0, QStringLiteral("smaller"));
            QVERIFY2(applied.value(QStringLiteral("error")).toString().isEmpty(),
                     qPrintable(applied.value(QStringLiteral("error")).toString()));
            QVERIFY(queue->entries().first().keptOriginal);

            const QVariantMap preview = queue->renderImageEdit(
                0, 0.0, 0.0, 0.5, 1.0, 0, false, {});
            QVERIFY(preview.contains(QStringLiteral("url")));
            QVERIFY(queue->commitImageEdit(0));
            const QString editedPath = queue->entries().first().localPath;
            const QByteArray editedBytes = readAll(editedPath);
            QCOMPARE(queue->entries().first().width, 600);
            QCOMPARE(queue->entries().first().height, 400);
            QVERIFY2(!queue->entries().first().keptOriginal,
                     "the edit did not become the new reviewed baseline");

            QVariantMap counts;
            QVERIFY(QMetaObject::invokeMethod(queue, "sizeVariants",
                                              Q_RETURN_ARG(QVariantMap, counts),
                                              Q_ARG(int, 0)));
            QCOMPARE(counts.value(QStringLiteral("originalBytes")).toLongLong(),
                     qint64(editedBytes.size()));

            applied = applySizeVariantForTest(queue, 0, finalChoice);
            QVERIFY2(applied.value(QStringLiteral("error")).toString().isEmpty(),
                     qPrintable(applied.value(QStringLiteral("error")).toString()));
            QCOMPARE(queue->entries().first().width, 600);
            QCOMPARE(queue->entries().first().height, 400);

            composer.send();
            QCOMPARE(client.fileSends, 1);
            QImage uploaded;
            QVERIFY(uploaded.loadFromData(readAll(client.lastFilePath)));
            QCOMPARE(uploaded.size(), QSize(600, 400));
            if (finalChoice == QStringLiteral("original"))
                QCOMPARE(readAll(client.lastFilePath), editedBytes);
        }
    }

    // The size choices must never describe a file the tray did not admit.
    void aChangedSourceIsNotOfferedAsASizeChoice()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QString path = writeFile(dir, QStringLiteral("wide.jpg"),
                                       gradientJpeg(1200, 400, 95));
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();
        QCOMPARE(queue->entries().first().localPath, path);
        QCOMPARE(queue->entries().first().converted, false);

        QCOMPARE(writeFile(dir, QStringLiteral("wide.jpg"),
                           gradientJpeg(300, 300, 95)),
                 path);

        QVariantMap counts;
        QVERIFY(QMetaObject::invokeMethod(queue, "sizeVariants",
                                          Q_RETURN_ARG(QVariantMap, counts),
                                          Q_ARG(int, 0)));
        QCOMPARE(counts.value(QStringLiteral("available")).toBool(), false);
        QVERIFY2(!counts.value(QStringLiteral("error")).toString().isEmpty(),
                 "a changed source was not offered, but no reason was given");

        const QVariantMap applied =
            applySizeVariantForTest(queue, 0, QStringLiteral("balanced"));
        QVERIFY2(!applied.value(QStringLiteral("error")).toString().isEmpty(),
                 "the changed source was still turned into a size choice");
        QVERIFY(!applied.value(QStringLiteral("pending")).toBool());
        QCOMPARE(queue->entries().first().localPath, path);
        QCOMPARE(queue->entries().first().converted, false);

        // The size choice is refused, but the reviewed snapshot still sends.
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QImage uploaded;
        QVERIFY(uploaded.loadFromData(readAll(client.lastFilePath)));
        QCOMPARE(uploaded.size(), QSize(1200, 400));
        QCOMPARE(queue->entries().first().state,
                 QStringLiteral("dispatching"));
    }

    // A pending rendition belongs to the content it was counted for; "Original"
    // must drop it instead of letting it land later.
    void choosingOriginalWhileAVariantIsPreparingDropsThePreparedCopy()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QString path = writeFile(dir, QStringLiteral("camera.jpg"),
                                       largeJpegWithGps());
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();
        const qint64 originalSize = queue->entries().first().sizeBytes;
        QSignalSpy applied(queue, SIGNAL(sizeVariantApplied(int, QString)));

        const QVariantMap result =
            applySizeVariantForTest(queue, 0, QStringLiteral("balanced"));
        QVERIFY2(result.value(QStringLiteral("error")).toString().isEmpty(),
                 qPrintable(result.value(QStringLiteral("error")).toString()));
        QVERIFY(result.value(QStringLiteral("pending")).toBool());

        // Nothing was kept yet, so this is a no-op that must still cancel the
        // in-flight choice.
        const QVariantMap noop =
            applySizeVariantForTest(queue, 0, QStringLiteral("original"));
        QVERIFY(noop.value(QStringLiteral("error")).toString().isEmpty());
        QVERIFY(!noop.value(QStringLiteral("pending")).toBool());

        settlePool();
        QCOMPARE(queue->entries().first().localPath, path);
        QCOMPARE(queue->entries().first().sizeBytes, originalSize);
        QVERIFY(!queue->entries().first().converted);
        QCOMPARE(applied.count(), 0);
    }

    void anAnimatedWebpHasNoSizeVariants()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QString path = writeFile(dir, QStringLiteral("loop.webp"),
                                       animatedWebp());
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();
        QCOMPARE(queue->entries().first().mime, QStringLiteral("image/webp"));

        QVariantMap counts;
        QVERIFY(QMetaObject::invokeMethod(queue, "sizeVariants",
                                          Q_RETURN_ARG(QVariantMap, counts),
                                          Q_ARG(int, 0)));
        QCOMPARE(counts.value(QStringLiteral("available")).toBool(), false);
        QCOMPARE(counts.value(QStringLiteral("error")).toString(),
                 QStringLiteral("Animated images are sent at their original size."));

        const QVariantMap applied =
            applySizeVariantForTest(queue, 0, QStringLiteral("balanced"));
        QVERIFY(!applied.value(QStringLiteral("error")).toString().isEmpty());
        QCOMPARE(queue->entries().first().localPath, path);
        QCOMPARE(queue->entries().first().converted, false);
    }

    void anAnimatedPngHasNoSizeVariants()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray apng = animatedPng();
        const QString path = writeFile(dir, QStringLiteral("loop.png"), apng);
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();
        QCOMPARE(queue->rowCount(), 1);
        QCOMPARE(queue->entries().first().mime, QStringLiteral("image/png"));

        QVariantMap counts;
        QVERIFY(QMetaObject::invokeMethod(queue, "sizeVariants",
                                          Q_RETURN_ARG(QVariantMap, counts),
                                          Q_ARG(int, 0)));
        QCOMPARE(counts.value(QStringLiteral("available")).toBool(), false);
        QCOMPARE(counts.value(QStringLiteral("error")).toString(),
                 QStringLiteral("Animated images are sent at their original size."));

        const QVariantMap applied =
            applySizeVariantForTest(queue, 0, QStringLiteral("balanced"));
        QVERIFY2(!applied.value(QStringLiteral("error")).toString().isEmpty(),
                 "an animated PNG was turned into a flattened size choice");
        QCOMPARE(queue->entries().first().localPath, path);
        QCOMPARE(queue->entries().first().converted, false);
        QCOMPARE(readAll(path), apng);

        // Control: a static PNG still gets variants.
        QImage stillImage(1200, 800, QImage::Format_RGB32);
        for (int y = 0; y < stillImage.height(); ++y)
            for (int x = 0; x < stillImage.width(); ++x)
                stillImage.setPixel(x, y, qRgb(x * 7 % 256, y * 11 % 256, 128));
        QByteArray stillBytes;
        {
            QBuffer buffer(&stillBytes);
            QVERIFY(buffer.open(QIODevice::WriteOnly));
            QVERIFY(stillImage.save(&buffer, "PNG"));
        }
        const QString still = writeFile(dir, QStringLiteral("still.png"),
                                        stillBytes);
        composer.addAttachment(QUrl::fromLocalFile(still));
        QCOMPARE(queue->rowCount(), 2);
        QVERIFY(QMetaObject::invokeMethod(queue, "sizeVariants",
                                          Q_RETURN_ARG(QVariantMap, counts),
                                          Q_ARG(int, 1)));
        QCOMPARE(counts.value(QStringLiteral("available")).toBool(), true);
    }

    // The stored EXIF orientation decides what the user reviewed; counts and the
    // uploaded rendition must match that upright picture after a metadata strip.
    void aSizeChoiceOfARotatedPhotoCountsAndUploadsUpright()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setImageMetadataMode(QStringLiteral("all"));
        QTemporaryDir dir;
        const QString path = writeFile(dir, QStringLiteral("turned.jpg"),
                                       rotatedGradientJpeg(1200, 400, 6, 95));
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();
        QCOMPARE(queue->entries().first().width, 400);
        QCOMPARE(queue->entries().first().height, 1200);

        QVariantMap counts;
        QVERIFY(QMetaObject::invokeMethod(queue, "sizeVariants",
                                          Q_RETURN_ARG(QVariantMap, counts),
                                          Q_ARG(int, 0)));
        const QVariantMap balanced =
            counts.value(QStringLiteral("balanced")).toMap();
        QCOMPARE(balanced.value(QStringLiteral("width")).toInt(), 400);
        QCOMPARE(balanced.value(QStringLiteral("height")).toInt(), 1200);
        QVERIFY(balanced.value(QStringLiteral("bytes")).toLongLong()
                < qint64(QFileInfo(path).size()));

        const QVariantMap applied =
            applySizeVariantForTest(queue, 0, QStringLiteral("balanced"));
        QVERIFY2(applied.value(QStringLiteral("error")).toString().isEmpty(),
                 qPrintable(applied.value(QStringLiteral("error")).toString()));
        QCOMPARE(queue->entries().first().width, 400);
        QCOMPARE(queue->entries().first().height, 1200);

        composer.send();
        QCOMPARE(client.fileSends, 1);
        const QImage uploaded = renderedUpright(readAll(client.lastFilePath));
        QVERIFY2(!uploaded.isNull(), "the uploaded rendition did not decode");
        QCOMPARE(uploaded.size(), QSize(400, 1200));
    }

    // Same size and mtime, different inode: only the admitted identity can
    // tell that the reviewed file is gone.
    void aSameStatReplacementIsNotOfferedAsASizeChoice()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray first = jpegWithTaggedComment(640, 480, 95, 'a');
        const QByteArray second = jpegWithTaggedComment(640, 480, 95, 'b');
        QCOMPARE(first.size(), second.size());
        QVERIFY(first != second);
        const QString path = writeFile(dir, QStringLiteral("photo.jpg"), first);
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();
        const qint64 admittedSize = QFileInfo(path).size();
        const QDateTime admittedTime = QFileInfo(path).lastModified();
        QVERIFY(replaceWithSameStatFile(dir, path, second));
        QCOMPARE(QFileInfo(path).size(), admittedSize);
        QCOMPARE(QFileInfo(path).lastModified(), admittedTime);

        QVariantMap counts;
        QVERIFY(QMetaObject::invokeMethod(queue, "sizeVariants",
                                          Q_RETURN_ARG(QVariantMap, counts),
                                          Q_ARG(int, 0)));
        QCOMPARE(counts.value(QStringLiteral("available")).toBool(), false);
        QVERIFY2(!counts.value(QStringLiteral("error")).toString().isEmpty(),
                 "a same-stat replacement was offered without a reason");

        const QVariantMap applied =
            applySizeVariantForTest(queue, 0, QStringLiteral("balanced"));
        QVERIFY(!applied.value(QStringLiteral("error")).toString().isEmpty());
        QCOMPARE(queue->entries().first().localPath, path);
        QCOMPARE(queue->entries().first().converted, false);
    }

    void aSameStatReplacementSendsTheReviewedBytes()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray first = jpegWithTaggedComment(640, 480, 95, 'a');
        const QByteArray second = jpegWithTaggedComment(640, 480, 95, 'b');
        QCOMPARE(first.size(), second.size());
        const QString path = writeFile(dir, QStringLiteral("photo.jpg"), first);
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();
        QVERIFY(replaceWithSameStatFile(dir, path, second));

        // The snapshot taken at admission is sent, never the replacement.
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(readAll(client.lastFilePath), first);
        QCOMPARE(queue->entries().first().state,
                 QStringLiteral("dispatching"));
        Q_EMIT client.attachmentQueueFinished(
            client.lastOpId, QStringLiteral("!room:example.org"), true, {});

        // Control: an untouched file still uploads.
        const QString clean = writeFile(dir, QStringLiteral("clean.jpg"),
                                        gradientJpeg(640, 480, 95));
        composer.addAttachment(QUrl::fromLocalFile(clean));
        composer.send();
        QCOMPARE(client.fileSends, 2);
        QCOMPARE(readAll(client.lastFilePath), readAll(clean));
    }

    // A size choice is a change of what will be sent, not a reason to drop a
    // send the user already requested.
    void aSizeChoiceDoesNotCancelAnAlreadyRequestedSend()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QString first = writeFile(dir, QStringLiteral("a.jpg"),
                                        gradientJpeg(640, 480, 95));
        const QString second = writeFile(dir, QStringLiteral("b.jpg"),
                                         gradientJpeg(640, 480, 95));
        composer.addAttachment(QUrl::fromLocalFile(first));
        composer.addAttachment(QUrl::fromLocalFile(second));
        auto *queue = composer.attachments();

        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(readAll(client.lastFilePath), readAll(first));
        QVERIFY(queue->entries().at(1).sendRequested);

        const QVariantMap applied =
            applySizeVariantForTest(queue, 1, QStringLiteral("smaller"));
        QVERIFY2(applied.value(QStringLiteral("error")).toString().isEmpty(),
                 qPrintable(applied.value(QStringLiteral("error")).toString()));
        QVERIFY(!applied.value(QStringLiteral("pending")).toBool());
        QVERIFY2(queue->entries().at(1).sendRequested,
                 "a size choice cancelled the requested send");
        const QString rendition = queue->entries().at(1).localPath;
        QVERIFY(rendition != second);

        Q_EMIT client.attachmentQueueFinished(
            client.lastOpId, QStringLiteral("!room:example.org"), true, {});
        QCOMPARE(client.fileSends, 2);
        QCOMPARE(readAll(client.lastFilePath), readAll(rendition));
    }

    // The menu must keep referring to the attachment it was opened for, even
    // when removing another row renumbers the tray while counts are computed.
    void aCountRequestForOneAttachmentSurvivesRemovingAnother()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setImageMetadataMode(QStringLiteral("keep"));
        QTemporaryDir dir;
        const QString a = writeFile(dir, QStringLiteral("a.jpg"),
                                    largeJpegWithGps());
        const QString b = writeFile(dir, QStringLiteral("b.jpg"),
                                    largeJpegWithGps());
        const QString c = writeFile(dir, QStringLiteral("c.jpg"),
                                    gradientJpeg(640, 480, 95));
        composer.addAttachment(QUrl::fromLocalFile(a));
        composer.addAttachment(QUrl::fromLocalFile(b));
        composer.addAttachment(QUrl::fromLocalFile(c));
        auto *queue = composer.attachments();
        const qint64 cBytes = QFileInfo(c).size();

        QVariantMap counts;
        {
            PoolHold hold;
            QVERIFY(hold.held());
            QVERIFY(QMetaObject::invokeMethod(queue, "sizeVariants",
                                              Q_RETURN_ARG(QVariantMap, counts),
                                              Q_ARG(int, 1)));
            QVERIFY(counts.value(QStringLiteral("pending")).toBool());
            const quint64 bId = counts.value(QStringLiteral("attachmentId"))
                                    .toULongLong();
            const QString bRendition =
                counts.value(QStringLiteral("rendition")).toString();
            queue->removeAt(0);
            QCOMPARE(queue->rowCount(), 2);
            QCOMPARE(queue->entries().at(0).fileName, QStringLiteral("b.jpg"));
            QVariantMap applied;
            if (!QMetaObject::invokeMethod(
                    queue, "applySizeVariantById",
                    Q_RETURN_ARG(QVariantMap, applied), Q_ARG(quint64, bId),
                    Q_ARG(QString, QStringLiteral("balanced")),
                    Q_ARG(QString, bRendition))) {
                // Old tree: the menu only held the row it was opened at.
                applied = applySizeVariantForTest(queue, 1,
                                                  QStringLiteral("balanced"));
            }
            QVERIFY2(applied.value(QStringLiteral("error")).toString().isEmpty(),
                     qPrintable(applied.value(QStringLiteral("error"))
                                    .toString()));
            hold.release();
        }
        settlePool();
        QCOMPARE(queue->rowCount(), 2);
        QCOMPARE(queue->entries().at(0).fileName, QStringLiteral("b.jpg"));
        QVERIFY2(queue->entries().at(0).localPath != b,
                 "the choice did not reach the attachment it was made for");
        QVERIFY(queue->entries().at(0).sizeBytes < QFileInfo(b).size());
        QCOMPARE(queue->entries().at(1).localPath, c);
        QCOMPARE(queue->entries().at(1).sizeBytes, cBytes);
    }

    // A file swapped in while a rendition job waits must not become the
    // upload; the admitted bytes are gone, so a queued Send fails honestly.
    void aSourceReplacedWhileARenditionIsPreparingIsRefusedAndNotUploaded()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        QVERIFY(root.isValid() && dir.isValid());
        lightning::portable::setMediaScratchRootOverrideForTest(root.path());
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setImageMetadataMode(QStringLiteral("keep"));
        const QString path = writeFile(dir, QStringLiteral("camera.jpg"),
                                       largeJpegWithGps());
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();
        QSignalSpy applied(queue, SIGNAL(sizeVariantApplied(int, QString)));

        {
            PoolHold hold;
            QVERIFY(hold.held());
            const QVariantMap pending = applySizeVariantForTest(
                queue, 0, QStringLiteral("balanced"));
            QVERIFY(pending.value(QStringLiteral("pending")).toBool());
            composer.send();
            QCOMPARE(client.fileSends, 0);
            QVERIFY(QFile::remove(path));
            const QString replaced =
                writeFile(dir, QStringLiteral("camera.jpg"),
                          gradientJpeg(1200, 800, 80));
            QVERIFY(!replaced.isEmpty());
        }
        settlePool();

        QCOMPARE(client.fileSends, 0);
        QCOMPARE(queue->rowCount(), 1);
        const auto &entry = queue->entries().first();
        QCOMPARE(entry.state, QStringLiteral("failed"));
        QVERIFY2(entry.error.contains(QStringLiteral("changed")),
                 qPrintable(entry.error));
        QCOMPARE(entry.localPath, path);
        QVERIFY(!entry.keptOriginal);
        QCOMPARE(applied.count(), 1);
        QVERIFY(!applied.at(0).at(1).toString().isEmpty());
    }

    // A Send queued behind an earlier upload must wait for the chosen copy and
    // never fall back to the larger original.
    void aSendWaitsForTheChosenRenditionAndNeverUploadsTheOriginal()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        QVERIFY(root.isValid() && dir.isValid());
        lightning::portable::setMediaScratchRootOverrideForTest(root.path());
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        composer.setRoomId(room);
        composer.setImageMetadataMode(QStringLiteral("keep"));
        const QString first = writeFile(dir, QStringLiteral("first.jpg"),
                                        gradientJpeg(640, 480, 95));
        const QString second = writeFile(dir, QStringLiteral("second.jpg"),
                                         largeJpegWithGps());
        composer.addAttachment(QUrl::fromLocalFile(first));
        composer.addAttachment(QUrl::fromLocalFile(second));
        auto *queue = composer.attachments();

        {
            PoolHold hold;
            QVERIFY(hold.held());
            const QVariantMap pending = applySizeVariantForTest(
                queue, 1, QStringLiteral("balanced"));
            QVERIFY(pending.value(QStringLiteral("pending")).toBool());
            composer.send();
            QCOMPARE(client.fileSends, 1);
            QCOMPARE(readAll(client.lastFilePath), readAll(first));

            // The earlier upload finishes while the chosen copy is still on
            // the blocked worker: the second row must not leave as original.
            Q_EMIT client.attachmentQueueFinished(client.lastOpId, room, true,
                                                  {});
            QCOMPARE(client.fileSends, 1);
            QVERIFY(!client.sent.contains(room + QLatin1Char('|') + second));
            hold.release();
        }
        settlePool();

        QCOMPARE(client.fileSends, 2);
        QCOMPARE(queue->rowCount(), 1);
        const auto &entry = queue->entries().first();
        QCOMPARE(entry.fileName, QStringLiteral("second.jpg"));
        const QString rendition = entry.localPath;
        QVERIFY2(rendition != second,
                 "the original was uploaded instead of the chosen copy");
        QCOMPARE(readAll(client.lastFilePath), readAll(rendition));
        QCOMPARE(readAll(rendition).size(), int(entry.sizeBytes));
        QVERIFY(entry.sizeBytes < QFileInfo(second).size());
    }

    // Scheduling is synchronous, so a chosen copy still preparing cannot be
    // awaited: surface that instead of scheduling the original or dropping it.
    void aScheduledSendFailsHonestlyWhileTheChosenRenditionIsPreparing()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setImageMetadataMode(QStringLiteral("keep"));
        QTemporaryDir dir;
        const QString path = writeFile(dir, QStringLiteral("camera.jpg"),
                                       largeJpegWithGps());
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();

        {
            PoolHold hold;
            QVERIFY(hold.held());
            const QVariantMap pending = applySizeVariantForTest(
                queue, 0, QStringLiteral("balanced"));
            QVERIFY(pending.value(QStringLiteral("pending")).toBool());
            const QVariantMap prepared = composer.prepareAttachmentsForSchedule(
                QStringLiteral("!room:example.org"), QStringLiteral("later"),
                {});
            QVERIFY(prepared.value(QStringLiteral("media")).toList().isEmpty());
            QVERIFY2(prepared.value(QStringLiteral("error")).toString().contains(
                         QStringLiteral("still preparing")),
                     qPrintable(prepared.value(QStringLiteral("error")).toString()));
            // Refused before any row was captioned or dispatched: the tray is
            // untouched and a retry can still schedule it.
            QCOMPARE(queue->entries().first().state, QStringLiteral("queued"));
            QVERIFY(!queue->entries().first().sendRequested);
            QCOMPARE(queue->entries().first().caption, QString());
            QCOMPARE(client.fileSends, 0);
            QVERIFY(client.scheduledCaptions.isEmpty());
            hold.release();
        }
        settlePool();
        QCOMPARE(client.fileSends, 0);
    }

    // A Send queued while the chosen copy prepares must resume on the source
    // the user then explicitly picked, without adopting the stale worker.
    void aSendWhileARenditionIsPreparingResumesOnTheSelectedOriginal()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        const QString room = QStringLiteral("!room:example.org");
        composer.setRoomId(room);
        composer.setImageMetadataMode(QStringLiteral("keep"));
        QTemporaryDir dir;
        const QString big = writeFile(dir, QStringLiteral("photo.jpg"),
                                      largeJpegWithGps());
        const QString small = writeFile(dir, QStringLiteral("note.txt"),
                                        QByteArrayLiteral("note"));
        composer.addAttachment(QUrl::fromLocalFile(big));
        composer.addAttachment(QUrl::fromLocalFile(small));
        auto *queue = composer.attachments();

        QVariantMap pending;
        {
            PoolHold hold;
            QVERIFY(hold.held());
            pending = applySizeVariantForTest(queue, 0,
                                              QStringLiteral("balanced"));
            QVERIFY(pending.value(QStringLiteral("pending")).toBool());
            composer.send();
            QCOMPARE(client.fileSends, 0);

            const QVariantMap original =
                applySizeVariantForTest(queue, 0, QStringLiteral("original"));
            QVERIFY2(original.value(QStringLiteral("error")).toString().isEmpty(),
                     qPrintable(original.value(QStringLiteral("error")).toString()));
            QCOMPARE(client.fileSends, 1);
            QCOMPARE(readAll(client.lastFilePath), readAll(big));
            QVERIFY(queue->entries().at(0).sendRequested);
            QCOMPARE(queue->entries().at(0).state,
                     QStringLiteral("dispatching"));
            QCOMPARE(queue->entries().at(0).localPath, big);
            QVERIFY(!queue->entries().at(0).converted);
            hold.release();
        }
        settlePool();
        // The stale worker lands after the choice is settled: no adoption and
        // no second upload of the original under a rendition.
        QCOMPARE(queue->entries().at(0).localPath, big);
        QVERIFY(!queue->entries().at(0).converted);
        QCOMPARE(client.fileSends, 1);

        // Later queued sends progress once the first upload lands.
        Q_EMIT client.attachmentQueueFinished(client.lastOpId, room, true, {});
        QTRY_COMPARE_WITH_TIMEOUT(client.fileSends, 2, 30000);
        QCOMPARE(readAll(client.lastFilePath), readAll(small));
    }

    // Same size and mtime with a new identity: ordinary send and queued
    // rendition preparation must both refuse it, using the opened source.
    void aSameStatReplacementIsRefusedThroughTheOpenedSource()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        QVERIFY(root.isValid() && dir.isValid());
        lightning::portable::setMediaScratchRootOverrideForTest(root.path());
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setImageMetadataMode(QStringLiteral("keep"));
        auto *queue = composer.attachments();

        // Ordinary send.
        const QByteArray first = largeJpegWithMarker('a');
        const QByteArray second = largeJpegWithMarker('b');
        QCOMPARE(first.size(), second.size());
        const QString path = writeFile(dir, QStringLiteral("photo.jpg"), first);
        composer.addAttachment(QUrl::fromLocalFile(path));
        QVERIFY(replaceWithSameStatFile(dir, path, second));
        // The snapshot taken at admission sends; the replacement does not.
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(readAll(client.lastFilePath), first);
        Q_EMIT client.attachmentQueueFinished(
            client.lastOpId, QStringLiteral("!room:example.org"), true, {});
        QCOMPARE(queue->rowCount(), 0);

        // Queued rendition preparation.
        const QString prep = writeFile(dir, QStringLiteral("prep.jpg"), first);
        composer.addAttachment(QUrl::fromLocalFile(prep));
        QSignalSpy applied(queue, SIGNAL(sizeVariantApplied(int, QString)));
        {
            PoolHold hold;
            QVERIFY(hold.held());
            const QVariantMap pending = applySizeVariantForTest(
                queue, 0, QStringLiteral("balanced"));
            QVERIFY(pending.value(QStringLiteral("pending")).toBool());
            QVERIFY(replaceWithSameStatFile(dir, prep, second));
            hold.release();
        }
        settlePool();
        QCOMPARE(applied.count(), 1);
        QVERIFY(!applied.at(0).at(1).toString().isEmpty());
        QCOMPARE(queue->entries().first().localPath, prep);
        QVERIFY(!queue->entries().first().converted);
        // The rendition was refused, so the reviewed original snapshot sends.
        composer.send();
        QCOMPARE(client.fileSends, 2);
        QCOMPARE(readAll(client.lastFilePath), first);
        Q_EMIT client.attachmentQueueFinished(
            client.lastOpId, QStringLiteral("!room:example.org"), true, {});

        // Unchanged control.
        const QString clean = writeFile(dir, QStringLiteral("clean.jpg"),
                                        largeJpegWithMarker('c'));
        composer.addAttachment(QUrl::fromLocalFile(clean));
        composer.send();
        QCOMPARE(client.fileSends, 3);
        QCOMPARE(readAll(client.lastFilePath), readAll(clean));
    }

    // A highly compressible photo can be under the byte threshold and still
    // too many pixels to encode inline: both counting and applying must use
    // the worker.
    void aCompressedPhotoAboveThePixelThresholdCountsAndAppliesOffTheGuiThread()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setImageMetadataMode(QStringLiteral("keep"));
        QTemporaryDir dir;
        const QByteArray bytes = smoothJpeg(1600, 1200, 95);
        QVERIFY(bytes.size() < ImageSendPrep::kBackgroundBytes);
        QVERIFY(1600 * 1200 >= AttachmentQueueModel::kBackgroundEditPixels);
        const QString path = writeFile(dir, QStringLiteral("flat.jpg"), bytes);
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();

        stalltrace::resetGuiWork();
        QVariantMap pending;
        QVERIFY(QMetaObject::invokeMethod(queue, "sizeVariants",
                                          Q_RETURN_ARG(QVariantMap, pending),
                                          Q_ARG(int, 0)));
        QVERIFY2(pending.value(QStringLiteral("pending")).toBool(),
                 "counting a large-pixel photo ran inline");
        QCOMPARE(stalltrace::guiWorkCalls("image-variants"), 0);
        settlePool();

        stalltrace::resetGuiWork();
        const QVariantMap applied =
            applySizeVariantForTest(queue, 0, QStringLiteral("balanced"));
        QVERIFY2(applied.value(QStringLiteral("pending")).toBool(),
                 "applying a large-pixel photo ran inline");
        QCOMPARE(stalltrace::guiWorkCalls("image-variant-apply"), 0);
        settlePool();
        QVERIFY(queue->entries().first().converted);
    }

    // Previews are bounded, in memory, and follow the reviewed Original and
    // the selected rendition rather than the currently chosen file.
    void sizePreviewsRenderTheActualOriginalAndTheSelectedRendition()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setImageMetadataMode(QStringLiteral("keep"));
        QTemporaryDir dir;
        const QString path = writeFile(dir, QStringLiteral("photo.jpg"),
                                       smoothJpeg(1000, 800, 95));
        composer.addAttachment(QUrl::fromLocalFile(path));
        auto *queue = composer.attachments();

        QVariantMap original;
        QVERIFY(QMetaObject::invokeMethod(queue, "previewSizeVariant",
                                          Q_RETURN_ARG(QVariantMap, original),
                                          Q_ARG(int, 0),
                                          Q_ARG(QString, QStringLiteral("original"))));
        QCOMPARE(original.value(QStringLiteral("width")).toInt(), 1000);
        QCOMPARE(original.value(QStringLiteral("height")).toInt(), 800);
        const QString originalImage =
            original.value(QStringLiteral("image")).toString();
        QVERIFY(originalImage.startsWith(QStringLiteral("data:image/")));
        QCOMPARE(original.value(QStringLiteral("attachmentId")).toULongLong(),
                 queue->entries().first().attachmentId);

        QVariantMap balanced;
        QVERIFY(QMetaObject::invokeMethod(queue, "previewSizeVariant",
                                          Q_RETURN_ARG(QVariantMap, balanced),
                                          Q_ARG(int, 0),
                                          Q_ARG(QString, QStringLiteral("balanced"))));
        QVERIFY2(balanced.value(QStringLiteral("image")).toString()
                     != originalImage,
                 "the encoded rendition previewed the same bytes as Original");

        const QVariantMap applied =
            applySizeVariantForTest(queue, 0, QStringLiteral("balanced"));
        QVERIFY(applied.value(QStringLiteral("error")).toString().isEmpty());
        QVERIFY(queue->entries().first().keptOriginal);

        // Reopening after the choice must still preview the admitted Original.
        QVariantMap again;
        QVERIFY(QMetaObject::invokeMethod(queue, "previewSizeVariant",
                                          Q_RETURN_ARG(QVariantMap, again),
                                          Q_ARG(int, 0),
                                          Q_ARG(QString, QStringLiteral("original"))));
        QCOMPARE(again.value(QStringLiteral("image")).toString(), originalImage);
        QCOMPARE(again.value(QStringLiteral("width")).toInt(), 1000);
        QVERIFY(!again.value(QStringLiteral("rendition")).toString().isEmpty());

        QVariantMap smaller;
        QVERIFY(QMetaObject::invokeMethod(queue, "previewSizeVariant",
                                          Q_RETURN_ARG(QVariantMap, smaller),
                                          Q_ARG(int, 0),
                                          Q_ARG(QString, QStringLiteral("smaller"))));
        QVERIFY(smaller.value(QStringLiteral("image")).toString()
                != originalImage);
        QVERIFY(smaller.value(QStringLiteral("image")).toString()
                != balanced.value(QStringLiteral("image")).toString());
        // The applied rendition is the one the balanced preview described.
        QCOMPARE(queue->entries().first().width,
                 balanced.value(QStringLiteral("width")).toInt());
        QCOMPARE(queue->entries().first().height,
                 balanced.value(QStringLiteral("height")).toInt());
    }

    void animatedImagesHaveNoSizeVariantsAndTheUploadLimitIsRespected()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QString gif = writeFile(dir, QStringLiteral("loop.gif"),
            QByteArrayLiteral("GIF89a") + QByteArray(32, '\0'));
        composer.addAttachment(QUrl::fromLocalFile(gif));
        QVariantMap counts;
        QVERIFY(QMetaObject::invokeMethod(composer.attachments(), "sizeVariants",
                                          Q_RETURN_ARG(QVariantMap, counts),
                                          Q_ARG(int, 0)));
        QCOMPARE(counts.value(QStringLiteral("available")).toBool(), false);

        const QByteArray jpgBytes = gradientJpeg(640, 480, 95);
        const QString jpg = writeFile(dir, QStringLiteral("pic.jpg"), jpgBytes);
        composer.addAttachment(QUrl::fromLocalFile(jpg));
        client.serverLimit = 1;
        const QVariantMap applied = applySizeVariantForTest(
            composer.attachments(), 1, QStringLiteral("balanced"));
        const QString error = applied.value(QStringLiteral("error")).toString();
        QVERIFY2(error.contains(QStringLiteral("upload limit")),
                 qPrintable(error));
        QCOMPARE(composer.attachments()->entries().at(1).localPath, jpg);
        QCOMPARE(readAll(jpg), jpgBytes);
    }

    void anEditThatCannotBeSavedFailsHonestlyAndLeavesNothing()
    {
#ifndef Q_OS_UNIX
        QSKIP("needs RLIMIT_FSIZE");
#else
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("small.png"), decodablePng())));
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("camera.jpg"), largeJpegWithGps())));
        auto *queue = composer.attachments();
        const QVariantMap small = queue->renderImageEdit(0, 0, 0, 1, 1, 0, false, {});
        const QString smallPreview =
            small.value(QStringLiteral("url")).toUrl().toLocalFile();
        QVERIFY(QFileInfo::exists(smallPreview));
        const QDir converted = QFileInfo(smallPreview).dir().absolutePath()
            + QStringLiteral("/..");
        queue->cancelImageEdit(0);
        QCOMPARE(converted.entryList(QDir::AllEntries | QDir::NoDotAndDotDot),
                 QStringList());

        QSignalSpy rendered(queue, SIGNAL(imageEditRendered(int,QVariantMap)));
        {
            FileSizeLimit full(64 * 1024);
            QVERIFY(full.ok());
            QVERIFY(queue->renderImageEdit(1, 0, 0, 1, 1, 0, false, {})
                        .value(QStringLiteral("pending")).toBool());
            settlePool();
        }
        QCOMPARE(rendered.count(), 1);
        QCOMPARE(rendered.at(0).at(1).toMap().value(QStringLiteral("error")).toString(),
                 QStringLiteral("The image edit could not be saved."));
        QCOMPARE(converted.entryList(QDir::AllEntries | QDir::NoDotAndDotDot),
                 QStringList());
        QVERIFY(!queue->commitImageEdit(1));
        QCOMPARE(queue->entries().at(1).state, QStringLiteral("queued"));
#endif
    }
    void aRotatedPhotoIsSentWithItsDisplayedSize_data()
    {
        QTest::addColumn<int>("orientation");
        QTest::addColumn<QString>("mode");
        QTest::addColumn<QSize>("displayed");
        QTest::addColumn<QPoint>("redAt");
        for (const QString &mode : {QStringLiteral("location"),
                                    QStringLiteral("all"),
                                    QStringLiteral("keep")}) {
            QTest::addRow("180-%s", qPrintable(mode))
                << 3 << mode << QSize(64, 32) << QPoint(56, 24);
            QTest::addRow("90cw-%s", qPrintable(mode))
                << 6 << mode << QSize(32, 64) << QPoint(24, 8);
            QTest::addRow("90ccw-%s", qPrintable(mode))
                << 8 << mode << QSize(32, 64) << QPoint(8, 56);
        }
    }

    void aRotatedPhotoIsSentWithItsDisplayedSize()
    {
        QFETCH(int, orientation);
        QFETCH(QString, mode);
        QFETCH(QSize, displayed);
        QFETCH(QPoint, redAt);
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setImageMetadataMode(mode);
        QTemporaryDir dir;
        composer.addAttachment(QUrl::fromLocalFile(writeFile(
            dir, QStringLiteral("phone.jpg"), rotatedJpeg(orientation))));
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(QSize(client.lastFileWidth, client.lastFileHeight), displayed);
        const QImage shown = renderedUpright(readAll(client.lastFilePath));
        QCOMPARE(shown.size(), displayed);
        QVERIFY(isRed(shown.pixel(redAt)));
        QVERIFY(!isRed(shown.pixel(displayed.width() - 1 - redAt.x(),
                                   displayed.height() - 1 - redAt.y())));
    }

    void aRotatedClipboardJpegIsPastedUpright_data()
    {
        QTest::addColumn<int>("orientation");
        QTest::addColumn<QSize>("displayed");
        QTest::addColumn<QPoint>("redAt");
        QTest::newRow("180") << 3 << QSize(64, 32) << QPoint(56, 24);
        QTest::newRow("90cw") << 6 << QSize(32, 64) << QPoint(24, 8);
        QTest::newRow("90ccw") << 8 << QSize(32, 64) << QPoint(8, 56);
    }

    void aRotatedClipboardJpegIsPastedUpright()
    {
        QFETCH(int, orientation);
        QFETCH(QSize, displayed);
        QFETCH(QPoint, redAt);
        QMimeData mime;
        mime.setData(QStringLiteral("image/jpeg"), rotatedJpeg(orientation));
        const QImage pasted = AttachmentQueueModel::clipboardImage(&mime);
        QCOMPARE(pasted.size(), displayed);
        QVERIFY(isRed(pasted.pixel(redAt)));
        QVERIFY(!isRed(pasted.pixel(displayed.width() - 1 - redAt.x(),
                                    displayed.height() - 1 - redAt.y())));
    }

    void aDecodedClipboardImageIsPastedAsIs()
    {
        QImage image(5, 3, QImage::Format_RGB32);
        image.fill(Qt::green);
        QMimeData mime;
        mime.setImageData(image);
        QCOMPARE(AttachmentQueueModel::clipboardImage(&mime).size(), QSize(5, 3));
        const QMimeData empty;
        QVERIFY(AttachmentQueueModel::clipboardImage(&empty).isNull());
    }

    void pressingSendPromotesOnlyTheRequestedArtifact_data()
    {
        QTest::addColumn<bool>("clearPolicy");
        QTest::newRow("same-owner") << false;
        QTest::newRow("owner-detached") << true;
    }

    void pressingSendPromotesOnlyTheRequestedArtifact()
    {
        QFETCH(bool, clearPolicy);
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        client.capturePathBytes = true;
        auto permits = std::make_shared<lightning::WorkPermits>();
        permits->setOptionalLimit(0);
        composer.attachments()->setWorkPermits(permits);
        bool optionalRan = false;
        permits->request(false, [&](lightning::WorkPermits::Permit) {
            optionalRan = true;
        });

        QTemporaryDir dir;
        const QByteArray bytes(17 * 1024 * 1024, 'a');
        const QString path = writeFile(dir, QStringLiteral("held.bin"), bytes);
        QVERIFY(!path.isEmpty());
        composer.addAttachment(QUrl::fromLocalFile(path));
        QCOMPARE(permits->optionalQueued(), 2);
        QCOMPARE(client.fileSends, 0);

        if (clearPolicy)
            composer.attachments()->setWorkPermits(nullptr);
        composer.send();
        QTRY_COMPARE_WITH_TIMEOUT(client.fileSends, 1, 10000);
        QCOMPARE(client.payload(), bytes);
        QCOMPARE(permits->optionalQueued(), 1);
        QVERIFY(!optionalRan);
    }

    void schedulingWaitsForAPendingArtifact()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setText(QStringLiteral("draft stays"));
        QTemporaryDir dir;
        const QByteArray pendingBytes(17 * 1024 * 1024, 'a');
        const QString path =
            writeFile(dir, QStringLiteral("big.bin"), pendingBytes);
        auto *queue = composer.attachments();
        AttachmentArtifactStore *store = queue->artifactStoreForTest();
        QSemaphore entered;
        QSemaphore release;
        bool held = false;
        store->setChunkHookForTest([&](qint64) {
            if (held)
                return;
            held = true;
            entered.release();
            release.acquire();
        });
        const auto unblock = qScopeGuard([&] {
            release.release();
            store->setChunkHookForTest({});
        });

        composer.addAttachment(QUrl::fromLocalFile(path));
        QVERIFY(entered.tryAcquire(1, 10000));
        QCOMPARE(queue->rowCount(), 1);
        QVERIFY(queue->entries().at(0).artifactPending);
        QVERIFY(queue->entries().at(0).mime.isEmpty());
        QVERIFY(queue->data(queue->index(0, 0),
                            AttachmentQueueModel::PreviewSourceRole)
                    .toString().isEmpty());

        client.capturePathBytes = true;
        const QVariantMap blocked = composer.prepareAttachmentsForSchedule(
            QStringLiteral("!room:example.org"), QStringLiteral("draft stays"),
            {});
        QVERIFY(!blocked.value(QStringLiteral("ready")).toBool());
        QVERIFY(blocked.value(QStringLiteral("media")).toList().isEmpty());
        QCOMPARE(composer.text(), QStringLiteral("draft stays"));
        QCOMPARE(queue->rowCount(), 1);
        QVERIFY(client.lastScheduledName.isEmpty());

        release.release();
        QTRY_VERIFY_WITH_TIMEOUT(!queue->entries().at(0).artifactPending,
                                 20000);
        QVERIFY(!queue->entries().at(0).mime.isEmpty());
        const QVariantMap prepared = composer.prepareAttachmentsForSchedule(
            QStringLiteral("!room:example.org"), QStringLiteral("draft stays"),
            {});
        QVERIFY(prepared.value(QStringLiteral("ready")).toBool());
        QCOMPARE(prepared.value(QStringLiteral("media")).toList().size(), 1);
        QCOMPARE(client.lastScheduledName, QStringLiteral("big.bin"));
        QCOMPARE(client.payload(), pendingBytes);
        QCOMPARE(composer.text(), QStringLiteral("draft stays"));
    }

    void schedulingKeepsAFailedArtifactAndTheDraft()
    {
#ifndef Q_OS_UNIX
        QSKIP("needs RLIMIT_FSIZE");
#else
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setText(QStringLiteral("draft stays"));
        QTemporaryDir dir;
        const QString tooBig =
            writeFile(dir, QStringLiteral("a.bin"), QByteArray(4096, 'a'));
        const QString fine =
            writeFile(dir, QStringLiteral("b.bin"), QByteArray(16, 'b'));
        {
            FileSizeLimit limit(512);
            QVERIFY(limit.ok());
            composer.addAttachment(QUrl::fromLocalFile(tooBig));
        }
        composer.addAttachment(QUrl::fromLocalFile(fine));
        auto *queue = composer.attachments();
        QCOMPARE(queue->rowCount(), 2);
        QCOMPARE(queue->entries().at(0).state, QStringLiteral("failed"));

        client.capturePathBytes = true;
        const QVariantMap blocked = composer.prepareAttachmentsForSchedule(
            QStringLiteral("!room:example.org"), QStringLiteral("draft stays"),
            {});
        QVERIFY(!blocked.value(QStringLiteral("ready")).toBool());
        QVERIFY(blocked.value(QStringLiteral("media")).toList().isEmpty());
        QCOMPARE(composer.text(), QStringLiteral("draft stays"));
        QCOMPARE(queue->rowCount(), 2);
        QVERIFY(client.lastScheduledName.isEmpty());
        QCOMPARE(client.payload(), QByteArray());
#endif
    }

    void aPendingArtifactDecidesMetadataBeforeItIsPresented()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray original =
            rotatedJpeg(6) + QByteArray(17 * 1024 * 1024, 'p');
        const QString path =
            writeFile(dir, QStringLiteral("photo.jpg"), original);
        auto *queue = composer.attachments();
        AttachmentArtifactStore *store = queue->artifactStoreForTest();
        QSemaphore entered;
        QSemaphore release;
        bool held = false;
        store->setChunkHookForTest([&](qint64) {
            if (held)
                return;
            held = true;
            entered.release();
            release.acquire();
        });
        const auto unblock = qScopeGuard([&] {
            release.release();
            store->setChunkHookForTest({});
        });

        composer.addAttachment(QUrl::fromLocalFile(path));
        QVERIFY(entered.tryAcquire(1, 10000));
        QVERIFY(queue->entries().at(0).artifactPending);
        QVERIFY(queue->entries().at(0).mime.isEmpty());
        QVERIFY(!queue->entries().at(0).isImage);
        QCOMPARE(queue->entries().at(0).width, 0);
        QVERIFY(queue->data(queue->index(0, 0),
                            AttachmentQueueModel::PreviewSourceRole)
                    .toString().isEmpty());

        release.release();
        QTRY_VERIFY_WITH_TIMEOUT(!queue->entries().at(0).artifactPending,
                                 20000);
        QCOMPARE(queue->entries().at(0).mime, QStringLiteral("image/jpeg"));
        QVERIFY(queue->entries().at(0).isImage);
        const QSize captured(queue->entries().at(0).width,
                             queue->entries().at(0).height);
        QVERIFY(captured.isValid() && !captured.isEmpty());

        QImage replacement(19, 7, QImage::Format_ARGB32);
        replacement.fill(Qt::blue);
        QByteArray replacementBytes;
        QBuffer buffer(&replacementBytes);
        QVERIFY(buffer.open(QIODevice::WriteOnly));
        QVERIFY(replacement.save(&buffer, "PNG"));
        QVERIFY(writeFile(dir, QStringLiteral("photo.jpg"), replacementBytes)
                == path);
        QCOMPARE(queue->entries().at(0).mime, QStringLiteral("image/jpeg"));
        QCOMPARE(QSize(queue->entries().at(0).width,
                       queue->entries().at(0).height),
                 captured);

        client.capturePathBytes = true;
        composer.setImageMetadataMode(QStringLiteral("keep"));
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.lastMime, QStringLiteral("image/jpeg"));
        QCOMPARE(QSize(client.lastFileWidth, client.lastFileHeight), captured);
        QCOMPARE(client.payload(), original);
    }

    void changingStripModePreparesTheNewBytes()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        QTemporaryDir dir;
        const QByteArray reviewed = jpegWithGps();
        const QString path =
            writeFile(dir, QStringLiteral("holiday.jpg"), reviewed);
        composer.addAttachment(QUrl::fromLocalFile(path));
        QVERIFY(writeFile(dir, QStringLiteral("holiday.jpg"), rotatedJpeg(1))
                == path);
        auto *queue = composer.attachments();
        AttachmentQueueModel::Entry &entry = queue->entries()[0];
        ImageSendPrep prep;
        QString preparedPath;
        QByteArray preparedData;
        QString sub;
        QCOMPARE(queue->prepareImageForSend(entry, prep,
                                            QStringLiteral("location"), false,
                                            preparedPath, preparedData, sub),
                 AttachmentQueueModel::SendImage::Ready);
        const QByteArray locationBytes = preparedPath.isEmpty()
            ? preparedData : readAll(preparedPath);
        QCOMPARE(queue->prepareImageForSend(entry, prep,
                                            QStringLiteral("all"), false,
                                            preparedPath, preparedData, sub),
                 AttachmentQueueModel::SendImage::Ready);
        const QByteArray allBytes = preparedPath.isEmpty()
            ? preparedData : readAll(preparedPath);
        QVERIFY(allBytes != locationBytes);
        QCOMPARE(allBytes, imagemeta::strip(
                     reviewed, imagemeta::modeFromString(
                                   QStringLiteral("all"))).bytes);

        client.capturePathBytes = true;
        composer.setImageMetadataMode(QStringLiteral("all"));
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.payload(), allBytes);
    }

    void anEditResultArrivingAfterRemovalIsDropped()
    {
        QTemporaryDir root;
        QTemporaryDir dir;
        QVERIFY(root.isValid() && dir.isValid());
        lightning::portable::setMediaScratchRootOverrideForTest(root.path());
        const auto restore = qScopeGuard(
            [] { lightning::portable::setMediaScratchRootOverrideForTest({}); });
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.addAttachment(QUrl::fromLocalFile(
            writeFile(dir, QStringLiteral("camera.jpg"), largeJpegWithGps())));
        auto *queue = composer.attachments();
        QSignalSpy rendered(queue, SIGNAL(imageEditRendered(int,QVariantMap)));
        QVERIFY(rendered.isValid());
        const QVariantMap pending =
            queue->renderImageEdit(0, 0.0, 0.0, 1.0, 1.0, 0, false, {});
        QVERIFY(pending.value(QStringLiteral("pending")).toBool());

        queue->removeAt(0);
        QCOMPARE(queue->rowCount(), 0);
        settlePool();
        QCOMPARE(rendered.count(), 0);
        QCOMPARE(client.fileSends, 0);

        int editDirs = 0;
        QDirIterator it(root.path(), {QStringLiteral("edit-*")}, QDir::Dirs,
                        QDirIterator::Subdirectories);
        while (it.hasNext()) {
            it.next();
            ++editDirs;
        }
        QCOMPARE(editDirs, 0);
    }

    void aFailedArtifactKeepsComposerTextAndOtherAttachments()
    {
#ifndef Q_OS_UNIX
        QSKIP("needs RLIMIT_FSIZE");
#else
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));
        composer.setText(QStringLiteral("keep this text"));
        QTemporaryDir dir;
        const QString tooBig = writeFile(
            dir, QStringLiteral("a.bin"), QByteArray(4096, 'a'));
        const QByteArray small = QByteArray(16, 'b');
        const QString fine =
            writeFile(dir, QStringLiteral("b.bin"), small);
        {
            FileSizeLimit limit(512);
            QVERIFY(limit.ok());
            composer.addAttachment(QUrl::fromLocalFile(tooBig));
        }
        composer.addAttachment(QUrl::fromLocalFile(fine));

        auto *queue = composer.attachments();
        QCOMPARE(queue->rowCount(), 2);
        QCOMPARE(queue->entries().at(0).state, QStringLiteral("failed"));
        QVERIFY(!queue->entries().at(0).error.isEmpty());
        QVERIFY(queue->entries().at(0).retryable);
        QCOMPARE(queue->entries().at(1).state, QStringLiteral("queued"));
        QCOMPARE(composer.text(), QStringLiteral("keep this text"));

        client.capturePathBytes = true;
        composer.send();
        QCOMPARE(client.fileSends, 1);
        QCOMPARE(client.lastFilename, QStringLiteral("b.bin"));
        QCOMPARE(client.payload(), small);
        QCOMPARE(queue->rowCount(), 2);
#endif
    }

    void setTextEmitsCompletionSignalsOnlyOnChange()
    {
        MessageComposer composer;
        QSignalSpy completions(&composer,
                               &MessageComposer::commandCompletionsChanged);
        QSignalSpy ranges(&composer, &MessageComposer::mentionRangesChanged);
        QVERIFY(completions.isValid() && ranges.isValid());

        composer.setText(QStringLiteral("hello there"));
        QCOMPARE(completions.count(), 0);
        QCOMPARE(ranges.count(), 0);

        composer.setText(QStringLiteral("/ni"));
        QCOMPARE(completions.count(), 1);
        composer.setText(QStringLiteral("/nic"));
        QCOMPARE(completions.count(), 1);
        composer.setText(QStringLiteral("/nick"));
        QCOMPARE(completions.count(), 2);
        composer.setText(QStringLiteral("/nick Bob"));
        QCOMPARE(completions.count(), 3);

        composer.insertMention(QStringLiteral("@bob:example.org"),
                               QStringLiteral("Bob"), 0, 0);
        ranges.clear();
        composer.setText(composer.text() + QStringLiteral("!"));
        QCOMPARE(ranges.count(), 0);
        composer.setText(QStringLiteral("x") + composer.text());
        QCOMPARE(ranges.count(), 1);
    }

    void batchStagingDefersCapture()
    {
        FakeClient client;
        MessageComposer composer;
        composer.setClient(&client);
        composer.setRoomId(QStringLiteral("!room:example.org"));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QVariantList urls;
        for (int i = 0; i < 3; ++i) {
            const QString path = writeFile(
                dir, QStringLiteral("b%1.bin").arg(i),
                QByteArray(4096, char('a' + i)));
            urls.append(QUrl::fromLocalFile(path));
        }
        composer.addAttachments(urls);

        auto *queue = composer.attachments();
        QCOMPARE(queue->rowCount(), 3);
        // Capture is deferred to the artifact worker: staging returns with
        // the rows present but no file copied on this thread yet.
        for (const auto &entry : queue->entries())
            QVERIFY(entry.artifactPending);
        QTRY_VERIFY_WITH_TIMEOUT(
            [&] {
                for (const auto &entry : queue->entries()) {
                    if (entry.artifactPending || entry.artifactPath.isEmpty())
                        return false;
                }
                return true;
            }(),
            10000);
    }
};

QTEST_GUILESS_MAIN(AttachmentQueueTest)
#include "AttachmentQueueTest.moc"
