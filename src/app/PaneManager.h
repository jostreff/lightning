#pragma once

#include "app/WorkspaceSet.h"

#include <QAbstractListModel>
#include <QHash>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <QtQmlIntegration/qqmlintegration.h>

#include <functional>

using lightning::WorkspaceSet;

class ConversationPane;
class MatrixClient;
class QQuickWindow;
class SettingsManager;

// The pane a delayed action (dialog, summary, local AI request) was started
// from. isCurrent() refuses it once any field no longer matches.
struct PaneSourceRef {
    QString accountUserId;
    quint64 generation = 0;
    QString paneId;
    QString roomId;
    QString threadRootId;
    quint64 composerGeneration = 0;
    bool threadSource = false; // composerGeneration belongs to the thread
};

// Owns the panes of the active workspace: their order, focus, visibility and
// the reference-counted backend views they hold. Extra panes are created and
// destroyed with the workspace; the primary pane is never destroyed.
class PaneManager : public QAbstractListModel
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("PaneManager is exposed via app.panes")
    Q_PROPERTY(int count READ rowCount NOTIFY countChanged)
    Q_PROPERTY(QString focusedPaneId READ focusedPaneId NOTIFY focusedPaneChanged)

public:
    enum Roles {
        PaneRole = Qt::UserRole + 1,
        PaneIdRole,
        SizeRole,
        FocusedRole,
        RenderedRole,
    };
    Q_ENUM(Roles)

    enum class OpenLimit { None, Backend, Count };

    explicit PaneManager(QObject *parent = nullptr);
    ~PaneManager() override;

    using PaneFactory = std::function<ConversationPane *(const QString &paneId)>;

    void setPrimaryPane(ConversationPane *pane);
    void setPaneFactory(PaneFactory factory);
    void setClient(MatrixClient *client);
    void setSettings(SettingsManager *settings);
    void setReturnModeProvider(std::function<int()> provider);
    void setRenderWindow(QQuickWindow *window);
    void setAccountContextProvider(std::function<QString()> userId,
                                   std::function<quint64()> generation);

    int rowCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    ConversationPane *focusedPane() const;
    QString focusedPaneId() const;
    ConversationPane *paneForId(const QString &paneId) const;
    ConversationPane *paneForRoom(const QString &roomId) const;
    QString paneIdForRoom(const QString &roomId) const;
    Q_INVOKABLE int paneIndex(const QString &paneId) const;
    Q_INVOKABLE QString paneIdAt(int index) const;
    QList<ConversationPane *> panes() const;
    bool isPaneVisible(const QString &paneId) const;
    bool isRendered(const QString &paneId) const;
    bool paneAtLatest(const QString &paneId) const;
    bool paneHydrating(const QString &paneId) const;
    int visiblePaneCount() const;
    QStringList openRoomViewsForTest() const;
    QStringList targetRoomIds() const;
    QStringList visibleRoomsAtLatest() const;

    void applyWorkspace(const WorkspaceSet::Workspace &workspace);
    void setPaneSizes(const QList<WorkspaceSet::PaneRecord> &panes);
    Q_INVOKABLE bool focusPane(const QString &paneId);
    Q_INVOKABLE bool focusNextPane();
    Q_INVOKABLE bool focusPreviousPane();
    void setPaneTarget(const QString &paneId, const QString &room,
                       const QString &threadRoot);
    void setThreadPanel(const QString &paneId, const QString &root, bool open);
    void refreshAvailability();
    void noteMembershipLoss(const QString &roomId, const QString &loss);
    Q_INVOKABLE void setRenderedPanes(const QStringList &paneIds);
    void setScreenVisibility(bool mainShown, bool settingsCovered);
    void setPaneAtLatest(const QString &paneId, bool atLatest);
    void setPaneHydrating(const QString &paneId, bool hydrating);

    OpenLimit openLimit() const;
    bool canOpenPane() const;
    QString paneLimitReason() const;

    PaneSourceRef captureSource(const QString &paneId) const;
    PaneSourceRef captureThreadSource(const QString &paneId) const;
    ConversationPane *paneForSource(const PaneSourceRef &source) const;
    bool isCurrent(const PaneSourceRef &source) const;

    void clearForAccountSwitch();

Q_SIGNALS:
    void countChanged();
    void focusedPaneChanged();

private:
    struct Entry {
        ConversationPane *pane = nullptr;
        QString id;
        double size = 1.0;
        bool rendered = true;
        bool visible = false;
        bool retained = false; // screen-hidden: timeline + backend view kept open
        bool atLatest = false;
        bool threadFailed = false;
        bool panelOwned = false;
        bool hydrating = false;
        bool timelineHeld = false;
        QString threadRoot;
        QString membershipLoss;
    };

    void attachPane(ConversationPane *pane);
    void evaluateAvailability(Entry &entry);
    void rebuildVisibility();
    void rebuildBackendViews();
    void syncThread(Entry &entry);
    void hideEntry(Entry &entry, bool keepTimeline = false);
    void showEntry(Entry &entry);
    void coverEntry(Entry &entry);
    void uncoverEntry(Entry &entry);
    void applyRenderWindow(ConversationPane *pane);
    void restoreWhenTimelineLoaded(Entry &entry);
    void releaseAllViews();
    int indexOfEntry(const QString &paneId) const;
    QString focusedRoom() const;

    QList<Entry> m_entries;
    ConversationPane *m_primary = nullptr;
    PaneFactory m_factory;
    MatrixClient *m_client = nullptr;
    SettingsManager *m_settings = nullptr;
    std::function<int()> m_returnMode;
    std::function<QString()> m_accountUserId;
    std::function<quint64()> m_accountGeneration;
    QString m_focusedId;
    QSet<ConversationPane *> m_attached;
    QHash<QString, int> m_roomRefs;
    QSet<QString> m_offlineCachedRooms;
    QSet<QString> m_openRooms;
    QString m_pendingSingleOpen;
    int m_lastVisibleCount = 0;
    bool m_everVisible = false;
    bool m_mainScreenShown = true;
    bool m_settingsCovered = false;
    bool m_singleTimelineReleased = false;
    bool m_refreshing = false;
    bool m_refreshAgain = false;
    bool m_suppressRefresh = false;
    QPointer<QQuickWindow> m_renderWindow;
};
