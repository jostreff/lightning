#include <QtTest/QtTest>

#include <memory>

#include <QAbstractListModel>
#include <QCoreApplication>
#include <QDateTime>
#include <QFont>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTranslator>
#include <QUrl>
#include <QVariantMap>

#include <algorithm>
#include <utility>

#include "app/AppController.h"
#include "auth/AuthManager.h"
#include "crypto/BackupController.h"
#include "crypto/CryptoBootstrapModel.h"
#include "crypto/CryptoHealthModel.h"
#include "crypto/RecoveryCenterModel.h"
#include "matrix/MockMatrixClient.h"

namespace {

constexpr int kSignalTimeoutMs = 5000;

QVariantMap readySnapshot()
{
    QVariantMap snapshot;
    snapshot.insert(QStringLiteral("device_id"), QStringLiteral("LIGHTDEV1"));
    snapshot.insert(QStringLiteral("device_verified"), true);
    snapshot.insert(QStringLiteral("device_cross_signed"), true);
    snapshot.insert(QStringLiteral("own_identity_available"), true);
    snapshot.insert(QStringLiteral("own_identity_verified"), true);
    snapshot.insert(QStringLiteral("has_master"), true);
    snapshot.insert(QStringLiteral("has_self_signing"), true);
    snapshot.insert(QStringLiteral("has_user_signing"), true);
    snapshot.insert(QStringLiteral("backup_exists_on_server"), true);
    snapshot.insert(QStringLiteral("backup_state"), QStringLiteral("enabled"));
    snapshot.insert(QStringLiteral("recovery_state"), QStringLiteral("enabled"));
    snapshot.insert(QStringLiteral("secret_storage_enabled"), true);
    return snapshot;
}

class FakeBackupClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;

    quint64 backupAction(const QString &action) override
    {
        backupActionNames.append(action);
        ++backupActions;
        lastOp = ++op;
        return lastOp;
    }

    quint64 crossSigningAction(const QString &action, const QString &recoveryKey,
                               bool replaceRecoveryKeyConfirmed) override
    {
        Q_UNUSED(action);
        Q_UNUSED(recoveryKey);
        Q_UNUSED(replaceRecoveryKeyConfirmed);
        ++crossSigningActions;
        lastOp = ++op;
        return lastOp;
    }

    quint64 requestBackupProgress() override
    {
        ++progressRequests;
        lastProgressId = ++op;
        return lastProgressId;
    }

    void acknowledgeInterruptedSetup() override { ++acknowledged; }

    int mutations() const
    {
        return backupActions + crossSigningActions + acknowledged;
    }

    int backupActions = 0;
    int crossSigningActions = 0;
    int progressRequests = 0;
    int acknowledged = 0;
    QStringList backupActionNames;
    quint64 op = 0;
    quint64 lastOp = 0;
    quint64 lastProgressId = 0;
};

class FakeApp : public QObject
{
    Q_OBJECT
    Q_PROPERTY(QObject *recoveryCenter READ recoveryCenter CONSTANT)
    Q_PROPERTY(QObject *cryptoHealth READ cryptoHealth CONSTANT)
public:
    explicit FakeApp(QObject *model, QObject *health = nullptr,
                     QObject *parent = nullptr)
        : QObject(parent), m_model(model), m_health(health)
    {
    }
    QObject *recoveryCenter() const { return m_model; }
    QObject *cryptoHealth() const { return m_health; }

private:
    QObject *m_model = nullptr;
    QObject *m_health = nullptr;
};

class LongTextModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(bool refreshing READ refreshing CONSTANT)
    Q_PROPERTY(QVariantMap readiness READ readiness CONSTANT)
    Q_PROPERTY(QString readinessResultType READ readinessResultType CONSTANT)
public:
    enum Role {
        IssueIdRole = Qt::UserRole + 1,
        SeverityRole,
        KnowledgeRole,
        LabelRole,
        ExplanationRole,
        ActionIdRole,
        ObservedAtRole
    };

    explicit LongTextModel(
        QString explanation,
        QString label = QStringLiteral("Long translated explanation"),
        QString severity = QStringLiteral("warning"),
        QString knowledge = QStringLiteral("unknown"),
        QString actionId = QStringLiteral("refresh"),
        QObject *parent = nullptr)
        : QAbstractListModel(parent),
          m_explanation(std::move(explanation)),
          m_label(std::move(label)),
          m_severity(std::move(severity)),
          m_knowledge(std::move(knowledge)),
          m_actionId(std::move(actionId))
    {
    }

    int rowCount(const QModelIndex &parent = QModelIndex()) const override
    {
        return parent.isValid() ? 0 : 1;
    }
    QVariant data(const QModelIndex &index, int role) const override
    {
        if (!index.isValid() || index.row() != 0)
            return {};
        switch (role) {
        case IssueIdRole:
            return QStringLiteral("longText");
        case SeverityRole:
            return m_severity;
        case KnowledgeRole:
            return m_knowledge;
        case LabelRole:
            return m_label;
        case ExplanationRole:
            return m_explanation;
        case ActionIdRole:
            return m_actionId;
        case ObservedAtRole:
            return QDateTime::currentDateTimeUtc();
        default:
            return {};
        }
    }
    QHash<int, QByteArray> roleNames() const override
    {
        return {
            { IssueIdRole, "issueId" },
            { SeverityRole, "severity" },
            { KnowledgeRole, "knowledge" },
            { LabelRole, "label" },
            { ExplanationRole, "explanation" },
            { ActionIdRole, "actionId" },
            { ObservedAtRole, "observedAt" },
        };
    }
    bool refreshing() const { return false; }
    QVariantMap readiness() const
    {
        return { { QStringLiteral("resultType"),
                   QStringLiteral("readinessObserved") },
                 { QStringLiteral("observed"), true } };
    }
    QString readinessResultType() const
    {
        return QStringLiteral("readinessObserved");
    }
    Q_INVOKABLE void refresh() {}

private:
    QString m_explanation;
    QString m_label;
    QString m_severity;
    QString m_knowledge;
    QString m_actionId;
};

class LongControlTranslator final : public QTranslator
{
public:
    bool isEmpty() const override { return false; }
    QString translate(const char *, const char *source, const char *, int) const override
    {
        const QString text = QString::fromUtf8(source);
        if (text == QLatin1String("Recovery center"))
            return QStringLiteral("Recovery center for encrypted history and "
                                  "key backup status");
        if (text == QLatin1String("Check again"))
            return QStringLiteral("Check the recovery state once more for "
                                  "this session");
        if (text == QLatin1String("Checking…"))
            return QStringLiteral("Checking the recovery state for this session");
        if (text == QLatin1String("Verify this session"))
            return QStringLiteral("Verify this session with another verified "
                                  "device");
        if (text == QLatin1String("Known"))
            return QStringLiteral("Known from this session and its key backup "
                                  "history");
        if (text == QLatin1String("Unknown"))
            return QStringLiteral("Not yet known from this session and its key "
                                  "backup");
        if (text == QLatin1String("Unavailable"))
            return QStringLiteral("Not available in this build for this account");
        if (text == QLatin1String("How to test recovery"))
            return QStringLiteral("Test recovery on another device ").repeated(12);
        if (text == QLatin1String("Hide how to test recovery"))
            return QStringLiteral("Hide recovery test instructions ").repeated(12);
        return text;
    }
};

class VeryLongControlTranslator final : public QTranslator
{
public:
    bool isEmpty() const override { return false; }
    QString translate(const char *, const char *source, const char *, int) const override
    {
        const QString text = QString::fromUtf8(source);
        if (text == QLatin1String("Recovery center"))
            return QStringLiteral("Recovery center for encrypted history and "
                                  "key backup status for this account and every "
                                  "verified device");
        if (text == QLatin1String("Check again"))
            return QStringLiteral("Check the recovery state once more for this "
                                  "session after unlocking the credential store "
                                  "and completing cross-signing");
        if (text == QLatin1String("Checking…"))
            return QStringLiteral("Checking the recovery state for this session "
                                  "and every verified device");
        if (text == QLatin1String("Verify this session"))
            return QStringLiteral("Verify this session with another verified "
                                  "device before continuing to recover the "
                                  "encrypted history of this account");
        if (text == QLatin1String("Known"))
            return QStringLiteral("Known from this session and from the key "
                                  "backup history of this account and every "
                                  "other verified device, including the ones "
                                  "that have not synchronised yet");
        return text;
    }
};

QByteArray sectionScene(bool rtl)
{
    return QByteArray(R"QML(
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MatrixClient

ApplicationWindow {
    objectName: "recoveryCenterHarnessWindow"
    width: 720
    height: 900
    visible: true
    ColumnLayout {
        LayoutMirroring.enabled: %1
        LayoutMirroring.childrenInherit: true
        anchors.fill: parent
        anchors.margins: 8
        AppButton {
            objectName: "focusBeforeRecovery"
            text: "Start"
        }
        RecoveryCenterSection {
            Layout.fillWidth: true
        }
    }
}
)QML").replace("%1", rtl ? "true" : "false");
}

const char *kControlScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    objectName: "controlHarnessWindow"
    width: 800
    height: 400
    visible: true
    Column {
        spacing: 8
        AppButton {
            objectName: "naturalButton"
            width: implicitWidth
            text: "Check again"
            Accessible.name: text
        }
        StatusChip {
            objectName: "naturalChip"
            width: implicitWidth
            storm: true
            label: "Known"
            iconName: "warning"
            tone: "warning"
        }
    }
}
)QML";

const char *kSettingsScene = R"QML(
import QtQuick
import QtQuick.Controls
import MatrixClient

ApplicationWindow {
    objectName: "recoveryCenterSettingsWindow"
    width: 1200
    height: 820
    visible: true
    SettingsScreen {
        anchors.fill: parent
    }
}
)QML";

QQuickItem *findItem(QQuickItem *parent, const QString &name)
{
    if (!parent)
        return nullptr;
    if (parent->objectName() == name)
        return parent;
    const auto children = parent->childItems();
    for (QQuickItem *child : children) {
        if (QQuickItem *hit = findItem(child, name))
            return hit;
    }
    return nullptr;
}

void collectNamed(QQuickItem *parent, const QString &prefix, QList<QQuickItem *> &out)
{
    if (!parent)
        return;
    if (parent->objectName().startsWith(prefix))
        out.append(parent);
    const auto children = parent->childItems();
    for (QQuickItem *child : children)
        collectNamed(child, prefix, out);
}

QList<QQuickItem *> named(QQuickItem *root, const QString &prefix)
{
    QList<QQuickItem *> out;
    collectNamed(root, prefix, out);
    return out;
}

int visibleRows(QQuickItem *section)
{
    int count = 0;
    for (QQuickItem *row : named(section, QStringLiteral("recoveryCenterRow_"))) {
        if (row->isVisible())
            ++count;
    }
    return count;
}

int visibleActionButtons(QQuickItem *section)
{
    int count = 0;
    for (QQuickItem *button :
         named(section, QStringLiteral("recoveryCenterAction_"))) {
        if (button->isVisible())
            ++count;
    }
    return count;
}

struct SectionHarness {
    CryptoHealthModel health;
    CryptoBootstrapModel bootstrap;
    BackupController backup;
    FakeBackupClient client;
    RecoveryCenterModel model;
    FakeApp *fakeApp = nullptr;
    QQmlEngine *engine = nullptr;
    QQmlComponent *component = nullptr;
    QObject *root = nullptr;
    QQuickWindow *window = nullptr;
    QQuickItem *section = nullptr;
    QString loadError;
    int healthRefreshes = 0;

    explicit SectionHarness(bool supported)
        : SectionHarness(60000, nullptr, false, 1.0, supported)
    {
    }

    explicit SectionHarness(int refreshTimeoutMs = 60000,
                            QObject *centerOverride = nullptr, bool rtl = false,
                            qreal scale = 1.0, bool supported = true)
    {
        health.setSupported(true);
        backup.setClient(&client);
        model.setSources(&health, &bootstrap, &backup);
        model.setRefreshTimeoutMsForTest(refreshTimeoutMs);
        if (!supported)
            health.setSupported(false);
        model.setHealthRefresh([this] { ++healthRefreshes; });
        fakeApp = new FakeApp(centerOverride ? centerOverride : &model,
                              &health);

        engine = new QQmlEngine;
        engine->rootContext()->setContextProperty(QStringLiteral("app"), fakeApp);
        if (!qFuzzyCompare(scale, 1.0)) {
            QQmlComponent theme(engine);
            theme.setData(QByteArray("import QtQuick\nimport MatrixClient\n"
                                     "QtObject { Component.onCompleted: "
                                     "AppTheme.textScale = %1 }")
                              .replace("%1", QByteArray::number(scale, 'f', 2)),
                          QUrl());
            QObject *owner = theme.create();
            if (!owner)
                qWarning("%s", qPrintable(theme.errorString()));
            QCoreApplication::processEvents();
            delete owner;
        }
        component = new QQmlComponent(engine);
        component->setData(sectionScene(rtl), QUrl());
        root = component->create();
        if (!root) {
            loadError = component->errorString();
            return;
        }
        window = qobject_cast<QQuickWindow *>(root);
        if (!window) {
            loadError = QStringLiteral("the section scene is not a window");
            return;
        }
        QTest::qWaitForWindowExposed(window);
        section = findItem(window->contentItem(),
                           QStringLiteral("recoveryCenterSection"));
        if (!section) {
            loadError = QStringLiteral("RecoveryCenterSection was not created");
            return;
        }
        settleInitialRefresh();
    }

    ~SectionHarness()
    {
        delete root;
        delete component;
        delete engine;
        delete fakeApp;
    }

    QQuickItem *find(const QString &name) const
    {
        return findItem(section, name);
    }

    QQuickItem *findScene(const QString &name) const
    {
        return findItem(window ? window->contentItem() : nullptr, name);
    }

    void click(const QString &name)
    {
        auto *target = find(name);
        QVERIFY2(target, qPrintable(name));
        QMetaObject::invokeMethod(target, "clicked");
    }

    void apply(const QVariantMap &snapshot)
    {
        health.applySnapshot(snapshot, health.generation());
        QCoreApplication::processEvents();
    }

    void deliverProgress(const QString &backupState, const QString &uploadState,
                         qint64 backedUp, qint64 total,
                         bool countsObserved = true)
    {
        Q_EMIT client.backupProgress(backupState, uploadState, backedUp, total,
                                     client.lastProgressId, countsObserved);
    }

    void settleInitialRefresh()
    {
        QCoreApplication::processEvents();
        if (model.refreshing() && client.lastProgressId != 0)
            deliverProgress(QStringLiteral("unknown"), QStringLiteral("unknown"),
                            0, 0, false);
        QCoreApplication::processEvents();
    }

    void resetCounters()
    {
        client.backupActions = 0;
        client.crossSigningActions = 0;
        client.acknowledged = 0;
        client.progressRequests = 0;
        healthRefreshes = 0;
    }
};

QRectF sceneRect(QQuickItem *item)
{
    return item->mapRectToScene(QRectF(0, 0, item->width(), item->height()));
}

qreal sceneCenterX(QQuickItem *item)
{
    return sceneRect(item).center().x();
}

QString rectText(const QRectF &rect)
{
    return QStringLiteral("[%1,%2 %3x%4]")
        .arg(qRound(rect.x()))
        .arg(qRound(rect.y()))
        .arg(qRound(rect.width()))
        .arg(qRound(rect.height()));
}

QVariant layoutHint(QQuickItem *item, const char *name)
{
    return QQmlProperty::read(item, QStringLiteral("Layout.") + name,
                              qmlContext(item));
}

QString namedAncestor(QQuickItem *item)
{
    for (QQuickItem *p = item; p; p = p->parentItem()) {
        if (!p->objectName().isEmpty())
            return p->objectName();
    }
    return QStringLiteral("<unnamed>");
}

bool textFits(QQuickItem *item)
{
    if (!item)
        return false;
    if (item->property("truncated").toBool())
        return true;
    return item->property("contentWidth").toReal() <= item->width() + 1
           && item->property("contentHeight").toReal() <= item->height() + 1;
}

QString accessibleName(QQuickItem *item)
{
    return QQmlProperty::read(item, QStringLiteral("Accessible.name"),
                              qmlContext(item))
        .toString()
        .trimmed();
}

QStringList visibleTexts(QQuickItem *root)
{
    QStringList texts;
    QList<QQuickItem *> stack{ root };
    while (!stack.isEmpty()) {
        QQuickItem *item = stack.takeLast();
        stack.append(item->childItems());
        if (!item->isVisible())
            continue;
        QVariant text = item->property("text");
        if (!text.isValid())
            text = item->property("label");
        if (text.isValid() && !text.toString().isEmpty())
            texts << text.toString();
    }
    return texts;
}

bool deliverDeviceList(RecoveryCenterModel &model, bool loaded,
                       const QVariantList &devices)
{
    model.setSessionDevices(loaded, devices);
    return true;
}

QVariantMap deviceEntry(const QString &id, bool current, bool trusted)
{
    QVariantMap entry;
    entry.insert(QStringLiteral("deviceId"), id);
    entry.insert(QStringLiteral("isCurrent"), current);
    entry.insert(QStringLiteral("trusted"), trusted);
    return entry;
}

QList<QQuickItem *> visibleActionsInVisualOrder(QQuickItem *section)
{
    QList<QQuickItem *> actions;
    for (QQuickItem *action :
         named(section, QStringLiteral("recoveryCenterAction_"))) {
        if (action->isVisible())
            actions.append(action);
    }
    std::stable_sort(actions.begin(), actions.end(),
              [](QQuickItem *a, QQuickItem *b) {
                  const QRectF ra = sceneRect(a);
                  const QRectF rb = sceneRect(b);
                  if (!qFuzzyCompare(ra.top() + 1, rb.top() + 1))
                      return ra.top() < rb.top();
                  return ra.left() < rb.left();
              });
    return actions;
}

QString actionIssueId(QQuickItem *action)
{
    const QString prefix = QStringLiteral("recoveryCenterAction_");
    return action->objectName().mid(prefix.size());
}

QString longExplanation()
{
    const QString sentence = QStringLiteral(
        "This explanation is deliberately much longer than the usual one so "
        "that a translated sentence has to wrap inside the card without "
        "leaving it, even when the window is narrow and the interface text "
        "grows, and it keeps going for several lines to reach the size of a "
        "real translation. ");
    QString out;
    while (out.size() < 300)
        out += sentence;
    return out.left(340);
}

QVariant qmlValue(QObject *scope, const QString &expression)
{
    QQmlExpression value(qmlContext(scope), nullptr, expression);
    const QVariant result = value.evaluate();
    if (value.hasError())
        qWarning("%s", qPrintable(value.error().toString()));
    return result;
}

void setTextScale(QObject *scope, qreal scale)
{
    qmlValue(scope, QStringLiteral("AppTheme.textScale = %1").arg(scale));
    QCoreApplication::processEvents();
}

QString recoveryCardContainmentError(SectionHarness &harness,
                                     const QString &issueId)
{
    auto *row = harness.find(QStringLiteral("recoveryCenterRow_") + issueId);
    auto *explanation =
        harness.find(QStringLiteral("recoveryCenterExplanation_") + issueId);
    if (!row || !explanation)
        return QStringLiteral("%1 row or explanation is missing").arg(issueId);

    QQuickItem *card = row->parentItem();
    while (card && card->parentItem() != harness.section)
        card = card->parentItem();
    if (!card)
        return QStringLiteral("the row is not inside a card");

    QStringList failures;
    const QRectF cardRect = sceneRect(card);
    if (cardRect.width() > harness.window->width()) {
        failures << QStringLiteral("card is %1px wide in a %2px window")
                        .arg(cardRect.width())
                        .arg(harness.window->width());
    }

    QList<QQuickItem *> stack{ card };
    int contained = 0;
    while (!stack.isEmpty()) {
        QQuickItem *item = stack.takeLast();
        if (item->isVisible() && item->width() > 0 && item->height() > 0) {
            const QRectF rect = sceneRect(item);
            if (!cardRect.adjusted(-1, -1, 1, 1).contains(rect)) {
                failures << QStringLiteral("%1 (%2) under %3 %4 leaves card %5")
                                .arg(item->objectName(),
                                     QString::fromLatin1(
                                         item->metaObject()->className()),
                                     namedAncestor(item->parentItem()),
                                     rectText(rect), rectText(cardRect));
            }
            ++contained;
        }
        stack.append(item->childItems());
    }
    if (contained < 5)
        failures << QStringLiteral("only %1 items under the card").arg(contained);

    const QRectF rowRect = sceneRect(row);
    for (QQuickItem *child : row->childItems()) {
        if (!child->isVisible() || child->width() <= 0 || child->height() <= 0)
            continue;
        if (!rowRect.adjusted(-1, -1, 1, 1).contains(sceneRect(child))) {
            failures << QStringLiteral("%1 %2 outside row %3")
                            .arg(child->objectName(),
                                 rectText(sceneRect(child)), rectText(rowRect));
        }
    }
    if (failures.isEmpty())
        return {};

    auto *checked = harness.find(
        QStringLiteral("recoveryCenterChecked_") + issueId);
    auto *action = harness.find(
        QStringLiteral("recoveryCenterAction_") + issueId);
    QString detail = QStringLiteral("row=%1 checked=%2 action=%3\n%4")
                         .arg(rectText(rowRect),
                              checked ? rectText(sceneRect(checked))
                                      : QStringLiteral("missing"),
                              action ? rectText(sceneRect(action))
                                     : QStringLiteral("missing"),
                              failures.join('\n'));
    if (checked) {
        detail += QStringLiteral("\nchecked width=%1 implicit=%2 min=%3 pref=%4")
                      .arg(checked->width())
                      .arg(checked->implicitWidth())
                      .arg(layoutHint(checked, "minimumWidth").toReal())
                      .arg(layoutHint(checked, "preferredWidth").toReal());
    }
    if (action) {
        detail += QStringLiteral("\naction width=%1 implicit=%2 min=%3 text=%4")
                      .arg(action->width())
                      .arg(action->implicitWidth())
                      .arg(layoutHint(action, "minimumWidth").toReal())
                      .arg(action->property("text").toString());
        if (auto *label = action->findChild<QQuickItem *>(
                QStringLiteral("buttonLabel"))) {
            detail += QStringLiteral(" label width=%1 implicit=%2 text=%3")
                          .arg(label->width())
                          .arg(label->implicitWidth())
                          .arg(label->property("text").toString());
        }
    }
    return detail;
}

}

class RecoveryCenterQmlTest : public QObject
{
    Q_OBJECT

private:
    QTemporaryDir m_configHome;
    QTemporaryDir m_dataHome;
    AppController *m_controller = nullptr;
    QQmlEngine *m_settingsEngine = nullptr;
    QQmlComponent *m_settingsComponent = nullptr;
    QObject *m_settingsRoot = nullptr;
    QQuickWindow *m_settingsWindow = nullptr;

    QQuickItem *settingsItem(const QString &name) const
    {
        return findItem(m_settingsWindow->contentItem(), name);
    }

    QQuickItem *settingsScreen() const
    {
        return settingsItem(QStringLiteral("settingsScreenRoot"));
    }

    QVariant callScreen(const char *method, const QVariant &a = QVariant())
    {
        auto *screen = settingsScreen();
        QVariant ret;
        if (a.isValid()) {
            const bool ok = QMetaObject::invokeMethod(
                screen, method, Q_RETURN_ARG(QVariant, ret),
                Q_ARG(QVariant, a));
            if (!ok)
                qWarning("could not call %s on the settings screen", method);
        } else {
            const bool ok = QMetaObject::invokeMethod(
                screen, method, Q_RETURN_ARG(QVariant, ret));
            if (!ok)
                qWarning("could not call %s on the settings screen", method);
        }
        return ret;
    }

    void showPrivacySection()
    {
        auto *screen = settingsScreen();
        QVERIFY(screen);
        screen->setProperty("section", QStringLiteral("privacy"));
        QCoreApplication::processEvents();
        QTest::qWait(100);
    }

    void exposeCryptoSettings()
    {
        // These cards are Rust-only; surface them on the mock fixture so the
        // navigation lands on the real controls.
        for (const char *name : { "recoveryKeyCard", "crossSigningSetupCard" }) {
            if (auto *item = settingsItem(QString::fromLatin1(name)))
                item->setProperty("visible", true);
        }
        QCoreApplication::processEvents();
    }

    void resetControllerState()
    {
        m_controller->recoveryCenter()->setCredentialsUnavailable(false);
        m_controller->cryptoHealth()->resetForNewGeneration();
        m_controller->cryptoHealth()->setError(false);
        QCoreApplication::processEvents();
    }

    void applyHealth(const QVariantMap &snapshot)
    {
        m_controller->cryptoHealth()->setSupported(true);
        m_controller->cryptoHealth()->applySnapshot(
            snapshot, m_controller->cryptoHealth()->generation());
        QCoreApplication::processEvents();
    }

    void clickItem(QQuickItem *item)
    {
        QVERIFY(item);
        QMetaObject::invokeMethod(item, "clicked");
        QCoreApplication::processEvents();
    }

    qreal itemTopInViewport(QQuickItem *target) const
    {
        auto *flick = settingsItem(QStringLiteral("settingsContentFlick"));
        if (!flick || !target)
            return -1000;
        return target->mapToItem(flick, QPointF(0, 0)).y();
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QVERIFY(m_dataHome.isValid());
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("recovery-center-qml-test"));
        QSettings().clear();

        m_controller = new AppController(AppController::MockBackend);
        QSignalSpy loginSpy(m_controller->auth(), &AuthManager::loginSucceeded);
        m_controller->auth()->login(QStringLiteral("https://mock.local"),
                                    QStringLiteral("alice"),
                                    QStringLiteral("mock-password-fixture"));
        QVERIFY(loginSpy.wait(kSignalTimeoutMs));
        QTRY_VERIFY(m_controller->loggedIn());

        m_settingsEngine = new QQmlEngine;
        m_settingsEngine->rootContext()->setContextProperty(
            QStringLiteral("app"), m_controller);
        m_settingsComponent = new QQmlComponent(m_settingsEngine);
        m_settingsComponent->setData(QByteArray(kSettingsScene), QUrl());
        m_settingsRoot = m_settingsComponent->create();
        QVERIFY2(m_settingsRoot,
                 qPrintable(m_settingsComponent->errorString()));
        m_settingsWindow = qobject_cast<QQuickWindow *>(m_settingsRoot);
        QVERIFY(m_settingsWindow);
        QVERIFY(QTest::qWaitForWindowExposed(m_settingsWindow));
    }

    void cleanupTestCase()
    {
        delete m_settingsRoot;
        delete m_settingsComponent;
        delete m_settingsEngine;
        delete m_controller;
    }

    void rowsShowLabelExplanationIndicatorAndOneAction()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("device_cross_signed"), false);
        snapshot.insert(QStringLiteral("has_self_signing"), false);
        snapshot.insert(QStringLiteral("has_user_signing"), false);
        snapshot.insert(QStringLiteral("backup_exists_on_server"), false);
        harness.apply(snapshot);

        auto *row = harness.find(QStringLiteral("recoveryCenterRow_deviceUnverified"));
        QVERIFY(row && row->isVisible());
        auto *label = harness.find(
            QStringLiteral("recoveryCenterLabel_deviceUnverified"));
        QVERIFY(label);
        QVERIFY(!label->property("text").toString().isEmpty());
        QCOMPARE(label->property("textFormat").toInt(),
                 int(Qt::PlainText));
        auto *explanation = harness.find(
            QStringLiteral("recoveryCenterExplanation_deviceUnverified"));
        QVERIFY(explanation);
        QVERIFY(!explanation->property("text").toString().isEmpty());
        QCOMPARE(explanation->property("textFormat").toInt(),
                 int(Qt::PlainText));

        auto *indicator = harness.find(
            QStringLiteral("recoveryCenterIndicator_deviceUnverified"));
        QVERIFY(indicator);
        QCOMPARE(indicator->property("tone").toString(), QStringLiteral("warning"));
        QCOMPARE(indicator->property("label").toString(), QStringLiteral("Known"));

        auto *action = harness.find(
            QStringLiteral("recoveryCenterAction_deviceUnverified"));
        QVERIFY(action && action->isVisible());
        QCOMPARE(action->property("text").toString(),
                 QStringLiteral("Verify this session"));
        QCOMPARE(visibleActionButtons(harness.section), 2);
        QCOMPARE(harness.client.mutations(), 0);
    }

    void unsupportedBackendHasNoFunctionalControl()
    {
        SectionHarness harness(false);
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        QVERIFY(!harness.model.refreshing());
        QCOMPARE(harness.client.progressRequests, 0);
        QCOMPARE(harness.healthRefreshes, 0);

        auto *row = harness.find(QStringLiteral("recoveryCenterRow_unsupported"));
        QVERIFY(row && row->isVisible());
        auto *indicator = harness.find(
            QStringLiteral("recoveryCenterIndicator_unsupported"));
        QVERIFY(indicator);
        QCOMPARE(indicator->property("label").toString(),
                 QStringLiteral("Unavailable"));
        auto *action = harness.find(
            QStringLiteral("recoveryCenterAction_unsupported"));
        QVERIFY(action);
        QVERIFY(!action->isVisible());
        QCOMPARE(visibleActionButtons(harness.section), 0);
        auto *refresh = harness.find(QStringLiteral("recoveryCenterRefresh"));
        QVERIFY(refresh);
        QVERIFY(!refresh->isVisible());
        QVERIFY(!refresh->property("enabled").toBool());
        QCOMPARE(harness.client.mutations(), 0);
    }

    void observedAtIsShownAsCheckedTime()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("backup_exists_on_server"), false);
        snapshot.insert(QStringLiteral("backup_state"), QStringLiteral("unknown"));
        harness.apply(snapshot);

        auto *checked = harness.find(
            QStringLiteral("recoveryCenterChecked_deviceVerified"));
        QVERIFY(checked);
        QVERIFY(checked->isVisible());
        const QString text = checked->property("text").toString();
        QVERIFY2(text.startsWith(QStringLiteral("Checked ")),
                 qPrintable(text));
        QCOMPARE(harness.client.mutations(), 0);
    }

    void pendingCheckIsNotShownAsChecked()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        harness.apply(readySnapshot());
        harness.resetCounters();

        harness.click(QStringLiteral("recoveryCenterRefresh"));
        QCoreApplication::processEvents();
        QVERIFY(harness.model.refreshing());
        auto *row = harness.find(QStringLiteral("recoveryCenterRow_checking"));
        QVERIFY(row && row->isVisible());
        auto *checked = harness.find(
            QStringLiteral("recoveryCenterChecked_checking"));
        QVERIFY(checked);
        QVERIFY(!checked->isVisible());
        QCOMPARE(harness.client.mutations(), 0);
    }

    void checkAgainRefreshesWithoutMutating()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        harness.apply(readySnapshot());
        harness.resetCounters();

        harness.click(QStringLiteral("recoveryCenterRefresh"));
        QCoreApplication::processEvents();

        QCOMPARE(harness.healthRefreshes, 1);
        QCOMPARE(harness.client.progressRequests, 1);
        QCOMPARE(harness.client.mutations(), 0);
        harness.deliverProgress(QStringLiteral("enabled"),
                                QStringLiteral("done"), 10, 10);
        QVERIFY(!harness.model.refreshing());
    }

    void followingEveryInfoLinkNavigatesAndNeverMutates()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("device_cross_signed"), false);
        snapshot.insert(QStringLiteral("has_self_signing"), false);
        snapshot.insert(QStringLiteral("has_user_signing"), false);
        snapshot.insert(QStringLiteral("backup_state"), QStringLiteral("unknown"));
        snapshot.insert(QStringLiteral("recovery_state"),
                        QStringLiteral("incomplete"));
        harness.apply(snapshot);
        harness.model.setCredentialsUnavailable(true);
        QCoreApplication::processEvents();

        QSignalSpy navigated(harness.section,
                             SIGNAL(navigateRequested(QString, QString)));
        QVERIFY(navigated.isValid());

        struct Expected {
            const char *issue;
            const char *section;
            const char *anchor;
        };
        const Expected expected[] = {
            { "deviceUnverified", "sessions", "sessionsTrustCard" },
            { "backupUnusable", "privacy", "recoveryEntry" },
            { "setupIncomplete", "sessions", "backupManagementCard" },
            { "credentialsUnavailable", "privacy", "privacyStorageFactsCard" },
        };
        for (const Expected &e : expected) {
            const QString buttonName =
                QStringLiteral("recoveryCenterAction_")
                + QLatin1String(e.issue);
            auto *button = harness.find(buttonName);
            QVERIFY2(button && button->isVisible(),
                     qPrintable(QStringLiteral("missing %1").arg(buttonName)));
            harness.click(buttonName);
            QCOMPARE(navigated.count(), 1);
            const QList<QVariant> args = navigated.takeFirst();
            QCOMPARE(args.at(0).toString(), QString::fromLatin1(e.section));
            QCOMPARE(args.at(1).toString(), QString::fromLatin1(e.anchor));
        }
        QCOMPARE(harness.client.mutations(), 0);
        QCOMPARE(harness.client.acknowledged, 0);

        const auto children =
            harness.section->findChildren<QQuickItem *>();
        for (QQuickItem *child : children) {
            QVERIFY2(!QString::fromLatin1(child->metaObject()->className())
                          .contains(QStringLiteral("RecoveryKeyEntry")),
                     "the center embedded a second recovery-key entry");
        }
        const auto objects = harness.section->findChildren<QObject *>();
        for (QObject *object : objects) {
            const QString className =
                QString::fromLatin1(object->metaObject()->className());
            QVERIFY2(!className.contains(QStringLiteral("BackupController")),
                     "the center created a second backup controller");
            QVERIFY2(!className.contains(QStringLiteral("RecoveryCenterModel")),
                     "the center created a second recovery-center model");
        }
    }

    void usableBackupLinksToProgressWithoutMutating()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        harness.apply(readySnapshot());
        harness.resetCounters();
        harness.click(QStringLiteral("recoveryCenterRefresh"));
        harness.deliverProgress(QStringLiteral("enabled"),
                                QStringLiteral("done"), 10, 10);

        auto *row = harness.find(QStringLiteral("recoveryCenterRow_backupUsable"));
        QVERIFY(row && row->isVisible());
        auto *action = harness.find(
            QStringLiteral("recoveryCenterAction_backupUsable"));
        QVERIFY(action && action->isVisible());
        QCOMPARE(action->property("text").toString(),
                 QStringLiteral("View backup progress"));

        QSignalSpy navigated(harness.section,
                             SIGNAL(navigateRequested(QString, QString)));
        harness.click(QStringLiteral("recoveryCenterAction_backupUsable"));
        QCOMPARE(navigated.count(), 1);
        QCOMPARE(navigated.at(0).at(0).toString(), QStringLiteral("sessions"));
        QCOMPARE(navigated.at(0).at(1).toString(),
                 QStringLiteral("backupManagementCard"));
        QCOMPARE(harness.client.mutations(), 0);
    }

    void accountSwitchWhileRefreshPendingClearsTheSection()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        harness.model.setAccountUserId(QStringLiteral("alice:example.org"));
        harness.apply(readySnapshot());
        QVERIFY(visibleRows(harness.section) > 0);

        harness.click(QStringLiteral("recoveryCenterRefresh"));
        QVERIFY(harness.model.refreshing());
        const quint64 staleRequest = harness.client.lastProgressId;

        harness.model.setAccountUserId(QStringLiteral("bob:example.org"));
        QCoreApplication::processEvents();
        QTest::qWait(10);
        QCOMPARE(harness.model.accountUserId(), QStringLiteral("bob:example.org"));
        QVERIFY(!harness.model.refreshing());
        QCOMPARE(visibleRows(harness.section), 0);

        Q_EMIT harness.client.backupProgress(QStringLiteral("enabled"),
                                             QStringLiteral("done"), 10, 10,
                                             staleRequest);
        QCoreApplication::processEvents();
        QCOMPARE(visibleRows(harness.section), 0);
        QCOMPARE(harness.client.mutations(), 0);
    }

    void accountRemovalClearsTheSection()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        harness.model.setAccountUserId(QStringLiteral("alice:example.org"));
        harness.apply(readySnapshot());
        QVERIFY(visibleRows(harness.section) > 0);

        harness.model.resetForAccount(QString());
        QCoreApplication::processEvents();
        QTest::qWait(10);
        QCOMPARE(harness.model.accountUserId(), QString());
        QCOMPARE(visibleRows(harness.section), 0);
        QCOMPARE(harness.client.mutations(), 0);
    }

    void lockedKeyringShowsCredentialGuidance()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        harness.apply(readySnapshot());
        harness.model.setCredentialsUnavailable(true);
        QCoreApplication::processEvents();

        auto *row = harness.find(
            QStringLiteral("recoveryCenterRow_credentialsUnavailable"));
        QVERIFY(row && row->isVisible());
        auto *action = harness.find(
            QStringLiteral("recoveryCenterAction_credentialsUnavailable"));
        QVERIFY(action && action->isVisible());
        QCOMPARE(action->property("text").toString(),
                 QStringLiteral("Credential help"));
        QCOMPARE(harness.client.mutations(), 0);
    }

    void failedBackupProgressStaysUnknownNotUsable()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        harness.model.setRefreshTimeoutMsForTest(10);
        harness.apply(readySnapshot());
        harness.resetCounters();
        harness.click(QStringLiteral("recoveryCenterRefresh"));
        QVERIFY(harness.model.refreshing());

        QTRY_VERIFY_WITH_TIMEOUT(!harness.model.refreshing(), 1000);

        auto *row = harness.find(QStringLiteral("recoveryCenterRow_checkFailed"));
        QVERIFY(row && row->isVisible());
        QVERIFY(!harness.find(QStringLiteral("recoveryCenterRow_backupUsable")));
        auto *checked = harness.find(
            QStringLiteral("recoveryCenterChecked_checkFailed"));
        QVERIFY(checked);
        QVERIFY(!checked->isVisible());
        QCOMPARE(harness.client.mutations(), 0);
    }

    void failedBackupUploadShowsPendingKeysWithoutMutating()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        harness.apply(readySnapshot());
        harness.resetCounters();
        harness.click(QStringLiteral("recoveryCenterRefresh"));
        QVERIFY(harness.model.refreshing());

        harness.deliverProgress(QStringLiteral("enabled"),
                                QStringLiteral("failed"), 3, 10);
        QVERIFY(!harness.model.refreshing());

        auto *row = harness.find(QStringLiteral("recoveryCenterRow_uploadPending"));
        QVERIFY(row && row->isVisible());
        auto *explanation = harness.find(
            QStringLiteral("recoveryCenterExplanation_uploadPending"));
        QVERIFY(explanation);
        const QString text = explanation->property("text").toString();
        QVERIFY2(text.contains(QStringLiteral("3")), qPrintable(text));
        QVERIFY2(text.contains(QStringLiteral("10")), qPrintable(text));
        auto *usable = harness.find(
            QStringLiteral("recoveryCenterRow_backupUsable"));
        QVERIFY2(!usable || !usable->isVisible(),
                 "a failed upload check must not report the backup as usable");
        QCOMPARE(harness.client.mutations(), 0);
    }

    void interruptedSetupIsNotReadAsCompleted()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("recovery_state"),
                        QStringLiteral("incomplete"));
        harness.apply(snapshot);

        auto *row = harness.find(QStringLiteral("recoveryCenterRow_setupIncomplete"));
        QVERIFY(row && row->isVisible());

        Q_EMIT harness.client.backupActionFinished(
            0, QStringLiteral("enable"), false, QString(),
            QStringLiteral("setup_interrupted"));
        QCoreApplication::processEvents();
        QCOMPARE(harness.backup.errorCategory(),
                 QStringLiteral("setup_interrupted"));
        QVERIFY2(harness.backup.error().contains(QStringLiteral("interrupted")),
                 qPrintable(harness.backup.error()));
        QCOMPARE(harness.client.acknowledged, 0);
        QCOMPARE(harness.client.backupActions, 0);
        QCOMPARE(harness.client.crossSigningActions, 0);

        QSignalSpy navigated(harness.section,
                             SIGNAL(navigateRequested(QString, QString)));
        harness.click(QStringLiteral("recoveryCenterAction_setupIncomplete"));
        QCOMPARE(navigated.count(), 1);
        QCOMPARE(navigated.at(0).at(1).toString(),
                 QStringLiteral("backupManagementCard"));
        QCoreApplication::processEvents();
        auto *afterNavigation = harness.find(
            QStringLiteral("recoveryCenterRow_setupIncomplete"));
        QVERIFY(afterNavigation);
        QVERIFY(afterNavigation->isVisible());
        QCOMPARE(harness.client.acknowledged, 0);

        harness.click(QStringLiteral("recoveryCenterRefresh"));
        QCoreApplication::processEvents();
        auto *afterRefresh = harness.find(
            QStringLiteral("recoveryCenterRow_setupIncomplete"));
        QVERIFY(afterRefresh);
        QVERIFY(afterRefresh->isVisible());
        QCOMPARE(harness.client.acknowledged, 0);
        QCOMPARE(harness.client.backupActions, 0);
        QCOMPARE(harness.client.crossSigningActions, 0);

        Q_EMIT harness.client.loggedOut();
        QCoreApplication::processEvents();
        QVERIFY(harness.backup.error().isEmpty());
        QVERIFY(harness.backup.notice().isEmpty());
        auto *afterClear = harness.find(
            QStringLiteral("recoveryCenterRow_setupIncomplete"));
        QVERIFY(afterClear);
        QVERIFY(afterClear->isVisible());
        QCOMPARE(harness.client.acknowledged, 0);
        QCOMPARE(harness.client.backupActions, 0);
        QCOMPARE(harness.client.crossSigningActions, 0);
    }

    void settingsSearchAndOutlineReachTheSection()
    {
        showPrivacySection();
        auto *search = settingsItem(QStringLiteral("settingsSearchField"));
        QVERIFY(search);
        search->setProperty("text", QStringLiteral("Recovery center"));
        QCoreApplication::processEvents();

        const QVariantList matches =
            settingsScreen()->property("matchedSearchResults").toList();
        QVERIFY(!matches.isEmpty());
        bool foundInSearch = false;
        for (const QVariant &entry : matches) {
            const QVariantMap map = entry.toMap();
            if (map.value(QStringLiteral("anchor")).toString()
                == QStringLiteral("recoveryCenterSection")) {
                foundInSearch = true;
                QCOMPARE(map.value(QStringLiteral("section")).toString(),
                         QStringLiteral("privacy"));
            }
        }
        QVERIFY(foundInSearch);
        search->setProperty("text", QString());
        QCoreApplication::processEvents();

        const QVariantList outline =
            callScreen("outlineEntries", QStringLiteral("privacy")).toList();
        bool foundInOutline = false;
        for (const QVariant &entry : outline) {
            const QVariantMap map = entry.toMap();
            if (map.value(QStringLiteral("label")).toString()
                == QStringLiteral("Recovery center")) {
                foundInOutline =
                    map.value(QStringLiteral("anchors")).toStringList()
                        .contains(QStringLiteral("recoveryCenterSection"));
            }
        }
        QVERIFY(foundInOutline);

        QVERIFY(settingsItem(QStringLiteral("recoveryCenterSection")));
    }

    void sectionSwitchShowsHeadingBeforeBodyBuilds()
    {
        auto *screen = settingsScreen();
        QVERIFY(screen);
        screen->setProperty("section", QStringLiteral("appearance"));
        QCoreApplication::processEvents();
        QTest::qWait(100);
        screen->setProperty("warmQueue", QVariantList{});
        screen->setProperty(
            "keptSections",
            QVariantList{QStringLiteral("appearance")});
        screen->setProperty(
            "builtSections",
            QVariantList{QStringLiteral("appearance")});
        QCoreApplication::processEvents();
        QVERIFY2(!settingsItem(QStringLiteral("strictDeviceTrustCheck")),
                 "the Privacy body was already built, so this case cannot "
                 "exercise the deferred switch");

        screen->setProperty("section", QStringLiteral("privacy"));
        auto *heading = settingsItem(QStringLiteral("privacyHeading"));
        QVERIFY2(heading,
                 "the Privacy heading does not exist outside the body "
                 "loader, so nothing can paint before the body builds");
        QVERIFY2(heading->isVisible(),
                 "the Privacy heading is not visible right after the switch");
        QVERIFY2(!settingsItem(QStringLiteral("strictDeviceTrustCheck")),
                 "the Privacy body built synchronously during the switch "
                 "instead of after its heading could paint");

        QTRY_VERIFY2(settingsItem(QStringLiteral("strictDeviceTrustCheck")),
                     "the Privacy body never built after the switch");
        auto *body = settingsItem(QStringLiteral("strictDeviceTrustCheck"));
        QVERIFY(body->isVisible());
        QVERIFY(heading->isVisible());
    }

    void settingsActionScrollsToTheExistingAnchor()
    {
        resetControllerState();
        m_controller->cryptoBootstrap()->reset();
        showPrivacySection();
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("device_cross_signed"), false);
        snapshot.insert(QStringLiteral("has_self_signing"), false);
        snapshot.insert(QStringLiteral("has_user_signing"), false);
        snapshot.insert(QStringLiteral("own_identity_available"), true);
        snapshot.insert(QStringLiteral("own_identity_verified"), false);
        snapshot.insert(QStringLiteral("backup_exists_on_server"), false);
        snapshot.insert(QStringLiteral("backup_state"), QStringLiteral("unknown"));
        snapshot.insert(QStringLiteral("recovery_state"), QStringLiteral("enabled"));
        applyHealth(snapshot);

        auto *verifyAction = settingsItem(
            QStringLiteral("recoveryCenterAction_deviceUnverified"));
        QVERIFY2(verifyAction && verifyAction->isVisible(),
                 "the recovery center did not show the verification action");
        QSignalSpy verificationSpy(
            m_controller, &AppController::verificationStateChanged);
        clickItem(verifyAction);
        QTest::qWait(500);

        auto *screen = settingsScreen();
        QCOMPARE(screen->property("section").toString(),
                 QStringLiteral("sessions"));
        QCOMPARE(screen->property("searchRevealAnchor").toString(),
                 QStringLiteral("sessionsTrustCard"));
        auto *verificationEntry =
            settingsItem(QStringLiteral("trustCardVerifyButton"));
        auto *flick = settingsItem(QStringLiteral("settingsContentFlick"));
        QVERIFY(verificationEntry && flick && verificationEntry->isVisible());
        QVERIFY(verificationEntry->property("enabled").toBool());
        const qreal entryTop = itemTopInViewport(verificationEntry);
        QVERIFY2(entryTop >= -1 && entryTop < flick->height(),
                 qPrintable(QStringLiteral("verification entry sits %1px into "
                                           "a %2px viewport")
                                .arg(entryTop).arg(flick->height())));
        QCOMPARE(verificationSpy.count(), 0);
        QVERIFY(m_controller->verificationState().isEmpty());
        QVERIFY(!m_controller->verificationActive());

        snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("backup_exists_on_server"), false);
        snapshot.insert(QStringLiteral("backup_state"), QStringLiteral("unknown"));
        applyHealth(snapshot);
        m_controller->recoveryCenter()->setCredentialsUnavailable(true);
        showPrivacySection();
        auto *credentialAction = settingsItem(
            QStringLiteral("recoveryCenterAction_credentialsUnavailable"));
        QVERIFY2(credentialAction && credentialAction->isVisible(),
                 "the recovery center did not show the credential action");
        clickItem(credentialAction);
        QTest::qWait(500);

        QCOMPARE(screen->property("section").toString(),
                 QStringLiteral("privacy"));
        QCOMPARE(screen->property("searchRevealAnchor").toString(),
                 QStringLiteral("privacyStorageFactsCard"));
        auto *facts = settingsItem(QStringLiteral("privacyStorageFactsCard"));
        QVERIFY(facts && flick && facts->isVisible());
        const qreal factsTop = itemTopInViewport(facts);
        QVERIFY2(factsTop >= -1 && factsTop < flick->height(),
                 qPrintable(QStringLiteral("credential guidance sits %1px into "
                                           "a %2px viewport")
                                .arg(factsTop).arg(flick->height())));
    }

    void settingsCryptoLinksRevealTheirCards()
    {
        resetControllerState();
        m_controller->cryptoBootstrap()->reset();
        showPrivacySection();
        exposeCryptoSettings();
        auto *screen = settingsScreen();
        auto *flick = settingsItem(QStringLiteral("settingsContentFlick"));
        QVERIFY(screen && flick);

        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("device_cross_signed"), true);
        snapshot.insert(QStringLiteral("backup_exists_on_server"), true);
        snapshot.insert(QStringLiteral("backup_state"), QStringLiteral("unknown"));
        applyHealth(snapshot);
        showPrivacySection();
        exposeCryptoSettings();

        auto *keyAction = settingsItem(
            QStringLiteral("recoveryCenterAction_backupUnusable"));
        QVERIFY2(keyAction && keyAction->isVisible(),
                 "the recovery center did not show the recovery-key action");
        clickItem(keyAction);
        QTest::qWait(500);
        QCOMPARE(screen->property("section").toString(),
                 QStringLiteral("privacy"));
        QCOMPARE(screen->property("searchRevealAnchor").toString(),
                 QStringLiteral("recoveryEntry"));
        auto *entry = settingsItem(QStringLiteral("recoveryEntry"));
        QVERIFY(entry && entry->isVisible());
        const qreal entryTop = itemTopInViewport(entry);
        QVERIFY2(entryTop >= -1 && entryTop < flick->height(),
                 qPrintable(QStringLiteral("recovery entry sits %1px into "
                                           "a %2px viewport")
                                .arg(entryTop).arg(flick->height())));

        snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("device_cross_signed"), true);
        snapshot.insert(QStringLiteral("backup_exists_on_server"), false);
        snapshot.insert(QStringLiteral("backup_state"), QStringLiteral("unknown"));
        applyHealth(snapshot);
        showPrivacySection();
        auto *setupAction = settingsItem(
            QStringLiteral("recoveryCenterAction_backupAbsent"));
        QVERIFY2(setupAction && setupAction->isVisible(),
                 "the recovery center did not show the backup-setup action");
        clickItem(setupAction);
        QTest::qWait(500);
        QCOMPARE(screen->property("section").toString(),
                 QStringLiteral("sessions"));
        QCOMPARE(screen->property("searchRevealAnchor").toString(),
                 QStringLiteral("backupManagementCard"));
        auto *backupCard = settingsItem(QStringLiteral("backupManagementCard"));
        QVERIFY(backupCard && backupCard->isVisible());
        const qreal setupTop = itemTopInViewport(backupCard);
        QVERIFY2(setupTop >= -1 && setupTop < flick->height(),
                 qPrintable(QStringLiteral("backup card sits %1px into "
                                           "a %2px viewport")
                                .arg(setupTop).arg(flick->height())));

        snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("device_cross_signed"), true);
        applyHealth(snapshot);
        showPrivacySection();
        auto *refresh = settingsItem(QStringLiteral("recoveryCenterRefresh"));
        QVERIFY2(refresh && refresh->isVisible(),
                 "the recovery center did not offer a check");
        clickItem(refresh);
        auto *client = m_controller->findChild<MockMatrixClient *>();
        QVERIFY(client);
        Q_EMIT client->backupProgress(QStringLiteral("enabled"),
                                      QStringLiteral("done"), 10, 10, 0);
        QCoreApplication::processEvents();
        QTRY_VERIFY_WITH_TIMEOUT(!m_controller->recoveryCenter()->refreshing(),
                                 1000);
        auto *progressAction = settingsItem(
            QStringLiteral("recoveryCenterAction_backupUsable"));
        QVERIFY2(progressAction && progressAction->isVisible(),
                 "the recovery center did not show the backup-progress action");
        QCOMPARE(progressAction->property("text").toString(),
                 QStringLiteral("View backup progress"));
        clickItem(progressAction);
        QTest::qWait(500);
        QCOMPARE(screen->property("section").toString(),
                 QStringLiteral("sessions"));
        QCOMPARE(screen->property("searchRevealAnchor").toString(),
                 QStringLiteral("backupManagementCard"));
        auto *progressCard = settingsItem(
            QStringLiteral("backupManagementCard"));
        QVERIFY(progressCard && progressCard->isVisible());
        const qreal progressTop = itemTopInViewport(progressCard);
        QVERIFY2(progressTop >= -1 && progressTop < flick->height(),
                 qPrintable(QStringLiteral("backup progress card sits %1px into "
                                           "a %2px viewport")
                                .arg(progressTop).arg(flick->height())));
    }

    void settingsCheckedTimeFollowsTheClockPreference()
    {
        resetControllerState();
        auto *settings = m_controller->settings();
        const int previous = settings->clockFormat();
        settings->setClockFormat(SettingsManager::kClockFormat24Hour);
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("backup_exists_on_server"), false);
        snapshot.insert(QStringLiteral("backup_state"), QStringLiteral("unknown"));
        applyHealth(snapshot);
        showPrivacySection();

        auto *checked = settingsItem(
            QStringLiteral("recoveryCenterChecked_deviceVerified"));
        QVERIFY(checked && checked->isVisible());
        const QString text = checked->property("text").toString();
        const QString prefix = QStringLiteral("Checked ");
        QVERIFY2(text.startsWith(prefix), qPrintable(text));
        const QString time = text.mid(prefix.size());
        QVERIFY2(QRegularExpression(QStringLiteral("^\\d{2}:\\d{2}$"))
                     .match(time).hasMatch(),
                 qPrintable(time));
        settings->setClockFormat(previous);
    }

    void settingsMockBackendShowsUnsupportedWithoutRowActions()
    {
        auto *health = m_controller->cryptoHealth();
        health->resetForNewGeneration();
        health->setSupported(false);
        m_controller->recoveryCenter()->setCredentialsUnavailable(false);
        showPrivacySection();

        auto *row = settingsItem(QStringLiteral("recoveryCenterRow_unsupported"));
        QVERIFY2(row && row->isVisible(),
                 "the mock backend did not show the unsupported row");
        QCOMPARE(visibleActionButtons(row), 0);
        QVERIFY(!m_controller->recoveryCenter()->refreshing());
        auto *refresh = settingsItem(QStringLiteral("recoveryCenterRefresh"));
        QVERIFY(refresh);
        QVERIFY(!refresh->isVisible());
        QVERIFY(!refresh->property("enabled").toBool());
    }

    void settingsNoIdentityUnverifiedOffersSetupGuidance()
    {
        resetControllerState();
        m_controller->cryptoBootstrap()->reset();
        showPrivacySection();
        exposeCryptoSettings();
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("device_cross_signed"), false);
        snapshot.insert(QStringLiteral("has_master"), false);
        snapshot.insert(QStringLiteral("has_self_signing"), false);
        snapshot.insert(QStringLiteral("has_user_signing"), false);
        snapshot.insert(QStringLiteral("own_identity_available"), false);
        snapshot.insert(QStringLiteral("own_identity_verified"), false);
        snapshot.insert(QStringLiteral("backup_exists_on_server"), false);
        snapshot.insert(QStringLiteral("backup_state"), QStringLiteral("unknown"));
        snapshot.insert(QStringLiteral("recovery_state"), QStringLiteral("enabled"));
        applyHealth(snapshot);
        showPrivacySection();
        exposeCryptoSettings();

        auto *verifyAction = settingsItem(
            QStringLiteral("recoveryCenterAction_deviceUnverified"));
        QVERIFY2(verifyAction && verifyAction->isVisible(),
                 "the recovery center did not show an action");
        QCOMPARE(verifyAction->property("text").toString(),
                 QStringLiteral("Set up cross-signing"));
        auto *explanation = settingsItem(
            QStringLiteral("recoveryCenterExplanation_deviceUnverified"));
        QVERIFY(explanation);
        QCOMPARE(explanation->property("text").toString(),
                 QStringLiteral("This account has no cross-signing identity, "
                                "so this session cannot be verified yet. "
                                "Verification needs one; set up cross-signing "
                                "first."));

        QSignalSpy verificationSpy(
            m_controller, &AppController::verificationStateChanged);
        clickItem(verifyAction);
        QTest::qWait(500);

        auto *screen = settingsScreen();
        auto *flick = settingsItem(QStringLiteral("settingsContentFlick"));
        QCOMPARE(screen->property("section").toString(),
                 QStringLiteral("privacy"));
        QCOMPARE(screen->property("searchRevealAnchor").toString(),
                 QStringLiteral("crossSigningSetupCard"));
        auto *card = settingsItem(QStringLiteral("crossSigningSetupCard"));
        QVERIFY(card && flick && card->isVisible());
        const qreal top = itemTopInViewport(card);
        QVERIFY2(top >= -1 && top < flick->height(),
                 qPrintable(QStringLiteral("cross-signing setup sits %1px into "
                                           "a %2px viewport")
                                .arg(top).arg(flick->height())));
        QCOMPARE(verificationSpy.count(), 0);
        QVERIFY(m_controller->verificationState().isEmpty());
        QVERIFY(!m_controller->verificationActive());
    }

    void settingsUnconfirmedUnverifiedOffersSetupGuidance()
    {
        resetControllerState();
        m_controller->cryptoBootstrap()->reset();
        showPrivacySection();
        exposeCryptoSettings();
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("device_cross_signed"), false);
        applyHealth(snapshot);
        showPrivacySection();
        exposeCryptoSettings();

        auto *verifyAction = settingsItem(
            QStringLiteral("recoveryCenterAction_deviceUnverified"));
        QVERIFY2(verifyAction && verifyAction->isVisible(),
                 "the recovery center did not show an action");
        QCOMPARE(verifyAction->property("text").toString(),
                 QStringLiteral("Finish cross-signing setup"));
        auto *explanation = settingsItem(
            QStringLiteral("recoveryCenterExplanation_deviceUnverified"));
        QVERIFY(explanation);
        QCOMPARE(explanation->property("text").toString(),
                 QStringLiteral("Cross-signing setup has not finished, so this "
                                "session cannot be verified yet. Finish the "
                                "cross-signing setup first."));

        QSignalSpy verificationSpy(
            m_controller, &AppController::verificationStateChanged);
        clickItem(verifyAction);
        QTest::qWait(500);

        auto *screen = settingsScreen();
        auto *flick = settingsItem(QStringLiteral("settingsContentFlick"));
        QCOMPARE(screen->property("section").toString(),
                 QStringLiteral("privacy"));
        QCOMPARE(screen->property("searchRevealAnchor").toString(),
                 QStringLiteral("crossSigningSetupCard"));
        auto *card = settingsItem(QStringLiteral("crossSigningSetupCard"));
        QVERIFY(card && flick && card->isVisible());
        const qreal top = itemTopInViewport(card);
        QVERIFY2(top >= -1 && top < flick->height(),
                 qPrintable(QStringLiteral("cross-signing setup sits %1px into "
                                           "a %2px viewport")
                                .arg(top).arg(flick->height())));
        QCOMPARE(verificationSpy.count(), 0);
        QVERIFY(m_controller->verificationState().isEmpty());
        QVERIFY(!m_controller->verificationActive());
    }

    void everyRowAndButtonHasAccessibleName()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("device_cross_signed"), false);
        snapshot.insert(QStringLiteral("backup_exists_on_server"), false);
        harness.apply(snapshot);
        harness.model.setCredentialsUnavailable(true);
        QCoreApplication::processEvents();

        int rows = 0;
        for (QQuickItem *row :
             named(harness.section, QStringLiteral("recoveryCenterRow_"))) {
            if (!row->isVisible())
                continue;
            ++rows;
            const QString name = accessibleName(row);
            QVERIFY2(!name.isEmpty(),
                     qPrintable(QStringLiteral("%1 has no Accessible.name")
                                    .arg(row->objectName())));
        }
        QVERIFY2(rows >= 3, qPrintable(QStringLiteral("only %1 rows").arg(rows)));

        QList<QQuickItem *> buttons =
            named(harness.section, QStringLiteral("recoveryCenterAction_"));
        buttons.append(harness.find(QStringLiteral("recoveryCenterRefresh")));
        int checked = 0;
        for (QQuickItem *button : buttons) {
            QVERIFY(button);
            if (!button->isVisible())
                continue;
            ++checked;
            const QString name = accessibleName(button);
            QVERIFY2(!name.isEmpty(),
                     qPrintable(QStringLiteral("%1 has no Accessible.name")
                                    .arg(button->objectName())));
        }
        QVERIFY2(checked >= 4, qPrintable(QStringLiteral("only %1 buttons").arg(checked)));
    }

    void keyboardTabReachesRefreshAndRowActionsInVisualOrder()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("device_cross_signed"), false);
        snapshot.insert(QStringLiteral("has_self_signing"), false);
        snapshot.insert(QStringLiteral("has_user_signing"), false);
        snapshot.insert(QStringLiteral("own_identity_available"), true);
        snapshot.insert(QStringLiteral("own_identity_verified"), false);
        snapshot.insert(QStringLiteral("backup_exists_on_server"), false);
        harness.apply(snapshot);
        harness.model.setCredentialsUnavailable(true);
        QCoreApplication::processEvents();
        harness.resetCounters();

        auto *focusBefore = harness.findScene(
            QStringLiteral("focusBeforeRecovery"));
        auto *refresh = harness.find(QStringLiteral("recoveryCenterRefresh"));
        QVERIFY(focusBefore && refresh);

        focusBefore->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(focusBefore->hasActiveFocus());
        QTest::keyClick(harness.window, Qt::Key_Tab);
        QCoreApplication::processEvents();
        QVERIFY2(refresh->hasActiveFocus(),
                 "Tab from before the section did not reach Check again");
        QTest::keyClick(harness.window, Qt::Key_Return);
        QCoreApplication::processEvents();
        QCOMPARE(harness.healthRefreshes, 1);
        QCOMPARE(harness.client.progressRequests, 1);
        QCOMPARE(harness.client.mutations(), 0);

        harness.deliverProgress(QStringLiteral("unknown"),
                                QStringLiteral("unknown"), 0, 0);
        QCoreApplication::processEvents();
        QTRY_VERIFY(!harness.model.refreshing());
        auto *firstAction = harness.find(
            QStringLiteral("recoveryCenterAction_deviceUnverified"));
        auto *secondAction = harness.find(
            QStringLiteral("recoveryCenterAction_backupAbsent"));
        QVERIFY(firstAction && secondAction);
        QTRY_VERIFY_WITH_TIMEOUT(
            sceneRect(firstAction).top() < sceneRect(secondAction).top(), 2000);

        const QList<QQuickItem *> actions =
            visibleActionsInVisualOrder(harness.section);
        QCOMPARE(actions.size(), 3);
        QCOMPARE(actionIssueId(actions.at(0)), QStringLiteral("deviceUnverified"));
        QCOMPARE(actionIssueId(actions.at(1)), QStringLiteral("backupAbsent"));
        QCOMPARE(actionIssueId(actions.at(2)),
                 QStringLiteral("credentialsUnavailable"));
        QVERIFY(sceneRect(refresh).top() < sceneRect(actions.at(0)).top());

        struct Target {
            const char *section;
            const char *anchor;
        };
        const Target targets[] = {
            { "sessions", "sessionsTrustCard" },
            { "sessions", "backupManagementCard" },
            { "privacy", "privacyStorageFactsCard" },
        };

        focusBefore->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(focusBefore->hasActiveFocus());
        QTest::keyClick(harness.window, Qt::Key_Tab);
        QCoreApplication::processEvents();
        QVERIFY2(refresh->hasActiveFocus(),
                 "the second Tab pass did not start on Check again");
        QSignalSpy navigated(harness.section,
                             SIGNAL(navigateRequested(QString, QString)));
        for (int i = 0; i < actions.size(); ++i) {
            QTest::keyClick(harness.window, Qt::Key_Tab);
            QCoreApplication::processEvents();
            QVERIFY2(actions.at(i)->hasActiveFocus(),
                     qPrintable(QStringLiteral("Tab did not reach %1")
                                    .arg(actions.at(i)->objectName())));
            QTest::keyClick(harness.window, Qt::Key_Return);
            QCoreApplication::processEvents();
            QCOMPARE(navigated.count(), i + 1);
            const QList<QVariant> args = navigated.at(i);
            QCOMPARE(args.at(0).toString(), QString::fromLatin1(targets[i].section));
            QCOMPARE(args.at(1).toString(), QString::fromLatin1(targets[i].anchor));
        }
        QCOMPARE(harness.client.mutations(), 0);
    }

    void rtlMirrorsTheRowLayout()
    {
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("device_cross_signed"), false);
        snapshot.insert(QStringLiteral("backup_exists_on_server"), false);
        snapshot.insert(QStringLiteral("backup_state"), QStringLiteral("unknown"));

        SectionHarness ltr;
        QVERIFY2(ltr.section, qPrintable(ltr.loadError));
        ltr.apply(snapshot);

        SectionHarness rtl(60000, nullptr, true);
        QVERIFY2(rtl.section, qPrintable(rtl.loadError));
        rtl.apply(snapshot);

        QQmlProperty mirror(rtl.section,
                            QStringLiteral("LayoutMirroring.enabled"),
                            qmlContext(rtl.section));
        QVERIFY(mirror.isValid());
        QCOMPARE(mirror.read().toBool(), true);

        auto *ltrRow = ltr.find(QStringLiteral("recoveryCenterRow_deviceUnverified"));
        auto *ltrLabel = ltr.find(
            QStringLiteral("recoveryCenterLabel_deviceUnverified"));
        auto *ltrAction = ltr.find(
            QStringLiteral("recoveryCenterAction_deviceUnverified"));
        auto *rtlRow = rtl.find(QStringLiteral("recoveryCenterRow_deviceUnverified"));
        auto *rtlLabel = rtl.find(
            QStringLiteral("recoveryCenterLabel_deviceUnverified"));
        auto *rtlAction = rtl.find(
            QStringLiteral("recoveryCenterAction_deviceUnverified"));
        QVERIFY(ltrRow && ltrLabel && ltrAction);
        QVERIFY(rtlRow && rtlLabel && rtlAction);

        const qreal ltrRowCenter = sceneRect(ltrRow).center().x();
        const qreal rtlRowCenter = sceneRect(rtlRow).center().x();
        QVERIFY2(sceneCenterX(ltrAction) > sceneCenterX(ltrLabel),
                 "the action is not trailing in a left-to-right layout");
        QVERIFY2(sceneCenterX(ltrAction) > ltrRowCenter,
                 "the action is not on the trailing half in LTR");
        QVERIFY2(sceneCenterX(rtlAction) < sceneCenterX(rtlLabel),
                 "the action did not move to the leading side in RTL");
        QVERIFY2(sceneCenterX(rtlAction) < rtlRowCenter,
                 "the action is not on the leading half in RTL");
    }

    void severityIndicatorIsNotColourOnly()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        QVariantMap snapshot = readySnapshot();
        snapshot.insert(QStringLiteral("device_cross_signed"), false);
        snapshot.insert(QStringLiteral("backup_exists_on_server"), true);
        snapshot.insert(QStringLiteral("backup_state"), QStringLiteral("enabled"));
        harness.apply(snapshot);
        harness.resetCounters();
        harness.click(QStringLiteral("recoveryCenterRefresh"));
        QCoreApplication::processEvents();
        harness.deliverProgress(QStringLiteral("enabled"),
                                QStringLiteral("done"), 10, 10);
        QTRY_VERIFY(!harness.model.refreshing());

        auto *warning = harness.find(
            QStringLiteral("recoveryCenterIndicator_deviceUnverified"));
        auto *info = harness.find(
            QStringLiteral("recoveryCenterIndicator_backupUsable"));
        QVERIFY(warning && warning->isVisible());
        QVERIFY(info && info->isVisible());

        const QString warningLabel =
            warning->property("label").toString().trimmed();
        const QString infoLabel = info->property("label").toString().trimmed();
        QCOMPARE(warningLabel, QStringLiteral("Known"));
        QCOMPARE(warningLabel, infoLabel);
        QCOMPARE(warning->property("tone").toString(), QStringLiteral("warning"));
        QCOMPARE(info->property("tone").toString(), QStringLiteral("neutral"));
        QVERIFY2(!warning->property("iconName").toString().trimmed().isEmpty(),
                 "the warning chip relies on colour alone");
        QVERIFY(info->property("iconName").toString().trimmed().isEmpty());
    }

    void longExplanationWrapsInsideTheCardAtNarrowWidthAndLargeText()
    {
        const QString explanation = longExplanation();
        QVERIFY(explanation.size() >= 300);
        LongTextModel model(explanation);
        SectionHarness harness(60000, &model, false, 1.5);
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        harness.window->resize(360, 1200);
        QCoreApplication::processEvents();

        auto *row = harness.find(QStringLiteral("recoveryCenterRow_longText"));
        auto *explanationItem =
            harness.find(QStringLiteral("recoveryCenterExplanation_longText"));
        QVERIFY(row && explanationItem);
        QTRY_VERIFY_WITH_TIMEOUT(
            explanationItem->property("lineCount").toInt() > 1, 2000);
        QCOMPARE(explanationItem->property("text").toString(), explanation);

        auto *readiness = harness.find(QStringLiteral("recoveryReadinessGroup"));
        QVERIFY(readiness && readiness->isVisible());
        auto *guide = harness.find(QStringLiteral("recoveryReadinessGuide"));
        QVERIFY(guide && guide->isVisible());

        QTRY_VERIFY_WITH_TIMEOUT(
            recoveryCardContainmentError(harness, QStringLiteral("longText"))
                .isEmpty(),
            2000);
        const QString error =
            recoveryCardContainmentError(harness, QStringLiteral("longText"));
        QVERIFY2(error.isEmpty(), qPrintable(error));
    }

    void longExplanationReflowsAfterTheTextScaleChanges()
    {
        const QString explanation = longExplanation();
        QVERIFY(explanation.size() >= 300);
        LongTextModel model(explanation);
        SectionHarness harness(60000, &model);
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        harness.window->resize(360, 1200);
        QCoreApplication::processEvents();

        auto *explanationItem =
            harness.find(QStringLiteral("recoveryCenterExplanation_longText"));
        QVERIFY(explanationItem);
        QCOMPARE(qmlValue(harness.window, QStringLiteral("AppTheme.textScale"))
                     .toReal(),
                 1.0);
        const int fontBefore =
            explanationItem->property("font").value<QFont>().pixelSize();
        QVERIFY(fontBefore > 0);

        setTextScale(harness.window, 1.5);
        QTRY_VERIFY_WITH_TIMEOUT(
            qFuzzyCompare(qmlValue(harness.window,
                                   QStringLiteral("AppTheme.textScale"))
                              .toReal(),
                          1.5),
            2000);
        auto *scaledItem =
            harness.find(QStringLiteral("recoveryCenterExplanation_longText"));
        QVERIFY(scaledItem);
        QTRY_VERIFY_WITH_TIMEOUT(
            scaledItem->property("font").value<QFont>().pixelSize() > fontBefore,
            2000);
        QCOMPARE(scaledItem->property("font").value<QFont>().pixelSize(),
                 qmlValue(harness.window,
                          QStringLiteral("AppTheme.settingsHintSize"))
                     .toInt());
        QCOMPARE(scaledItem->property("text").toString(), explanation);

        QTRY_VERIFY_WITH_TIMEOUT(
            scaledItem->property("lineCount").toInt() > 1, 2000);
        QTRY_VERIFY_WITH_TIMEOUT(
            recoveryCardContainmentError(harness, QStringLiteral("longText"))
                .isEmpty(),
            2000);
        const QString error =
            recoveryCardContainmentError(harness, QStringLiteral("longText"));
        QVERIFY2(error.isEmpty(), qPrintable(error));
    }

    void buttonsGrowNaturallyAndElideOnlyWhenCapped()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(QByteArray(kControlScene), QUrl());
        std::unique_ptr<QObject> owner(component.create());
        QVERIFY2(owner, qPrintable(component.errorString()));
        auto *window = qobject_cast<QQuickWindow *>(owner.get());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));

        auto *button = findItem(window->contentItem(),
                                QStringLiteral("naturalButton"));
        auto *chip = findItem(window->contentItem(),
                              QStringLiteral("naturalChip"));
        QVERIFY(button && chip);
        auto *buttonLabel = button->findChild<QQuickItem *>(
            QStringLiteral("buttonLabel"));
        auto *chipLabel = chip->findChild<QQuickItem *>(
            QStringLiteral("chipLabel"));
        QVERIFY(buttonLabel && chipLabel);

        const qreal buttonWidth = button->width();
        const qreal chipWidth = chip->width();
        QVERIFY(buttonWidth > 0);
        QVERIFY(chipWidth > 0);
        QVERIFY(!buttonLabel->property("truncated").toBool());
        QVERIFY(!chipLabel->property("truncated").toBool());

        const QString longButton =
            QStringLiteral("Check the recovery state once more for this session");
        const QString longChip =
            QStringLiteral("Known from this session and its key backup history");
        button->setProperty("text", longButton);
        chip->setProperty("label", longChip);
        QCoreApplication::processEvents();
        QTRY_VERIFY(button->width() > buttonWidth);
        QTRY_VERIFY(chip->width() > chipWidth);
        QVERIFY(!buttonLabel->property("truncated").toBool());
        QVERIFY(!chipLabel->property("truncated").toBool());
        const qreal textButtonWidth = button->width();
        const qreal textChipWidth = chip->width();

        setTextScale(window, 1.5);
        QTRY_VERIFY(button->width() > textButtonWidth);
        QTRY_VERIFY(chip->width() > textChipWidth);
        QVERIFY(!buttonLabel->property("truncated").toBool());
        QVERIFY(!chipLabel->property("truncated").toBool());
        QCOMPARE(accessibleName(button), longButton);
        QCOMPARE(accessibleName(chip), longChip);

        button->setProperty("width", 100.0);
        chip->setProperty("width", 100.0);
        QCoreApplication::processEvents();
        QTRY_VERIFY(buttonLabel->width() < buttonLabel->implicitWidth());
        QTRY_VERIFY(chipLabel->width() < chipLabel->implicitWidth());
        QVERIFY2(buttonLabel->property("truncated").toBool(),
                 qPrintable(QStringLiteral("button w=%1 label w=%2 implicit=%3 "
                                           "content=%4 elide=%5")
                                .arg(button->width())
                                .arg(buttonLabel->width())
                                .arg(buttonLabel->implicitWidth())
                                .arg(buttonLabel->property("contentWidth").toReal())
                                .arg(buttonLabel->property("elide").toInt())));
        QVERIFY2(chipLabel->property("truncated").toBool(),
                 qPrintable(QStringLiteral("chip w=%1 label w=%2 implicit=%3 "
                                           "content=%4 elide=%5")
                                .arg(chip->width())
                                .arg(chipLabel->width())
                                .arg(chipLabel->implicitWidth())
                                .arg(chipLabel->property("contentWidth").toReal())
                                .arg(chipLabel->property("elide").toInt())));
        QVERIFY(sceneRect(button).adjusted(-1, -1, 1, 1)
                    .contains(sceneRect(buttonLabel)));
        QVERIFY(sceneRect(chip).adjusted(-1, -1, 1, 1)
                    .contains(sceneRect(chipLabel)));
        QCOMPARE(accessibleName(button), longButton);
        QCOMPARE(accessibleName(chip), longChip);
    }

    void longControlAndTitleTranslationsStayInsideTheCard()
    {
        const QString refreshText = QStringLiteral(
            "Check the recovery state once more for this session");
        const QString actionText = QStringLiteral(
            "Verify this session with another verified device");
        const QString chipText = QStringLiteral(
            "Known from this session and its key backup history");

        LongControlTranslator translator;
        QCoreApplication::installTranslator(&translator);
        const auto removeTranslator = qScopeGuard(
            [&translator] { QCoreApplication::removeTranslator(&translator); });

        const QString explanation = longExplanation();
        LongTextModel model(
            explanation,
            QStringLiteral("This session still needs verification from another device"),
            QStringLiteral("warning"), QStringLiteral("known"),
            QStringLiteral("openVerification"));
        SectionHarness harness(60000, &model, false, 1.5);
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        harness.window->resize(360, 1200);
        QCoreApplication::processEvents();

        auto *heading = harness.find(QStringLiteral("recoveryCenterHeading"));
        auto *refresh = harness.find(QStringLiteral("recoveryCenterRefresh"));
        auto *rowLabel = harness.find(
            QStringLiteral("recoveryCenterLabel_longText"));
        auto *chip = harness.find(
            QStringLiteral("recoveryCenterIndicator_longText"));
        auto *action = harness.find(
            QStringLiteral("recoveryCenterAction_longText"));
        auto *checked = harness.find(
            QStringLiteral("recoveryCenterChecked_longText"));
        QVERIFY(heading && refresh && rowLabel && chip && action && checked);

        QVERIFY(heading->property("text").toString().contains(
            QStringLiteral("encrypted")));
        QCOMPARE(refresh->property("text").toString(), refreshText);
        QCOMPARE(rowLabel->property("text").toString(),
                 QStringLiteral("This session still needs verification from "
                                "another device"));
        QCOMPARE(chip->property("label").toString(), chipText);
        QCOMPARE(action->property("text").toString(), actionText);

        QTRY_VERIFY_WITH_TIMEOUT(
            recoveryCardContainmentError(harness, QStringLiteral("longText"))
                .isEmpty(),
            2000);
        const QString initialContainment =
            recoveryCardContainmentError(harness, QStringLiteral("longText"));
        QVERIFY2(initialContainment.isEmpty(), qPrintable(initialContainment));
        auto *chipLabel = chip->findChild<QQuickItem *>(
            QStringLiteral("chipLabel"));
        auto *refreshLabel = refresh->findChild<QQuickItem *>(
            QStringLiteral("buttonLabel"));
        auto *actionLabel = action->findChild<QQuickItem *>(
            QStringLiteral("buttonLabel"));
        QVERIFY(chipLabel && refreshLabel && actionLabel);

        QVERIFY(refreshLabel->implicitWidth() > refresh->width());
        QVERIFY(actionLabel->implicitWidth() > action->width());
        QVERIFY(chipLabel->implicitWidth() > chip->width());
        QVERIFY(refreshLabel->width() < refreshLabel->implicitWidth());
        QVERIFY(actionLabel->width() < actionLabel->implicitWidth());
        QVERIFY(chipLabel->width() < chipLabel->implicitWidth());
        QVERIFY2(refreshLabel->property("truncated").toBool(),
                 qPrintable(QStringLiteral("refresh w=%1 label w=%2 implicit=%3 "
                                           "content=%4 elide=%5")
                                .arg(refresh->width())
                                .arg(refreshLabel->width())
                                .arg(refreshLabel->implicitWidth())
                                .arg(refreshLabel->property("contentWidth").toReal())
                                .arg(refreshLabel->property("elide").toInt())));
        QVERIFY2(actionLabel->property("truncated").toBool(),
                 qPrintable(QStringLiteral("action w=%1 label w=%2 implicit=%3 "
                                           "content=%4 elide=%5")
                                .arg(action->width())
                                .arg(actionLabel->width())
                                .arg(actionLabel->implicitWidth())
                                .arg(actionLabel->property("contentWidth").toReal())
                                .arg(actionLabel->property("elide").toInt())));
        QVERIFY2(chipLabel->property("truncated").toBool(),
                 qPrintable(QStringLiteral("chip w=%1 label w=%2 implicit=%3 "
                                           "content=%4 elide=%5")
                                .arg(chip->width())
                                .arg(chipLabel->width())
                                .arg(chipLabel->implicitWidth())
                                .arg(chipLabel->property("contentWidth").toReal())
                                .arg(chipLabel->property("elide").toInt())));

        QCOMPARE(accessibleName(action), actionText);
        QCOMPARE(accessibleName(chip), chipText);
        QVERIFY(!accessibleName(refresh).isEmpty());

        QVERIFY(textFits(heading));
        QVERIFY(textFits(rowLabel));
        QVERIFY(textFits(chipLabel));
        QVERIFY(textFits(refreshLabel));
        QVERIFY(textFits(actionLabel));
        QVERIFY(sceneRect(chip).adjusted(-1, -1, 1, 1)
                    .contains(sceneRect(chipLabel)));
        QVERIFY(sceneRect(refresh).adjusted(-1, -1, 1, 1)
                    .contains(sceneRect(refreshLabel)));
        QVERIFY(sceneRect(action).adjusted(-1, -1, 1, 1)
                    .contains(sceneRect(actionLabel)));

        QVERIFY2(sceneRect(refresh).top() >= sceneRect(heading).bottom() - 1,
                 "the refresh button did not stack below the heading");
        QVERIFY2(sceneRect(chip).top() >= sceneRect(rowLabel).bottom() - 1,
                 "the status chip did not stack below the row title");
        QVERIFY2(sceneRect(action).top() >= sceneRect(checked).bottom() - 1,
                 "the action did not stack below the checked time");

        auto *guide = harness.find(QStringLiteral("recoveryReadinessGuide"));
        QVERIFY(guide && guide->isVisible());
        QVERIFY(guide->property("text").toString().contains(
            QStringLiteral("another device")));
        auto *guideLabel = guide->findChild<QQuickItem *>(
            QStringLiteral("buttonLabel"));
        const auto guideAccessibleName = [guide] {
            return QQmlProperty::read(guide, QStringLiteral("Accessible.name"),
                                      qmlContext(guide)).toString();
        };
        QVERIFY(guideLabel);
        QTRY_VERIFY(guideLabel->property("truncated").toBool());
        QCOMPARE(guideAccessibleName(), guide->property("text").toString());
        QVERIFY(sceneRect(guide).adjusted(-1, -1, 1, 1)
                    .contains(sceneRect(guideLabel)));

        harness.click(QStringLiteral("recoveryReadinessGuide"));
        QCoreApplication::processEvents();
        QCOMPARE(guide->property("text").toString(),
                 QStringLiteral("Hide recovery test instructions ").repeated(12));
        guideLabel = guide->findChild<QQuickItem *>(
            QStringLiteral("buttonLabel"));
        QVERIFY(guideLabel);
        QTRY_VERIFY(guideLabel->property("truncated").toBool());
        QCOMPARE(guideAccessibleName(), guide->property("text").toString());
        QVERIFY(sceneRect(guide).adjusted(-1, -1, 1, 1)
                    .contains(sceneRect(guideLabel)));
        harness.window->resize(800, 1400);
        QCoreApplication::processEvents();
        QTRY_VERIFY_WITH_TIMEOUT(
            recoveryCardContainmentError(harness, QStringLiteral("longText"))
                .isEmpty(),
            2000);
        QVERIFY2(sceneCenterX(refresh) > sceneCenterX(heading),
                 "the heading and refresh button did not use two columns");
        QVERIFY2(sceneCenterX(chip) > sceneCenterX(rowLabel),
                 "the row title and chip did not use two columns");
        QVERIFY2(sceneCenterX(action) > sceneCenterX(checked),
                 "the checked time and action did not use two columns");
        QVERIFY(heading->width() > 0);
        QVERIFY(rowLabel->width() > 0);
        QVERIFY(checked->width() > 0);
        QVERIFY(sceneRect(refresh).width() < harness.section->width());
        QVERIFY(sceneRect(chip).width() < harness.section->width());
        QVERIFY(sceneRect(action).width() < harness.section->width());
        QVERIFY(textFits(heading));
        QVERIFY(textFits(rowLabel));
        QVERIFY(textFits(chipLabel));
        QVERIFY(textFits(refreshLabel));
        QVERIFY(textFits(actionLabel));

        QCoreApplication::removeTranslator(&translator);
        VeryLongControlTranslator veryLongTranslator;
        QCoreApplication::installTranslator(&veryLongTranslator);
        const auto removeVeryLong = qScopeGuard(
            [&veryLongTranslator] {
                QCoreApplication::removeTranslator(&veryLongTranslator);
            });
        LongTextModel veryLongModel(
            explanation,
            QStringLiteral("This session still needs verification from another device"),
            QStringLiteral("warning"), QStringLiteral("known"),
            QStringLiteral("openVerification"));
        SectionHarness veryLong(60000, &veryLongModel, false, 1.5);
        QVERIFY2(veryLong.section, qPrintable(veryLong.loadError));
        veryLong.window->resize(800, 1600);
        QCoreApplication::processEvents();

        auto *veryLongHeading = veryLong.find(
            QStringLiteral("recoveryCenterHeading"));
        auto *veryLongRefresh = veryLong.find(
            QStringLiteral("recoveryCenterRefresh"));
        auto *veryLongRowLabel = veryLong.find(
            QStringLiteral("recoveryCenterLabel_longText"));
        auto *veryLongChip = veryLong.find(
            QStringLiteral("recoveryCenterIndicator_longText"));
        auto *veryLongAction = veryLong.find(
            QStringLiteral("recoveryCenterAction_longText"));
        auto *veryLongChecked = veryLong.find(
            QStringLiteral("recoveryCenterChecked_longText"));
        QVERIFY(veryLongHeading && veryLongRefresh && veryLongRowLabel
                && veryLongChip && veryLongAction && veryLongChecked);

        QTRY_VERIFY_WITH_TIMEOUT(
            recoveryCardContainmentError(veryLong,
                                         QStringLiteral("longText"))
                .isEmpty(),
            2000);
        auto *veryLongChipLabel = veryLongChip->findChild<QQuickItem *>(
            QStringLiteral("chipLabel"));
        auto *veryLongRefreshLabel = veryLongRefresh->findChild<QQuickItem *>(
            QStringLiteral("buttonLabel"));
        auto *veryLongActionLabel = veryLongAction->findChild<QQuickItem *>(
            QStringLiteral("buttonLabel"));
        QVERIFY(veryLongChipLabel && veryLongRefreshLabel
                && veryLongActionLabel);
        QVERIFY(veryLongRefreshLabel->implicitWidth()
                > veryLongRefresh->width());
        QVERIFY(veryLongActionLabel->implicitWidth()
                > veryLongAction->width());
        QVERIFY(veryLongChipLabel->implicitWidth() > veryLongChip->width());
        QVERIFY(veryLongRefreshLabel->property("truncated").toBool());
        QVERIFY(veryLongActionLabel->property("truncated").toBool());
        QVERIFY(veryLongChipLabel->property("truncated").toBool());
        QVERIFY(!veryLongHeading->property("truncated").toBool());
        QVERIFY(!veryLongRowLabel->property("truncated").toBool());
        QVERIFY(!veryLongChecked->property("truncated").toBool());
        QVERIFY(veryLongHeading->width() > 0);
        QVERIFY(veryLongRowLabel->width() > 0);
        QVERIFY(veryLongChecked->width() > 0);
        QVERIFY2(sceneRect(veryLongRefresh).top()
                     >= sceneRect(veryLongHeading).bottom() - 1,
                 "an over-wide refresh control did not stack");
        QVERIFY2(sceneRect(veryLongChip).top()
                     >= sceneRect(veryLongRowLabel).bottom() - 1,
                 "an over-wide chip did not stack");
        QVERIFY2(sceneRect(veryLongAction).top()
                     >= sceneRect(veryLongChecked).bottom() - 1,
                 "an over-wide action did not stack");
        const QString expandedContainment =
            recoveryCardContainmentError(harness, QStringLiteral("longText"));
        QVERIFY2(expandedContainment.isEmpty(),
                 qPrintable(expandedContainment));
    }

    void settingsKeepsOneRecoveryKeyEntryAndTheCenterAddsNone()
    {
        showPrivacySection();
        auto *screen = settingsScreen();
        QCOMPARE(screen->property("section").toString(),
                 QStringLiteral("privacy"));
        const auto entries =
            named(m_settingsWindow->contentItem(),
                  QStringLiteral("recoveryEntry"));
        int exact = 0;
        for (QQuickItem *item : entries) {
            if (item->objectName() == QStringLiteral("recoveryEntry"))
                ++exact;
        }
        QCOMPARE(exact, 1);

        auto *section = settingsItem(QStringLiteral("recoveryCenterSection"));
        QVERIFY(section);
        const auto children = section->findChildren<QQuickItem *>();
        for (QQuickItem *child : children) {
            QVERIFY2(!QString::fromLatin1(child->metaObject()->className())
                          .contains(QStringLiteral("RecoveryKeyEntry")),
                     "the recovery center embedded a second recovery-key entry");
        }
    }

    void readinessGroupRendersEveryObservedState()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        harness.apply(readySnapshot());
        QVERIFY(deliverDeviceList(
            harness.model, true,
            { deviceEntry(QStringLiteral("LIGHTDEV1"), true, true) }));
        harness.click(QStringLiteral("recoveryCenterRefresh"));
        harness.deliverProgress(QStringLiteral("enabled"),
                                QStringLiteral("uploading"), 3, 10);
        QCoreApplication::processEvents();

        auto *group = harness.find(QStringLiteral("recoveryReadinessGroup"));
        QVERIFY(group && group->isVisible());

        auto *session = harness.find(
            QStringLiteral("recoveryReadinessValue_sessionVerified"));
        QVERIFY(session && session->isVisible());
        QCOMPARE(session->property("text").toString(), QStringLiteral("Yes"));
        auto *sessionChecked = harness.find(
            QStringLiteral("recoveryReadinessObserved_sessionVerified"));
        QVERIFY(sessionChecked && sessionChecked->isVisible());
        QVERIFY2(sessionChecked->property("text").toString()
                     .startsWith(QStringLiteral("Checked ")),
                 qPrintable(sessionChecked->property("text").toString()));

        auto *backupExists = harness.find(
            QStringLiteral("recoveryReadinessValue_backupExists"));
        QVERIFY(backupExists && backupExists->isVisible());
        QCOMPARE(backupExists->property("text").toString(),
                 QStringLiteral("Yes"));
        auto *backupUsable = harness.find(
            QStringLiteral("recoveryReadinessValue_backupUsable"));
        QVERIFY(backupUsable && backupUsable->isVisible());
        QCOMPARE(backupUsable->property("text").toString(),
                 QStringLiteral("Yes"));

        auto *upload = harness.find(
            QStringLiteral("recoveryReadinessValue_upload"));
        QVERIFY(upload && upload->isVisible());
        QCOMPARE(upload->property("text").toString(),
                 QStringLiteral("3 of 10 keys"));
        auto *uploadChecked = harness.find(
            QStringLiteral("recoveryReadinessObserved_upload"));
        QVERIFY(uploadChecked && uploadChecked->isVisible());

        auto *other = harness.find(
            QStringLiteral("recoveryReadinessValue_otherVerifiedDevice"));
        QVERIFY(other && other->isVisible());
        QCOMPARE(other->property("text").toString(), QStringLiteral("No"));

        QVERIFY(deliverDeviceList(
            harness.model, true,
            { deviceEntry(QStringLiteral("LIGHTDEV1"), true, true),
              deviceEntry(QStringLiteral("OTHERDEV"), false, true) }));
        QCoreApplication::processEvents();
        QCOMPARE(other->property("text").toString(), QStringLiteral("Yes"));

        QVERIFY(deliverDeviceList(harness.model, false, {}));
        QCoreApplication::processEvents();
        QCOMPARE(other->property("text").toString(),
                 QStringLiteral("Unknown"));

        harness.click(QStringLiteral("recoveryCenterRefresh"));
        harness.deliverProgress(QStringLiteral("enabled"),
                                QStringLiteral("done"), 0, 0, true);
        QCoreApplication::processEvents();
        QCOMPARE(upload->property("text").toString(),
                 QStringLiteral("Nothing to back up"));
        QVERIFY(uploadChecked->isVisible());

        harness.click(QStringLiteral("recoveryCenterRefresh"));
        harness.deliverProgress(QStringLiteral("enabled"),
                                QStringLiteral("done"), 0, 0, false);
        QCoreApplication::processEvents();
        QCOMPARE(upload->property("text").toString(),
                 QStringLiteral("Unknown"));
        QVERIFY(uploadChecked->isVisible());
        harness.click(QStringLiteral("recoveryCenterRefresh"));
        QCoreApplication::processEvents();
        QCOMPARE(upload->property("text").toString(),
                 QStringLiteral("Unknown"));
        QVERIFY(!uploadChecked->isVisible());

        QCOMPARE(harness.client.mutations(), 0);
        QVERIFY(harness.client.backupActionNames.isEmpty());
    }

    void readinessShowsPendingAndTimedOutUploadAsUnknown()
    {
        SectionHarness harness(20);
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        harness.apply(readySnapshot());
        QCoreApplication::processEvents();

        auto *upload = harness.find(
            QStringLiteral("recoveryReadinessValue_upload"));
        auto *checked = harness.find(
            QStringLiteral("recoveryReadinessObserved_upload"));
        QVERIFY(upload && checked);

        harness.click(QStringLiteral("recoveryCenterRefresh"));
        harness.deliverProgress(QStringLiteral("enabled"),
                                QStringLiteral("uploading"), 3, 10, true);
        QCoreApplication::processEvents();
        QCOMPARE(upload->property("text").toString(),
                 QStringLiteral("3 of 10 keys"));
        QVERIFY(checked->isVisible());

        harness.click(QStringLiteral("recoveryCenterRefresh"));
        QCoreApplication::processEvents();
        QCOMPARE(upload->property("text").toString(),
                 QStringLiteral("Unknown"));
        QVERIFY(!checked->isVisible());

        QTRY_VERIFY_WITH_TIMEOUT(!harness.model.refreshing(), 1000);
        QCOMPARE(upload->property("text").toString(),
                 QStringLiteral("Unknown"));
        QVERIFY(!checked->isVisible());

        harness.deliverProgress(QStringLiteral("enabled"),
                                QStringLiteral("done"), 7, 10, true);
        QCoreApplication::processEvents();
        QCOMPARE(upload->property("text").toString(),
                 QStringLiteral("7 of 10 keys"));
        QVERIFY(checked->isVisible());

        QCOMPARE(harness.client.mutations(), 0);
        QVERIFY(harness.client.backupActionNames.isEmpty());
    }

    void readinessBackupRowsKeepExistenceAndUsabilityApart()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        auto *exists = harness.find(
            QStringLiteral("recoveryReadinessValue_backupExists"));
        auto *usable = harness.find(
            QStringLiteral("recoveryReadinessValue_backupUsable"));
        QVERIFY(exists && usable);

        harness.apply(readySnapshot());
        QCoreApplication::processEvents();
        QCOMPARE(exists->property("text").toString(), QStringLiteral("Yes"));
        QCOMPARE(usable->property("text").toString(), QStringLiteral("Yes"));

        QVariantMap unusable = readySnapshot();
        unusable.insert(QStringLiteral("backup_state"),
                        QStringLiteral("unknown"));
        harness.apply(unusable);
        QCoreApplication::processEvents();
        QCOMPARE(exists->property("text").toString(), QStringLiteral("Yes"));
        QCOMPARE(usable->property("text").toString(), QStringLiteral("No"));

        QVariantMap absent = readySnapshot();
        absent.insert(QStringLiteral("backup_exists_on_server"), false);
        absent.insert(QStringLiteral("backup_state"),
                      QStringLiteral("unknown"));
        harness.apply(absent);
        QCoreApplication::processEvents();
        QCOMPARE(exists->property("text").toString(), QStringLiteral("No"));
        QCOMPARE(usable->property("text").toString(), QStringLiteral("No"));

        QVariantMap unknown = readySnapshot();
        unknown.remove(QStringLiteral("backup_exists_on_server"));
        harness.apply(unknown);
        QCoreApplication::processEvents();
        QCOMPARE(exists->property("text").toString(),
                 QStringLiteral("Unknown"));
        QCOMPARE(usable->property("text").toString(),
                 QStringLiteral("Unknown"));

        QCOMPARE(harness.client.mutations(), 0);
        QVERIFY(harness.client.backupActionNames.isEmpty());
    }

    void readinessGroupIsNotShownForAStaleAccountSnapshot()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        harness.model.setAccountUserId(QStringLiteral("alice:example.org"));
        harness.apply(readySnapshot());
        auto *group = harness.find(QStringLiteral("recoveryReadinessGroup"));
        QVERIFY(group && group->isVisible());

        harness.model.setAccountUserId(QStringLiteral("bob:example.org"));
        QCoreApplication::processEvents();
        QTest::qWait(10);
        QVERIFY(!group->isVisible());
    }

    void readinessTextNeverPresentsARestore()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        harness.apply(readySnapshot());
        harness.click(QStringLiteral("recoveryCenterRefresh"));
        harness.deliverProgress(QStringLiteral("enabled"),
                                QStringLiteral("done"), 10, 10);
        auto *guide = harness.find(QStringLiteral("recoveryReadinessGuide"));
        QVERIFY(guide);
        harness.click(QStringLiteral("recoveryReadinessGuide"));
        QCoreApplication::processEvents();

        const QRegularExpression forbidden(
            QStringLiteral("restor(ed|e complete)|all safe|fully backed"),
            QRegularExpression::CaseInsensitiveOption);
        const QStringList texts = visibleTexts(harness.section);
        QVERIFY(texts.size() >= 5);
        for (const QString &text : texts) {
            QVERIFY2(!forbidden.match(text).hasMatch(),
                     qPrintable(QStringLiteral("forbidden wording: %1")
                                    .arg(text)));
        }
    }

    void readinessGuideExpandsWithKeyboard()
    {
        SectionHarness harness;
        QVERIFY2(harness.section, qPrintable(harness.loadError));
        harness.apply(readySnapshot());
        QCoreApplication::processEvents();

        auto *guide = harness.find(QStringLiteral("recoveryReadinessGuide"));
        QVERIFY(guide && guide->isVisible());
        QVERIFY(!accessibleName(guide).isEmpty());
        auto *body = harness.find(QStringLiteral("recoveryReadinessGuideText"));
        QVERIFY(body);
        QVERIFY(!body->isVisible());

        guide->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(guide->hasActiveFocus());
        QTest::keyClick(harness.window, Qt::Key_Return);
        QCoreApplication::processEvents();
        QVERIFY(body->isVisible());
        const QString text = body->property("text").toString();
        QVERIFY2(text.contains(QStringLiteral("has not tested a restore")),
                 qPrintable(text));
        QVERIFY2(text.contains(QStringLiteral("separate device")),
                 qPrintable(text));
        QVERIFY2(text.contains(QStringLiteral("recovery key")),
                 qPrintable(text));

        QTest::keyClick(harness.window, Qt::Key_Return);
        QCoreApplication::processEvents();
        QVERIFY(!body->isVisible());
        QCOMPARE(harness.client.mutations(), 0);
        QVERIFY(harness.client.backupActionNames.isEmpty());
    }
};

QTEST_MAIN(RecoveryCenterQmlTest)
#include "RecoveryCenterQmlTest.moc"
