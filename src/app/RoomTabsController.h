#pragma once

#include "WorkspaceState.h"

#include <QObject>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

#include <functional>

class SettingsManager;

// Owns one account's room-tab layout, its debounced workspace write and the
// view data the tab strip shows. QML presents; AppController performs the
// navigation the controller asks for.
class RoomTabsController : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QVariantList tabs READ tabs NOTIFY tabsChanged)
    Q_PROPERTY(int activeIndex READ activeIndex NOTIFY tabsChanged)
    Q_PROPERTY(int count READ count NOTIFY tabsChanged)
    Q_PROPERTY(bool enabled READ enabled WRITE setEnabled NOTIFY enabledChanged)
    Q_PROPERTY(int anchorRestoresForTest READ anchorRestoresForTest
                   NOTIFY tabsChanged)
    Q_PROPERTY(bool writeAllowedForTest READ writeAllowedForTest
                   NOTIFY tabsChanged)
    Q_PROPERTY(bool dirtyForTest READ dirtyForTest NOTIFY tabsChanged)

public:
    explicit RoomTabsController(QObject *parent = nullptr);

    void setSettings(SettingsManager *settings)
    { m_settings = settings; }
    void setRoomSummaryProvider(
        std::function<QVariantMap(const QString &roomId)> provider)
    { m_summary = std::move(provider); }

    bool enabled() const { return m_enabled; }
    void setEnabled(bool on);

    QVariantList tabs() const;
    int activeIndex() const { return m_state.activeIndex(); }
    int count() const { return m_state.count(); }
    const lightning::WorkspaceState &state() const { return m_state; }
    lightning::WorkspaceState::Tab tabAt(int index) const
    { return m_state.tabAt(index); }
    lightning::WorkspaceState::Tab activeTab() const
    { return m_state.activeTab(); }

    void startAccount(const QString &userId, const QString &lastOpenedRoom);
    void endAccount();
    void saveNow();
    void refreshSummaries();

    // Navigation-facing mutations. A normal room open activates an existing
    // tab or replaces the active tab; only openInNewTab appends.
    bool noteRoomOpened(const QString &roomId, bool newTab,
                        bool userAction = true);
    bool canOpenInNewTab(const QString &roomId) const;
    bool setThread(const QString &roomId, const QString &thread,
                   bool threadPanel);
    void captureAnchor(const QString &roomId);
    void pruneUnjoined(const std::function<bool(const QString &roomId)> &joined);

    Q_INVOKABLE void activateTab(int index);
    Q_INVOKABLE void moveTab(int from, int to);
    Q_INVOKABLE void closeTab(int index);
    Q_INVOKABLE void activateNext();
    Q_INVOKABLE void activatePrevious();
    Q_INVOKABLE void closeActiveTab();
    Q_INVOKABLE void noteAnchorCandidate(const QString &eventId,
                                        const QString &roomId = QString());

    int anchorRestoresForTest() const { return m_anchorRestores; }
    bool writeAllowedForTest() const { return m_writeAllowed; }
    bool dirtyForTest() const { return m_dirty; }
    void noteAnchorRestoreForTest() { ++m_anchorRestores; }

Q_SIGNALS:
    void tabsChanged();
    void enabledChanged();
    void activationRequested(int index, const QString &roomId,
                             const QString &thread, const QString &anchor,
                             bool threadPanel);
    void tabLimitReached();

private:
    void scheduleSave();
    void emitActivation(int index);
    void emitTabsChanged();

    SettingsManager *m_settings = nullptr;
    std::function<QVariantMap(const QString &roomId)> m_summary;
    lightning::WorkspaceState m_state;
    QString m_account;
    QString m_anchorCandidate;
    QString m_anchorCandidateRoom;
    bool m_enabled = false;
    bool m_writeAllowed = false;
    bool m_dirty = false;
    QVariantList m_emittedTabs;
    int m_anchorRestores = 0;
    QTimer m_saveTimer;
};
