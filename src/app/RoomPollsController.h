#pragma once

#include <QObject>
#include <QString>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

class MatrixClient;

class RoomPollsController : public QObject
{
    Q_OBJECT

    Q_PROPERTY(QString roomId READ roomId NOTIFY roomIdChanged)
    Q_PROPERTY(bool supported READ supported NOTIFY supportedChanged)
    Q_PROPERTY(bool loading READ loading NOTIFY stateChanged)
    Q_PROPERTY(bool pending READ pending NOTIFY stateChanged)
    Q_PROPERTY(QVariantList activePolls READ activePolls NOTIFY stateChanged)
    Q_PROPERTY(QVariantList pastPolls READ pastPolls NOTIFY stateChanged)
    Q_PROPERTY(int windowDays READ windowDays NOTIFY stateChanged)
    Q_PROPERTY(bool hasMore READ hasMore NOTIFY stateChanged)
    Q_PROPERTY(QString error READ error NOTIFY stateChanged)
    Q_PROPERTY(int revision READ revision NOTIFY stateChanged)

public:
    explicit RoomPollsController(QObject *parent = nullptr);

    void setClient(MatrixClient *client);
    void setRoomId(const QString &roomId);

    QString roomId() const { return m_roomId; }
    bool supported() const;
    bool loading() const { return m_fetchOp != 0; }
    bool pending() const { return m_pending; }
    QVariantList activePolls() const { return m_active; }
    QVariantList pastPolls() const { return m_past; }
    int windowDays() const { return m_windowDays; }
    bool hasMore() const { return m_hasMore; }
    QString error() const { return m_error; }
    int revision() const { return m_revision; }

    Q_INVOKABLE bool canEndPoll(const QString &eventId) const;
    Q_INVOKABLE void endPoll(const QString &eventId);
    Q_INVOKABLE void ensureLoaded();
    Q_INVOKABLE void refresh();
    Q_INVOKABLE void loadFurtherBack();

Q_SIGNALS:
    void roomIdChanged();
    void supportedChanged();
    void stateChanged();

private:
    void emitStateChanged();
    void fetch();
    void settleOwedRefresh();
    void clearSnapshot();

    MatrixClient *m_client = nullptr;
    QString m_roomId;
    quint64 m_fetchOp = 0;
    bool m_refreshOwed = false;
    bool m_loaded = false;
    bool m_pending = false;
    QVariantList m_active;
    QVariantList m_past;
    int m_windowDays = 30;
    bool m_hasMore = false;
    int m_revision = 0;
    QString m_error;
    QTimer m_liveRefetch;
    QTimer m_endRefetch;
};
