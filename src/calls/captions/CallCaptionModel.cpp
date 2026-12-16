#include "calls/captions/CallCaptionModel.h"

#include <algorithm>
#include <utility>

CallCaptionModel::CallCaptionModel(QObject *parent)
    : QAbstractListModel(parent)
{
    m_elapsed.start();
}

void CallCaptionModel::setRetentionClock(RetentionClock clock)
{
    m_clock = std::move(clock);
}

qint64 CallCaptionModel::nowMs() const
{
    return m_clock ? m_clock() : m_elapsed.elapsed();
}

int CallCaptionModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : m_segments.size();
}

QVariant CallCaptionModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= m_segments.size())
        return {};
    const CaptionSegment &segment = m_segments.at(index.row());
    switch (role) {
    case Qt::DisplayRole:
    case TextRole:
        return segment.text;
    case FinalRole:
        return segment.final;
    case StartMsRole:
        return QVariant::fromValue<qlonglong>(segment.startMs);
    case SequenceRole:
        return QVariant::fromValue<qulonglong>(segment.sequence);
    default:
        return {};
    }
}

QHash<int, QByteArray> CallCaptionModel::roleNames() const
{
    return {
        { TextRole, QByteArrayLiteral("text") },
        { FinalRole, QByteArrayLiteral("segmentFinal") },
        { StartMsRole, QByteArrayLiteral("startMs") },
        { SequenceRole, QByteArrayLiteral("sequence") },
    };
}

int CallCaptionModel::provisionalRow(const CaptionSegment &segment) const
{
    for (int row = m_segments.size() - 1; row >= 0; --row) {
        const CaptionSegment &existing = m_segments.at(row);
        if (!existing.final && existing.id == segment.id
            && existing.sequence == segment.sequence) {
            return row;
        }
    }
    return -1;
}

void CallCaptionModel::append(const CaptionSegment &segment)
{
    const int row = provisionalRow(segment);
    if (row >= 0) {
        m_segments[row] = segment;
        const qint64 recognizedMs =
            segment.endMs >= 0 ? segment.endMs : segment.startMs;
        qint64 spanMs = std::max(recognizedMs, m_insertedMs.at(row));
        if (row > 0)
            spanMs = std::max(spanMs, m_spanMs.at(row - 1));
        m_spanMs[row] = spanMs;
        for (int later = row + 1; later < m_spanMs.size(); ++later) {
            m_spanMs[later] =
                std::max(m_spanMs.at(later), m_spanMs.at(later - 1));
        }
        m_lastSpanMs = std::max(m_lastSpanMs, m_spanMs.last());
        const QModelIndex changed = index(row);
        Q_EMIT dataChanged(changed, changed,
                           { TextRole, FinalRole, StartMsRole, SequenceRole });
    } else {
        const qint64 localMs = std::max(nowMs(), m_lastLocalMs);
        m_lastLocalMs = localMs;
        const qint64 recognizedMs =
            segment.endMs >= 0 ? segment.endMs : segment.startMs;
        const qint64 spanMs =
            std::max({ recognizedMs, localMs, m_lastSpanMs });
        m_lastSpanMs = spanMs;
        const int insertAt = m_segments.size();
        beginInsertRows(QModelIndex(), insertAt, insertAt);
        m_segments.append(segment);
        m_spanMs.append(spanMs);
        m_insertedMs.append(localMs);
        endInsertRows();
    }
    expire();
}

void CallCaptionModel::dropProvisional()
{
    for (int row = m_segments.size() - 1; row >= 0; --row) {
        if (m_segments.at(row).final)
            continue;
        beginRemoveRows(QModelIndex(), row, row);
        m_segments.remove(row);
        m_spanMs.remove(row);
        m_insertedMs.remove(row);
        endRemoveRows();
    }
}

void CallCaptionModel::removeProvisional(const CaptionStreamId &id,
                                         quint64 sequence)
{
    for (int row = m_segments.size() - 1; row >= 0; --row) {
        const CaptionSegment &segment = m_segments.at(row);
        if (segment.final || segment.id != id || segment.sequence != sequence)
            continue;
        beginRemoveRows(QModelIndex(), row, row);
        m_segments.remove(row);
        m_spanMs.remove(row);
        m_insertedMs.remove(row);
        endRemoveRows();
        return;
    }
}

void CallCaptionModel::clear()
{
    m_lastSpanMs = 0;
    m_lastLocalMs = 0;
    if (m_segments.isEmpty())
        return;
    beginResetModel();
    m_segments.clear();
    m_spanMs.clear();
    m_insertedMs.clear();
    endResetModel();
}

void CallCaptionModel::expire()
{
    while (m_segments.size() > kMaxSegments)
        removeFirst();
    if (m_segments.isEmpty())
        return;

    const qint64 localNow = std::max(nowMs(), m_lastLocalMs);
    while (!m_segments.isEmpty()
           && localNow - m_insertedMs.first() > kMaxHistoryMs) {
        removeFirst();
    }
    if (m_segments.isEmpty())
        return;

    const qint64 newestSpan = m_spanMs.last();
    while (!m_segments.isEmpty()
           && newestSpan - m_spanMs.first() > kMaxHistoryMs) {
        removeFirst();
    }
}

void CallCaptionModel::removeFirst()
{
    if (m_segments.isEmpty())
        return;
    beginRemoveRows(QModelIndex(), 0, 0);
    m_segments.removeFirst();
    m_spanMs.removeFirst();
    m_insertedMs.removeFirst();
    endRemoveRows();
}
