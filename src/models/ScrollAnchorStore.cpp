#include "models/ScrollAnchorStore.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

#include <utility>

namespace {
const QChar kSeparator(0x1f);
}

ScrollAnchorStore::ScrollAnchorStore(QObject *parent)
    : QObject(parent)
{
    m_anchorSaveTimer.setSingleShot(true);
    m_anchorSaveTimer.setInterval(2000);
    connect(&m_anchorSaveTimer, &QTimer::timeout, this,
            &ScrollAnchorStore::flush);
}

ScrollAnchorStore::~ScrollAnchorStore()
{
    flush();
}

void ScrollAnchorStore::load(const QString &userId)
{
    if (!m_anchorFile || !m_anchorsPersist || userId.isEmpty()
        || m_anchorsLoaded.contains(userId))
        return;
    m_anchorsLoaded.insert(userId);
    m_anchorsForgotten.remove(userId);
    QFile file(m_anchorFile(userId));
    if (file.fileName().isEmpty() || !file.open(QIODevice::ReadOnly))
        return;
    const QJsonObject rooms = QJsonDocument::fromJson(file.read(1 << 20))
                                  .object().value(QLatin1String("rooms")).toObject();
    for (auto it = rooms.constBegin(); it != rooms.constEnd(); ++it) {
        if (m_anchors.size() >= kMaxAnchors)
            break;
        const QJsonObject entry = it.value().toObject();
        const QString eventId = entry.value(QLatin1String("e")).toString();
        const QString key = userId + kSeparator + it.key();
        if (eventId.isEmpty() || m_anchors.contains(key))
            continue;
        m_anchors.insert(key, { eventId,
                                entry.value(QLatin1String("o")).toDouble(),
                                false,
                                entry.value(QLatin1String("r")).toInt(-1) });
    }
}

void ScrollAnchorStore::flush()
{
    m_anchorSaveTimer.stop();
    const QSet<QString> dirty = std::exchange(m_anchorsDirty, {});
    if (!m_anchorFile)
        return;
    for (const QString &userId : dirty) {
        const QString path = m_anchorFile(userId);
        if (path.isEmpty() || m_anchorsForgotten.contains(userId))
            continue;
        const QString prefix = userId + kSeparator;
        QJsonObject rooms;
        for (auto it = m_anchors.constBegin(); it != m_anchors.constEnd(); ++it) {
            if (!it.key().startsWith(prefix) || it->followingLatest
                || it->eventId.isEmpty())
                continue;
            rooms.insert(it.key().mid(prefix.size()),
                         QJsonObject{ { QLatin1String("e"), it->eventId },
                                      { QLatin1String("o"), it->pixelOffset },
                                      { QLatin1String("r"), it->rowsFromNewest } });
        }
        if (rooms.isEmpty()) {
            QFile::remove(path);
            continue;
        }
        const QByteArray bytes =
            QJsonDocument(QJsonObject{ { QLatin1String("rooms"), rooms } })
                .toJson(QJsonDocument::Compact);
        QFile existing(path);
        if (existing.open(QIODevice::ReadOnly)
            && existing.readAll() == bytes)
            continue;
        QDir().mkpath(QFileInfo(path).absolutePath());
        QSaveFile out(path);
        if (!out.open(QIODevice::WriteOnly))
            continue;
        out.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        out.write(bytes);
        out.commit();
    }
}

void ScrollAnchorStore::save(const QString &key, const Anchor &anchor)
{
    const auto known = m_anchors.constFind(key);
    if (known != m_anchors.cend() && known->eventId == anchor.eventId
        && known->pixelOffset == anchor.pixelOffset
        && known->followingLatest == anchor.followingLatest
        && known->rowsFromNewest == anchor.rowsFromNewest)
        return;
    if (m_anchors.size() >= kMaxAnchors && known == m_anchors.cend())
        m_anchors.erase(m_anchors.begin());
    m_anchors.insert(key, anchor);
    const QString account = key.section(kSeparator, 0, 0);
    if (m_anchorFile && m_anchorsPersist && !account.isEmpty()) {
        m_anchorsDirty.insert(account);
        m_anchorSaveTimer.start();
    }
}

void ScrollAnchorStore::forgetAccount(const QString &userId)
{
    const QString prefix = userId + kSeparator;
    for (auto it = m_anchors.begin(); it != m_anchors.end();) {
        if (it.key().startsWith(prefix))
            it = m_anchors.erase(it);
        else
            ++it;
    }
    m_anchorsDirty.remove(userId);
    m_anchorsLoaded.remove(userId);
    if (m_anchorFile && !userId.isEmpty()) {
        m_anchorsForgotten.insert(userId);
        const QString path = m_anchorFile(userId);
        if (!path.isEmpty())
            QFile::remove(path);
    }
}
