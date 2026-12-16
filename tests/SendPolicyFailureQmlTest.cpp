// A local trust-policy send refusal must say which policy refused it and offer
// the recovery flow it needs. Opening that flow never resends the message, and
// an account switch leaves the captured failure with no action.

#include "app/AppController.h"
#include "matrix/MockMatrixClient.h"
#include "models/TimelineModel.h"
#include "storage/InMemorySecretStore.h"
#include "support/SettledClick.h"

#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQmlProperty>
#include <QPointer>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

namespace {

constexpr int kTimeoutMs = 5000;
const QString kRoom = QStringLiteral("!room:mock.local");
const QString kOwnAccount = QStringLiteral("@me:mock.local");
const QString kOtherAccount = QStringLiteral("@other:mock.local");

std::unique_ptr<SecretStore> memoryKeyring(QObject *parent)
{
    return std::make_unique<InMemorySecretStore>(parent);
}

bool seedAccounts(AppController &app)
{
    for (const QString &user : { kOwnAccount, kOtherAccount }) {
        if (!app.settings()->saveSession(QStringLiteral("https://mock.local"),
                                         user, QStringLiteral("TESTDEVICE"), {}))
            return false;
    }
    app.accounts()->setActiveUser(kOwnAccount);
    return app.accounts()->activeUserId() == kOwnAccount
        && app.accounts()->hasAccount(kOtherAccount);
}

class CountingClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;

    int retried = 0;

    void retryFailedSend(const QString &, const QString &) override
    {
        ++retried;
    }
};

class CancelCountingClient : public MockMatrixClient
{
public:
    using MockMatrixClient::MockMatrixClient;

    QStringList cancelledRooms;
    QStringList cancelledTransactions;

    bool supportsCancelSend() const override { return true; }

    void cancelSend(const QString &roomId, const QString &transactionId) override
    {
        cancelledRooms.append(roomId);
        cancelledTransactions.append(transactionId);
    }
};

struct Harness {
    QStringList warnings;
    std::unique_ptr<QQmlApplicationEngine> engine;
    std::unique_ptr<QQuickWindow> window;
    std::unique_ptr<QObject> view;
    QQuickItem *root = nullptr;
};

QQuickItem *findVisual(QQuickItem *parent, const QString &name)
{
    if (!parent)
        return nullptr;
    const auto children = parent->childItems();
    for (QQuickItem *child : children) {
        if (child->objectName() == name)
            return child;
        if (QQuickItem *hit = findVisual(child, name))
            return hit;
    }
    return nullptr;
}

QVariantMap failedEcho(AppController &app, const QString &category,
                       const QStringList &users = {})
{
    QVariantMap fixture;
    const auto roles = app.timeline()->roleNames();
    for (auto it = roles.cbegin(); it != roles.cend(); ++it)
        fixture.insert(QString::fromUtf8(it.value()), QVariant{});

    fixture.insert(QStringLiteral("isVirtual"), false);
    fixture.insert(QStringLiteral("isStateActivity"), false);
    fixture.insert(QStringLiteral("isCallEvent"), false);
    fixture.insert(QStringLiteral("stateGroupEntries"), QVariantList{});
    fixture.insert(QStringLiteral("showSenderIdentity"), true);
    fixture.insert(QStringLiteral("eventId"), QString{});
    fixture.insert(QStringLiteral("itemId"), QStringLiteral("failed-item"));
    fixture.insert(QStringLiteral("sender"), kOwnAccount);
    fixture.insert(QStringLiteral("senderDisplayName"),
                   QStringLiteral("Me"));
    fixture.insert(QStringLiteral("senderInitials"), QStringLiteral("M"));
    fixture.insert(QStringLiteral("body"), QStringLiteral("hello"));
    fixture.insert(QStringLiteral("eventType"), 0);
    fixture.insert(QStringLiteral("status"), 2);
    fixture.insert(QStringLiteral("isOwn"), true);
    fixture.insert(QStringLiteral("isLocalEcho"), true);
    fixture.insert(QStringLiteral("timestamp"),
                   QDateTime::currentDateTimeUtc());
    fixture.insert(QStringLiteral("redacted"), false);
    fixture.insert(QStringLiteral("edited"), false);
    fixture.insert(QStringLiteral("isEncrypted"), false);
    fixture.insert(QStringLiteral("isDecrypted"), true);
    fixture.insert(QStringLiteral("undecryptable"), false);
    fixture.insert(QStringLiteral("errorKind"), QString{});
    for (const char *flag : { "isImage", "isFile", "isVideo", "isAudio",
                              "isSticker", "mediaIsVoice", "isThreadRoot",
                              "mentionsMe", "mentionsRoom" })
        fixture.insert(QString::fromLatin1(flag), false);
    for (const char *zero : { "mediaDurationMs", "mediaWidth", "mediaHeight",
                              "mediaSize" })
        fixture.insert(QString::fromLatin1(zero), 0);
    for (const char *empty : { "mediaKey", "mediaFilename", "mediaMimetype",
                               "replyToEventId" })
        fixture.insert(QString::fromLatin1(empty), QString{});
    fixture.insert(QStringLiteral("reactions"), QVariantList{});
    fixture.insert(QStringLiteral("readReceipts"), QVariantList{});
    fixture.insert(QStringLiteral("readReceiptsTotal"), 0);
    fixture.insert(QStringLiteral("sendErrorCategory"), category);
    fixture.insert(QStringLiteral("sendErrorUsers"), users);
    return fixture;
}

TimelineEvent sendingEvent()
{
    TimelineEvent event;
    event.roomId = kRoom;
    event.eventId = QStringLiteral("");
    event.itemId = QStringLiteral("sending-item");
    event.sender = kOwnAccount;
    event.body = QStringLiteral("hello");
    event.status = TimelineEvent::Sending;
    event.transactionId = QStringLiteral("txn-sending");
    return event;
}

TimelineEvent failedEvent(const QString &category, const QStringList &users)
{
    TimelineEvent event;
    event.roomId = kRoom;
    event.eventId = QStringLiteral("$failed");
    event.itemId = QStringLiteral("failed-item");
    event.sender = kOwnAccount;
    event.body = QStringLiteral("hello");
    event.timestamp = QDateTime::currentDateTimeUtc();
    event.status = TimelineEvent::Failed;
    event.transactionId = QStringLiteral("txn-failed");
    event.sendErrorCategory = category;
    event.sendErrorUsers = users;
    return event;
}

bool load(AppController &app, TimelineModel &model, const QVariantMap &fixture,
          Harness &out)
{
    if (!seedAccounts(app))
        return false;
    out.engine = std::make_unique<QQmlApplicationEngine>();
    QObject::connect(out.engine.get(), &QQmlEngine::warnings,
                     [&out](const QList<QQmlError> &errors) {
                         for (const auto &error : errors)
                             out.warnings << error.toString();
                     });
    out.engine->rootContext()->setContextProperty("app", &app);
    out.engine->rootContext()->setContextProperty("model", fixture);
    out.engine->rootContext()->setContextProperty("index", 0);
    QSignalSpy created(out.engine.get(), &QQmlApplicationEngine::objectCreated);
    out.engine->loadFromModule(QStringLiteral("MatrixClient"),
                               QStringLiteral("MessageDelegate"));
    if (created.isEmpty() && !created.wait(kTimeoutMs))
        return false;
    out.root = qobject_cast<QQuickItem *>(
        created.at(0).at(0).value<QObject *>());
    if (!out.root)
        return false;

    QQmlComponent viewComponent(out.engine.get());
    viewComponent.setData(R"(
import QtQuick
QtObject {
    property var timelineModel: null
    property string keyboardSelectedEventId: ""
    property var messageRangeIds: []
    property bool readOnlyContext: false
    property var dragSelection: null
    property bool roomEncrypted: false
    property string hoveredActionsKey: ""
    property string pinnedActionsKey: ""
    property int profileCalls: 0
    property string profileUser: ""
    property var openSenderProfile: function(member, anchor) {
        profileCalls += 1
        profileUser = member.userId || ""
    }
    property var sourceRowForViewRow: function(row) {
        return row === undefined ? 0 : row
    }
}
)", QUrl());
    out.view.reset(viewComponent.create());
    if (!out.view)
        return false;
    out.view->setProperty("timelineModel",
                          QVariant::fromValue<QObject *>(&model));
    QQmlProperty::write(out.root, QStringLiteral("timelineView"),
                        QVariant::fromValue(out.view.get()));

    out.window = std::make_unique<QQuickWindow>();
    out.window->resize(800, 480);
    out.root->setParentItem(out.window->contentItem());
    out.root->setWidth(700);
    out.window->show();
    if (!QTest::qWaitForWindowExposed(out.window.get()))
        return false;
    for (int i = 0; i < 6; ++i)
        QCoreApplication::processEvents();
    return true;
}

void click(QQuickWindow *window, QQuickItem *item)
{
    QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier,
                      item->mapToScene(QPointF(item->width() / 2,
                                               item->height() / 2))
                          .toPoint());
}

} // namespace

class SendPolicyFailureQmlTest : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void init();
    void aRefusedSendNamesItsPolicyCause_data();
    void aRefusedSendNamesItsPolicyCause();
    void aSessionPolicyActionStartsVerificationWithoutResending_data();
    void aSessionPolicyActionStartsVerificationWithoutResending();
    void aChangedIdentityActionOpensReviewWithoutResending_data();
    void aChangedIdentityActionOpensReviewWithoutResending();
    void aPolicyActionCanBeActivatedWithTheKeyboard_data();
    void aPolicyActionCanBeActivatedWithTheKeyboard();
    void aStaleAccountCannotOpenTheRecoveryFlow();
    void aReusedRowCapturesTheNewSendAccount();
    void anUnownedFailureCannotOpenRecovery();
    void multipleIdentityTargetsAndStaleSelections_data();
    void multipleIdentityTargetsAndStaleSelections();
    void nonPolicyFailuresOfferNoPolicyAction_data();
    void nonPolicyFailuresOfferNoPolicyAction();
    void anUnclassifiedFailureStillNamesTheFailure_data();
    void anUnclassifiedFailureStillNamesTheFailure();
    void anUnsupportedEncryptionFailureNamesItsCause();
    void theCancelLinkCancelsTheSendingRow();

private:
    QTemporaryDir m_configHome;
};

void SendPolicyFailureQmlTest::initTestCase()
{
    QVERIFY(m_configHome.isValid());
    qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
    qputenv("XDG_CACHE_HOME", m_configHome.filePath(QStringLiteral("cache")).toUtf8());
    qputenv("LIGHTNING_LABS_LIVE_ACCOUNTS", "0");
    QCoreApplication::setOrganizationName(QStringLiteral("MatrixClientTests"));
    QCoreApplication::setApplicationName(QStringLiteral("send-policy-failure-qml-test"));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope,
                       m_configHome.path());
}

void SendPolicyFailureQmlTest::init()
{
    QSettings settings;
    settings.clear();
    settings.sync();
}

void SendPolicyFailureQmlTest::aRefusedSendNamesItsPolicyCause_data()
{
    QTest::addColumn<QString>("category");
    QTest::addColumn<QString>("phrase");
    QTest::addColumn<QString>("action");

    QTest::newRow("no cross-signing")
        << "cross_signing_missing" << "cross-signing keys"
        << "Verify this session";
    QTest::newRow("own session unverified")
        << "own_session_unverified" << "is not verified"
        << "Verify this session";
    QTest::newRow("cross verification required")
        << "cross_verification_required" << "cross-signing verification"
        << "Verify this session";
    QTest::newRow("changed identity")
        << "verified_identity_changed" << "identity changed"
        << "Review identity";
    QTest::newRow("unsigned recipient device")
        << "verified_user_unsigned_device" << "device is unsigned"
        << "Review identity";
}

void SendPolicyFailureQmlTest::aRefusedSendNamesItsPolicyCause()
{
    QFETCH(QString, category);
    QFETCH(QString, phrase);
    QFETCH(QString, action);

    AppController app(AppController::MockBackend, false, memoryKeyring);
    CountingClient client;
    TimelineModel model;
    model.setClient(&client);
    client.resetTimelineForTest(
        kRoom, { failedEvent(category, { QStringLiteral("@alice:mock.local") }) },
        0);
    model.setRoomId(kRoom);

    const QVariantMap fixture =
        failedEcho(app, category, { QStringLiteral("@alice:mock.local") });
    Harness harness;
    QVERIFY(load(app, model, fixture, harness));

    auto *status = findVisual(harness.root, QStringLiteral("messageStatusText"));
    QVERIFY(status && status->isVisible());
    const QString text = status->property("text").toString();
    QVERIFY2(text.contains(phrase), qPrintable(text));

    auto *link = findVisual(harness.root,
                            QStringLiteral("sendPolicyActionLink"));
    QVERIFY2(link && link->isVisible(),
             "a local policy refusal offers no recovery action");
    QCOMPARE(link->property("text").toString(), action);
    QQmlExpression accessibleName(qmlContext(link), link,
                                  QStringLiteral("Accessible.name"));
    QCOMPARE(accessibleName.evaluate().toString(), action);
}

void SendPolicyFailureQmlTest::aSessionPolicyActionStartsVerificationWithoutResending_data()
{
    QTest::addColumn<QString>("category");
    QTest::newRow("no cross-signing") << "cross_signing_missing";
    QTest::newRow("own session unverified") << "own_session_unverified";
    QTest::newRow("cross verification required") << "cross_verification_required";
}

void SendPolicyFailureQmlTest::aSessionPolicyActionStartsVerificationWithoutResending()
{
#ifndef ENABLE_RUST_SDK_BACKEND
    QSKIP("Session verification exists only on the Rust SDK backend.");
#else
    QFETCH(QString, category);

    AppController app(AppController::MockBackend, false, memoryKeyring);
    CountingClient client;
    TimelineModel model;
    model.setClient(&client);
    client.resetTimelineForTest(kRoom, { failedEvent(category, {}) }, 0);
    model.setRoomId(kRoom);

    Harness harness;
    QVERIFY(load(app, model, failedEcho(app, category), harness));
    auto *link = findVisual(harness.root,
                            QStringLiteral("sendPolicyActionLink"));
    QVERIFY(link && link->isVisible());

    QSignalSpy errors(&app, &AppController::errorReported);
    click(harness.window.get(), link);
    QTRY_COMPARE(errors.count(), 1);
    QVERIFY(errors.first().first().toString().contains(
        QStringLiteral("Verification")));
    QCOMPARE(client.retried, 0);
    QCOMPARE(harness.root->property("sendPolicySessionAction").toBool(), true);
    QCOMPARE(harness.root->property("sendPolicyIdentityAction").toBool(), false);
#endif
}

void SendPolicyFailureQmlTest::aChangedIdentityActionOpensReviewWithoutResending_data()
{
    QTest::addColumn<QString>("category");
    QTest::newRow("changed identity") << "verified_identity_changed";
    QTest::newRow("unsigned recipient device") << "verified_user_unsigned_device";
}

void SendPolicyFailureQmlTest::aChangedIdentityActionOpensReviewWithoutResending()
{
    QFETCH(QString, category);

    AppController app(AppController::MockBackend, false, memoryKeyring);
    CountingClient client;
    TimelineModel model;
    model.setClient(&client);
    client.resetTimelineForTest(
        kRoom,
        { failedEvent(category, { QStringLiteral("@alice:mock.local") }) }, 0);
    model.setRoomId(kRoom);

    const QStringList users = { QStringLiteral("@alice:mock.local") };
    Harness harness;
    QVERIFY(load(app, model, failedEcho(app, category, users), harness));
    auto *link = findVisual(harness.root,
                            QStringLiteral("sendPolicyActionLink"));
    QVERIFY(link && link->isVisible());

    QSignalSpy errors(&app, &AppController::errorReported);
    click(harness.window.get(), link);
    QTRY_COMPARE(harness.view->property("profileCalls").toInt(), 1);
    QCOMPARE(harness.view->property("profileUser").toString(),
             QStringLiteral("@alice:mock.local"));
    QCOMPARE(errors.count(), 0);
    QCOMPARE(client.retried, 0);
    QCOMPARE(harness.root->property("sendPolicySessionAction").toBool(), false);
    QCOMPARE(harness.root->property("sendPolicyIdentityAction").toBool(), true);
}

void SendPolicyFailureQmlTest::aPolicyActionCanBeActivatedWithTheKeyboard_data()
{
    QTest::addColumn<int>("key");
    QTest::newRow("return") << int(Qt::Key_Return);
    QTest::newRow("enter") << int(Qt::Key_Enter);
    QTest::newRow("space") << int(Qt::Key_Space);
}

void SendPolicyFailureQmlTest::aPolicyActionCanBeActivatedWithTheKeyboard()
{
    QFETCH(int, key);

    AppController app(AppController::MockBackend, false, memoryKeyring);
    CountingClient client;
    TimelineModel model;
    model.setClient(&client);
    const QString category = QStringLiteral("verified_identity_changed");
    const QStringList users = { QStringLiteral("@alice:mock.local") };
    client.resetTimelineForTest(kRoom, { failedEvent(category, users) }, 0);
    model.setRoomId(kRoom);

    Harness harness;
    QVERIFY(load(app, model, failedEcho(app, category, users), harness));
    auto *link = findVisual(harness.root, QStringLiteral("sendPolicyActionLink"));
    QVERIFY(link && link->isVisible());
    QVERIFY(link->activeFocusOnTab());
    harness.window->requestActivate();
    link->forceActiveFocus(Qt::TabFocusReason);
    QTRY_VERIFY(link->hasActiveFocus());

    QTest::keyClick(harness.window.get(), static_cast<Qt::Key>(key));
    QTRY_COMPARE(harness.view->property("profileCalls").toInt(), 1);
    QCOMPARE(harness.view->property("profileUser").toString(), users.first());
    QCOMPARE(client.retried, 0);
}

void SendPolicyFailureQmlTest::aStaleAccountCannotOpenTheRecoveryFlow()
{
    AppController app(AppController::MockBackend, false, memoryKeyring);
    CountingClient client;
    TimelineModel model;
    model.setClient(&client);
    const QStringList users = { QStringLiteral("@alice:mock.local") };
    client.resetTimelineForTest(
        kRoom, { failedEvent("verified_identity_changed", users) }, 0);
    model.setRoomId(kRoom);

    Harness harness;
    QVERIFY(load(app, model, failedEcho(app, "verified_identity_changed", users),
                 harness));
    auto *link = findVisual(harness.root,
                            QStringLiteral("sendPolicyActionLink"));
    QVERIFY(link && link->isVisible());

    QVERIFY(QQmlProperty::write(harness.root, QStringLiteral("rowAccountUserId"),
                                kOtherAccount));
    QCoreApplication::processEvents();
    QSignalSpy errors(&app, &AppController::errorReported);
    click(harness.window.get(), link);
    QTest::qWait(50);
    QCOMPARE(harness.view->property("profileCalls").toInt(), 0);
    QCOMPARE(errors.count(), 0);
    QCOMPARE(client.retried, 0);
}

void SendPolicyFailureQmlTest::aReusedRowCapturesTheNewSendAccount()
{
    AppController app(AppController::MockBackend, false, memoryKeyring);
    CountingClient client;
    TimelineModel model;
    model.setClient(&client);
    const QStringList users = { QStringLiteral("@alice:mock.local") };
    client.resetTimelineForTest(
        kRoom, { failedEvent("verified_identity_changed", users) }, 0);
    model.setRoomId(kRoom);

    Harness harness;
    QVERIFY(load(app, model, failedEcho(app, "verified_identity_changed", users),
                 harness));
    auto *link = findVisual(harness.root,
                            QStringLiteral("sendPolicyActionLink"));
    QVERIFY(link && link->isVisible());

    app.accounts()->setActiveUser(kOtherAccount);
    QCOMPARE(app.accounts()->activeUserId(), kOtherAccount);
    click(harness.window.get(), link);
    QCOMPARE(harness.view->property("profileCalls").toInt(), 0);

    QVariantMap next = failedEcho(
        app, "verified_identity_changed", { QStringLiteral("@bob:mock.local") });
    next.insert(QStringLiteral("sender"), kOtherAccount);
    next.insert(QStringLiteral("itemId"), QStringLiteral("other-failed-item"));
    harness.engine->rootContext()->setContextProperty("model", next);
    QVERIFY(QMetaObject::invokeMethod(harness.root, "resetForReuse"));
    QCoreApplication::processEvents();
    QCOMPARE(harness.root->property("rowAccountUserId").toString(), kOtherAccount);
    link = findVisual(harness.root, QStringLiteral("sendPolicyActionLink"));
    QVERIFY(link && link->isVisible());
    click(harness.window.get(), link);

    QTRY_COMPARE(harness.view->property("profileCalls").toInt(), 1);
    QCOMPARE(harness.view->property("profileUser").toString(),
             QStringLiteral("@bob:mock.local"));
    QCOMPARE(client.retried, 0);
}

void SendPolicyFailureQmlTest::anUnownedFailureCannotOpenRecovery()
{
    AppController app(AppController::MockBackend, false, memoryKeyring);
    QVERIFY(seedAccounts(app));
    app.accounts()->clearActiveUser();
    QVERIFY(app.accounts()->activeUserId().isEmpty());
    QSignalSpy errors(&app, &AppController::errorReported);
    QVERIFY(!app.openSendPolicyRecovery(
        {}, QStringLiteral("verified_identity_changed"),
        { QStringLiteral("@alice:mock.local") }));
    QVERIFY(!app.openSendPolicyRecovery(
        {}, QStringLiteral("own_session_unverified"), {}));
    QCOMPARE(errors.count(), 0);
}

void SendPolicyFailureQmlTest::multipleIdentityTargetsAndStaleSelections_data()
{
    QTest::addColumn<QString>("category");
    QTest::addColumn<QString>("stale");
    for (const QString &category : { QStringLiteral("verified_identity_changed"),
                                     QStringLiteral("verified_user_unsigned_device") }) {
        for (const QString &stale : { QString{}, QStringLiteral("account"),
                                      QStringLiteral("row") }) {
            QTest::newRow(qPrintable(category + ":" + stale)) << category << stale;
        }
    }
}

void SendPolicyFailureQmlTest::multipleIdentityTargetsAndStaleSelections()
{
    QFETCH(QString, category);
    QFETCH(QString, stale);
    AppController app(AppController::MockBackend, false, memoryKeyring);
    CountingClient client;
    TimelineModel model;
    model.setClient(&client);
    const QStringList users = { QStringLiteral("@alice:mock.local"),
                                QStringLiteral("@bob:mock.local") };
    client.resetTimelineForTest(kRoom, { failedEvent(category, users) }, 0);
    model.setRoomId(kRoom);
    QVariantMap fixture = failedEcho(app, category, users);
    Harness harness;
    QVERIFY(load(app, model, fixture, harness));
    auto *link = findVisual(harness.root, QStringLiteral("sendPolicyActionLink"));
    QVERIFY(link && link->isVisible());

    for (int i = 0; i < (stale.isEmpty() ? 2 : 1); ++i) {
        click(harness.window.get(), link);
        QObject *dialog = nullptr;
        QTRY_VERIFY((dialog = harness.root->property("sendPolicyTargetDialogItem")
                                  .value<QObject *>())
                    && dialog->property("opened").toBool());
        QPointer<QQuickItem> choice;
        QTRY_VERIFY((choice = findVisual(harness.window->contentItem(),
            QStringLiteral("sendPolicyTarget_%1").arg(i))) && choice->isVisible());
        QCOMPARE(harness.view->property("profileCalls").toInt(), i);
        if (stale == QLatin1String("account")) {
            app.accounts()->setActiveUser(kOtherAccount);
            QCOMPARE(app.accounts()->activeUserId(), kOtherAccount);
            QCoreApplication::processEvents();
            app.accounts()->setActiveUser(kOwnAccount);
            QCOMPARE(app.accounts()->activeUserId(), kOwnAccount);
            QCoreApplication::processEvents();
        } else if (stale == QLatin1String("row")) {
            fixture.insert(QStringLiteral("itemId"), QStringLiteral("new-failed-item"));
            harness.engine->rootContext()->setContextProperty("model", fixture);
            QVERIFY(QMetaObject::invokeMethod(harness.root, "resetForReuse"));
        }
        if (!stale.isEmpty()) {
            QTRY_VERIFY(!dialog->property("opened").toBool());
            QVERIFY(choice);
            QVERIFY(QMetaObject::invokeMethod(choice.data(), "clicked"));
            QCoreApplication::processEvents();
            QCOMPARE(harness.view->property("profileCalls").toInt(), 0);
        } else {
            QVERIFY(testsupport::clickWhenSettled(harness.window.get(), choice.data()));
            QTRY_COMPARE(harness.view->property("profileCalls").toInt(), i + 1);
            QCOMPARE(harness.view->property("profileUser").toString(), users.at(i));
        }
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(client.retried, 0);
    }
}

void SendPolicyFailureQmlTest::nonPolicyFailuresOfferNoPolicyAction_data()
{
    QTest::addColumn<QString>("category");
    QTest::newRow("network") << "network";
    QTest::newRow("server rejected") << "rejected";
    QTest::newRow("room gone") << "room_gone";
    QTest::newRow("unknown") << "unknown";
}

void SendPolicyFailureQmlTest::nonPolicyFailuresOfferNoPolicyAction()
{
    QFETCH(QString, category);

    AppController app(AppController::MockBackend, false, memoryKeyring);
    CountingClient client;
    TimelineModel model;
    model.setClient(&client);
    client.resetTimelineForTest(kRoom, { failedEvent(category, {}) }, 0);
    model.setRoomId(kRoom);

    Harness harness;
    QVERIFY(load(app, model, failedEcho(app, category), harness));
    auto *link = findVisual(harness.root,
                            QStringLiteral("sendPolicyActionLink"));
    QVERIFY2(!link || !link->isVisible(),
             "a non-policy failure offered a trust-policy action");
}

void SendPolicyFailureQmlTest::anUnclassifiedFailureStillNamesTheFailure_data()
{
    QTest::addColumn<QString>("category");
    QTest::newRow("unknown") << "unknown";
    QTest::newRow("empty") << "";
}

void SendPolicyFailureQmlTest::anUnclassifiedFailureStillNamesTheFailure()
{
    QFETCH(QString, category);

    AppController app(AppController::MockBackend, false, memoryKeyring);
    CountingClient client;
    TimelineModel model;
    model.setClient(&client);
    client.resetTimelineForTest(kRoom, { failedEvent(category, {}) }, 0);
    model.setRoomId(kRoom);

    Harness harness;
    QVERIFY(load(app, model, failedEcho(app, category), harness));

    auto *status = findVisual(harness.root, QStringLiteral("messageStatusText"));
    QVERIFY(status && status->isVisible());
    const QString text = status->property("text").toString();
    QVERIFY2(text.contains(QStringLiteral("not sent")),
             qPrintable(text));
    QVERIFY2(text.contains(QStringLiteral("unknown error")),
             qPrintable(text));
    auto *retry = findVisual(harness.root, QStringLiteral("retrySendLink"));
    QVERIFY2(retry && retry->isVisible(),
             "the reason must sit beside Retry, not instead of it");
}

void SendPolicyFailureQmlTest::anUnsupportedEncryptionFailureNamesItsCause()
{
    const QString category = QStringLiteral("unsupported_encryption");

    AppController app(AppController::MockBackend, false, memoryKeyring);
    CountingClient client;
    TimelineModel model;
    model.setClient(&client);
    client.resetTimelineForTest(kRoom, { failedEvent(category, {}) }, 0);
    model.setRoomId(kRoom);

    Harness harness;
    QVERIFY(load(app, model, failedEcho(app, category), harness));

    auto *status = findVisual(harness.root, QStringLiteral("messageStatusText"));
    QVERIFY(status && status->isVisible());
    const QString text = status->property("text").toString();
    QVERIFY2(text.contains(QStringLiteral("could not be encrypted")),
             qPrintable(text));
    QVERIFY2(!text.contains(QStringLiteral("unsupported encryption")),
             qPrintable(text));
    QVERIFY2(!text.contains(QStringLiteral("unknown error")), qPrintable(text));
    auto *retry = findVisual(harness.root, QStringLiteral("retrySendLink"));
    QVERIFY2(retry && retry->isVisible(),
             "the reason must sit beside Retry, not instead of it");
    auto *link = findVisual(harness.root, QStringLiteral("sendPolicyActionLink"));
    QVERIFY2(!link || !link->isVisible(),
             "unsupported encryption is not a trust-policy action");
    QCOMPARE(client.retried, 0);
}

void SendPolicyFailureQmlTest::theCancelLinkCancelsTheSendingRow()
{
    AppController app(AppController::MockBackend, false, memoryKeyring);
    CancelCountingClient client;
    TimelineModel model;
    model.setClient(&client);
    client.resetTimelineForTest(kRoom, { sendingEvent() }, 0);
    model.setRoomId(kRoom);
    QVERIFY(model.canCancelSend(0));

    QVariantMap fixture = failedEcho(app, QStringLiteral(""));
    fixture.insert(QStringLiteral("status"), 1);
    fixture.insert(QStringLiteral("sendErrorCategory"), QStringLiteral(""));
    fixture.insert(QStringLiteral("eventId"), QStringLiteral(""));
    Harness harness;
    QVERIFY(load(app, model, fixture, harness));

    auto *link = findVisual(harness.root, QStringLiteral("cancelSendLink"));
    QVERIFY2(link && link->isVisible(),
             "a sending row offers no Cancel link");
    QVERIFY(link->width() > 0 && link->height() > 0);
    click(harness.window.get(), link);
    QCOMPARE(client.cancelledTransactions,
             QStringList{ QStringLiteral("txn-sending") });
    QCOMPARE(client.cancelledRooms, QStringList{ kRoom });
}

QTEST_MAIN(SendPolicyFailureQmlTest)
#include "SendPolicyFailureQmlTest.moc"
