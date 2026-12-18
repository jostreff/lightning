#include "calls/SoundRegistry.h"

#include "app/SettingsManager.h"
#include "calls/CallSoundPcm.h"
#include "calls/CallSoundWav.h"
#include "calls/SoundEvents.h"
#include "calls/SoundSourceSnapshot.h"
#include "storage/AppDataPaths.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QMutexLocker>
#include <QPointer>
#include <QRunnable>
#include <QSaveFile>
#include <QStandardPaths>
#include <QThread>
#include <QThreadPool>
#include <QtEndian>

#include <algorithm>
#include <atomic>
#include <functional>

#ifdef HAVE_LIGHTNING_WEBRTC
#include "calls/GstBootstrap.h"

#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#endif

namespace {

constexpr qint64 kMaxSourceBytes = 2 * 1024 * 1024;
constexpr int kMaxOneShotMs = 10000;
constexpr int kMaxLoopMs = 30000;
constexpr int kSampleRate = 48000;
constexpr int kChannels = 2;
constexpr int kBytesPerFrame = kChannels * 2;
constexpr int kTranscodeTimeoutMs = 30000;
constexpr int kSinkMaxBuffers = 16;

std::atomic<bool> g_forceFallback{false};
std::atomic<int> g_importDelayMs{0};

int maxDurationMs(const QString &event)
{
    return callsound::isLoopingEvent(event) ? kMaxLoopMs : kMaxOneShotMs;
}

bool safeFileName(const QString &name)
{
    return !name.isEmpty() && name != QLatin1String(".")
        && name != QLatin1String("..")
        && QFileInfo(name).fileName() == name
        && !name.contains(QLatin1Char('\\'));
}

QByteArray wavBytes(const QByteArray &pcm)
{
    QByteArray out;
    out.reserve(44 + pcm.size());
    auto u16 = [&out](quint16 v) {
        const quint16 le = qToLittleEndian(v);
        out.append(reinterpret_cast<const char *>(&le), 2);
    };
    auto u32 = [&out](quint32 v) {
        const quint32 le = qToLittleEndian(v);
        out.append(reinterpret_cast<const char *>(&le), 4);
    };
    out.append("RIFF", 4);
    u32(quint32(36 + pcm.size()));
    out.append("WAVEfmt ", 8);
    u32(16);
    u16(1);
    u16(kChannels);
    u32(kSampleRate);
    u32(kSampleRate * kBytesPerFrame);
    u16(kBytesPerFrame);
    u16(16);
    out.append("data", 4);
    u32(quint32(pcm.size()));
    out.append(pcm);
    return out;
}

struct Decoded {
    SoundRegistry::ImportError error = SoundRegistry::ImportError::Undecodable;
    QByteArray bytes;
};

struct AcquiredInput {
    SoundRegistry::ImportError error = SoundRegistry::ImportError::Unreadable;
    QByteArray bytes;
};

AcquiredInput acquireInput(const QString &path)
{
    if (!QFileInfo(path).isFile())
        return {};
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const qint64 size = file.size();
    if (size <= 0)
        return {};
    if (size > kMaxSourceBytes)
        return { SoundRegistry::ImportError::TooLarge, {} };
    const QByteArray bytes = file.read(kMaxSourceBytes + 1);
    if (bytes.size() > kMaxSourceBytes)
        return { SoundRegistry::ImportError::TooLarge, {} };
    if (bytes.isEmpty())
        return {};
    return { SoundRegistry::ImportError::None, bytes };
}

Decoded decodeWavBytes(const QByteArray &raw, int maxMs)
{
    if (!callsound::wavIsPlayable(raw, raw.size()))
        return {};
    const auto pcm = callsound::decodeWav(raw);
    if (!pcm)
        return {};
    if (pcm->durationMs() > maxMs)
        return { SoundRegistry::ImportError::TooLong, {} };
    return { SoundRegistry::ImportError::None, raw };
}

#ifdef HAVE_LIGHTNING_WEBRTC
// Feeds the bytes from memory: filesrc passes a GLib (msvcrt) fd to the UCRT
// GStreamer SDK on Windows, and the CRT aborts the process on the first read.
struct MemorySource {
    const QByteArray *bytes = nullptr;
    std::atomic<qint64> offset{0};
};

void memorySourceNeedData(GstAppSrc *appsrc, guint length, gpointer user)
{
    auto *source = static_cast<MemorySource *>(user);
    const qint64 size = source->bytes->size();
    const qint64 offset = source->offset.load();
    if (offset >= size) {
        gst_app_src_end_of_stream(appsrc);
        return;
    }
    constexpr qint64 kChunk = 64 * 1024;
    const qint64 want = length > 0 && length != guint(-1) ? qint64(length) : kChunk;
    const qint64 n = std::min({ want, kChunk, size - offset });
    GstBuffer *buffer =
        gst_buffer_new_memdup(source->bytes->constData() + offset, gsize(n));
    GST_BUFFER_OFFSET(buffer) = guint64(offset);
    source->offset.store(offset + n);
    gst_app_src_push_buffer(appsrc, buffer);
}

gboolean memorySourceSeekData(GstAppSrc *, guint64 offset, gpointer user)
{
    auto *source = static_cast<MemorySource *>(user);
    if (offset > guint64(source->bytes->size()))
        return FALSE;
    source->offset.store(qint64(offset));
    return TRUE;
}

Decoded transcodeWithGStreamer(const QByteArray &bytes, int maxMs)
{
    if (!lightning::gst::ensureInitialised())
        return {};

    GError *error = nullptr;
    GstElement *pipeline = gst_parse_launch(
        "appsrc name=src ! decodebin ! audioconvert ! audioresample ! "
        "audio/x-raw,format=S16LE,channels=2,rate=48000 ! "
        "appsink name=sink sync=false emit-signals=false",
        &error);
    if (!pipeline) {
        if (error)
            g_error_free(error);
        return {};
    }
    if (error)
        g_error_free(error);
    auto *src = gst_bin_get_by_name(GST_BIN(pipeline), "src");
    auto *sinkElement = gst_bin_get_by_name(GST_BIN(pipeline), "sink");
    if (!src || !sinkElement) {
        if (src)
            gst_object_unref(src);
        if (sinkElement)
            gst_object_unref(sinkElement);
        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(pipeline);
        return {};
    }
    MemorySource memory;
    memory.bytes = &bytes;
    GstAppSrc *appsrc = GST_APP_SRC(src);
    gst_app_src_set_stream_type(appsrc, GST_APP_STREAM_TYPE_RANDOM_ACCESS);
    gst_app_src_set_size(appsrc, gint64(bytes.size()));
    GstAppSrcCallbacks callbacks = {};
    callbacks.need_data = memorySourceNeedData;
    callbacks.seek_data = memorySourceSeekData;
    gst_app_src_set_callbacks(appsrc, &callbacks, &memory, nullptr);
    GstAppSink *sink = GST_APP_SINK(sinkElement);
    gst_app_sink_set_drop(sink, FALSE);
    gst_app_sink_set_max_buffers(sink, kSinkMaxBuffers);
    GstBus *bus = gst_element_get_bus(pipeline);

    QByteArray pcm;
    const qint64 maxBytes = qint64(maxMs) * kSampleRate * kBytesPerFrame / 1000;
    const qint64 deadline =
        g_get_monotonic_time() + qint64(kTranscodeTimeoutMs) * 1000;
    bool tooLong = false;
    bool failed = false;
    bool cleanEnd = false;
    gst_element_set_state(pipeline, GST_STATE_PLAYING);
    for (;;) {
        if (g_get_monotonic_time() > deadline) {
            failed = true;
            break;
        }
        GstSample *sample = gst_app_sink_try_pull_sample(sink, 100 * GST_MSECOND);
        if (sample) {
            GstBuffer *buffer = gst_sample_get_buffer(sample);
            GstMapInfo map;
            bool appended = false;
            if (buffer && gst_buffer_map(buffer, &map, GST_MAP_READ)) {
                if (pcm.size() + qsizetype(map.size) > maxBytes) {
                    tooLong = true;
                } else {
                    pcm.append(reinterpret_cast<const char *>(map.data),
                               qsizetype(map.size));
                    appended = true;
                }
                gst_buffer_unmap(buffer, &map);
            }
            gst_sample_unref(sample);
            if (tooLong)
                break;
            if (!appended) {
                failed = true;
                break;
            }
            continue;
        }
        GstMessage *message = bus
            ? gst_bus_timed_pop_filtered(bus, 0, GST_MESSAGE_ERROR)
            : nullptr;
        if (message) {
            gst_message_unref(message);
            failed = true;
            break;
        }
        if (gst_app_sink_is_eos(sink)) {
            cleanEnd = true;
            break;
        }
    }
    gst_element_set_state(pipeline, GST_STATE_NULL);
    if (bus)
        gst_object_unref(bus);
    gst_object_unref(sinkElement);
    gst_object_unref(src);
    gst_object_unref(pipeline);

    if (tooLong)
        return { SoundRegistry::ImportError::TooLong, {} };
    if (failed || !cleanEnd || pcm.isEmpty()
        || pcm.size() % kBytesPerFrame != 0) {
        return {};
    }
    return { SoundRegistry::ImportError::None, wavBytes(pcm) };
}
#endif

Decoded decodeBytes(const QByteArray &bytes, int maxMs)
{
    if (bytes.isEmpty())
        return {};
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!g_forceFallback.load()) {
        const Decoded gst = transcodeWithGStreamer(bytes, maxMs);
        if (gst.error != SoundRegistry::ImportError::Undecodable)
            return gst;
    }
#endif
    return decodeWavBytes(bytes, maxMs);
}

QString defaultDataDir()
{
    QString root = matrix::app_data::primaryRoot();
    if (root.isEmpty())
        root = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    return root.isEmpty() ? QString() : root + QStringLiteral("/sounds");
}

class ImportJob : public QRunnable
{
public:
    explicit ImportJob(std::function<void()> job) : m_job(std::move(job)) {}
    void run() override { m_job(); }

private:
    std::function<void()> m_job;
};

}

SoundRegistry::SoundRegistry(SettingsManager *settings, QObject *parent)
    : SoundRegistry(settings, QString(), parent)
{
}

SoundRegistry::SoundRegistry(SettingsManager *settings, const QString &dataDir,
                             QObject *parent)
    : QObject(parent)
    , m_settings(settings)
    , m_dataDir(dataDir.isEmpty() ? defaultDataDir() : dataDir)
    , m_sources(std::make_shared<SoundSourceSnapshot>())
    , m_importGate(std::make_shared<ImportGate>())
{
    m_importGate->target = this;
    reload();
    if (m_settings) {
        connect(m_settings, &SettingsManager::customSoundsChanged, this,
                &SoundRegistry::reload);
    }
}

SoundRegistry::~SoundRegistry()
{
    if (m_importGate) {
        QMutexLocker lock(&m_importGate->mutex);
        m_importGate->target = nullptr;
    }
}

const QStringList &SoundRegistry::events()
{
    return callsound::eventNames();
}

QString SoundRegistry::builtinPath(const QString &event)
{
    if (!events().contains(event))
        return {};
    return QStringLiteral(":/sounds/%1.wav").arg(event);
}

QStringList SoundRegistry::decoderElements()
{
    return {
        QStringLiteral("appsrc"),         QStringLiteral("decodebin"),
        QStringLiteral("audioconvert"),   QStringLiteral("audioresample"),
        QStringLiteral("capsfilter"),     QStringLiteral("appsink"),
        QStringLiteral("wavparse"),       QStringLiteral("wavenc"),
        QStringLiteral("aacparse"),       QStringLiteral("mpg123audiodec"),
        QStringLiteral("flacdec"),
        QStringLiteral("oggdemux"),       QStringLiteral("vorbisdec"),
        QStringLiteral("opusdec"),        QStringLiteral("qtdemux"),
#ifdef Q_OS_WIN
        QStringLiteral("avdec_aac"),      QStringLiteral("aiffparse"),
#else
        QStringLiteral("faad"),           QStringLiteral("aiffparse"),
#endif
    };
}

QStringList SoundRegistry::missingDecoderElements()
{
#ifdef HAVE_LIGHTNING_WEBRTC
    if (!lightning::gst::ensureInitialised())
        return decoderElements();
    const auto present = [](const QString &name) {
        GstElementFactory *factory =
            gst_element_factory_find(name.toUtf8().constData());
        if (factory)
            gst_object_unref(factory);
        return factory != nullptr;
    };
    QStringList missing;
    for (const QString &name : decoderElements()) {
        if (present(name))
            continue;
        // decodebin plugs whichever AAC decoder is registered (the KDE Flatpak runtime has only libav's).
        if (name == QLatin1String("faad") && present(QStringLiteral("avdec_aac")))
            continue;
        missing << name;
    }
    return missing;
#else
    return decoderElements();
#endif
}

void SoundRegistry::setFallbackDecodeForTest(bool on)
{
    g_forceFallback.store(on);
}

void SoundRegistry::setImportDelayForTest(int ms)
{
    g_importDelayMs.store(qMax(0, ms));
}

QString SoundRegistry::customFileName(const QString &event) const
{
    QMutexLocker lock(&m_mutex);
    const QString name = m_custom.value(event);
    return safeFileName(name) ? name : QString();
}

bool SoundRegistry::hasCustom(const QString &event) const
{
    QMutexLocker lock(&m_mutex);
    return safeFileName(m_custom.value(event));
}

QString SoundRegistry::sourcePath(const QString &event) const
{
    return events().contains(event) ? m_sources->sourcePath(event) : QString();
}

QUrl SoundRegistry::sourceUrl(const QString &event) const
{
    return events().contains(event) ? m_sources->sourceUrl(event) : QUrl();
}

QString SoundRegistry::errorText(ImportError error)
{
    switch (error) {
    case ImportError::None:
        return {};
    case ImportError::UnknownEvent:
        return tr("That sound cannot be changed.");
    case ImportError::Unreadable:
        return tr("This file could not be read.");
    case ImportError::TooLarge:
        return tr("This file is larger than 2 MB.");
    case ImportError::TooLong:
        return tr("This sound is too long. Choose one of 10 seconds or less, "
                  "or 30 seconds or less for a ringtone.");
    case ImportError::Undecodable:
        return tr("This file's audio could not be decoded. Try WAV, MP3, "
                  "FLAC, OGG, Opus, M4A or AIFF.");
    case ImportError::StoreFailed:
        return tr("The sound could not be saved on this computer.");
    }
    return {};
}

SoundRegistry::ImportError SoundRegistry::decodeProbe(const QByteArray &bytes,
                                                      int maxMs,
                                                      qint64 *pcmBytes)
{
    const Decoded decoded = decodeBytes(bytes, maxMs);
    if (pcmBytes) {
        *pcmBytes = decoded.error == ImportError::None
                && decoded.bytes.size() > 44
            ? decoded.bytes.size() - 44
            : 0;
    }
    return decoded.error;
}

SoundRegistry::ImportError SoundRegistry::store(const QString &event,
                                                const QByteArray &wav)
{
    if (wav.isEmpty())
        return ImportError::Undecodable;
    if (m_dataDir.isEmpty())
        return ImportError::StoreFailed;
    if (!QDir().mkpath(m_dataDir))
        return ImportError::StoreFailed;

    const QString fileName = event + QStringLiteral(".wav");
    const QString target = m_dataDir + QLatin1Char('/') + fileName;
    QSaveFile out(target);
    if (!out.open(QIODevice::WriteOnly)
        || out.write(wav) != qint64(wav.size()) || !out.commit()) {
        return ImportError::StoreFailed;
    }
    if (m_settings)
        m_settings->setCustomSoundFile(event, fileName);
    publish();
    return ImportError::None;
}

SoundRegistry::ImportError SoundRegistry::importFile(const QString &event,
                                                     const QUrl &source)
{
    if (!events().contains(event))
        return ImportError::UnknownEvent;
    if (!source.isLocalFile())
        return ImportError::Unreadable;
    const AcquiredInput input = acquireInput(source.toLocalFile());
    if (input.error != ImportError::None)
        return input.error;
    const Decoded decoded = decodeBytes(input.bytes, maxDurationMs(event));
    if (decoded.error != ImportError::None)
        return decoded.error;
    return store(event, decoded.bytes);
}

int SoundRegistry::importSound(const QString &event, const QUrl &source)
{
    quint64 id = 0;
    {
        QMutexLocker lock(&m_mutex);
        id = ++m_nextImport;
        m_latestImport.insert(event, id);
    }
    const int requestId = int(id);
    if (!events().contains(event)) {
        reportImport(requestId, event, ImportError::UnknownEvent);
        return requestId;
    }
    if (!source.isLocalFile()) {
        reportImport(requestId, event, ImportError::Unreadable);
        return requestId;
    }
    const QString path = source.toLocalFile();
    const int maxMs = maxDurationMs(event);
    QPointer<SoundRegistry> self(this);
    std::shared_ptr<ImportGate> gate = m_importGate;
    QThreadPool::globalInstance()->start(new ImportJob(
        [self, gate, event, path, requestId, maxMs] {
            const int delay = g_importDelayMs.load();
            if (delay > 0)
                QThread::msleep(static_cast<unsigned long>(delay));
            const AcquiredInput input = acquireInput(path);
            const Decoded decoded = input.error == SoundRegistry::ImportError::None
                ? decodeBytes(input.bytes, maxMs)
                : Decoded{ input.error, {} };
            QMutexLocker lock(&gate->mutex);
            if (!gate->target)
                return;
            QMetaObject::invokeMethod(
                gate->target,
                [self, event, requestId, decoded] {
                    if (self)
                        self->finishImport(requestId, event, decoded.error,
                                           decoded.bytes);
                },
                Qt::QueuedConnection);
        }));
    return requestId;
}

void SoundRegistry::finishImport(int requestId, const QString &event,
                                 ImportError error, const QByteArray &wav)
{
    {
        QMutexLocker lock(&m_mutex);
        if (m_latestImport.value(event) != quint64(requestId))
            return;
        m_latestImport.remove(event);
    }
    if (error == ImportError::None)
        error = store(event, wav);
    Q_EMIT importFinished(requestId, event, errorText(error));
}

void SoundRegistry::reportImport(int requestId, const QString &event,
                                 ImportError error)
{
    QMetaObject::invokeMethod(
        this,
        [this, requestId, event, error] {
            {
                QMutexLocker lock(&m_mutex);
                if (m_latestImport.value(event) != quint64(requestId))
                    return;
                m_latestImport.remove(event);
            }
            Q_EMIT importFinished(requestId, event, errorText(error));
        },
        Qt::QueuedConnection);
}

void SoundRegistry::resetSound(const QString &event)
{
    if (!events().contains(event))
        return;
    quint64 cancelled = 0;
    {
        QMutexLocker lock(&m_mutex);
        cancelled = m_latestImport.take(event);
    }
    const QString path = m_dataDir.isEmpty()
        ? QString()
        : m_dataDir + QLatin1Char('/') + event + QStringLiteral(".wav");
    if (!path.isEmpty())
        QFile::remove(path);
    if (m_settings)
        m_settings->clearCustomSoundFile(event);
    {
        QMutexLocker lock(&m_mutex);
        m_custom.remove(event);
    }
    publish();
    if (cancelled)
        Q_EMIT importFinished(int(cancelled), event, QString());
}

bool SoundRegistry::hasCustomSound(const QString &event) const
{
    return hasCustom(event);
}

QUrl SoundRegistry::soundUrl(const QString &event) const
{
    return sourceUrl(event);
}

void SoundRegistry::reload()
{
    QHash<QString, QString> custom;
    if (m_settings) {
        for (const QString &event : events()) {
            const QString name = m_settings->customSoundFile(event);
            if (safeFileName(name))
                custom.insert(event, name);
        }
    }
    {
        QMutexLocker lock(&m_mutex);
        m_custom = custom;
    }
    publish();
}

void SoundRegistry::updateSources()
{
    QHash<QString, QString> paths;
    {
        QMutexLocker lock(&m_mutex);
        if (!m_dataDir.isEmpty()) {
            for (const QString &event : events()) {
                const QString name = m_custom.value(event);
                if (safeFileName(name)) {
                    paths.insert(event,
                                 m_dataDir + QLatin1Char('/') + name);
                }
            }
        }
    }
    m_sources->replace(paths);
}

void SoundRegistry::publish()
{
    updateSources();
    ++m_revision;
    Q_EMIT changed();
}
