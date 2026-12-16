// Latency sweep for the emoji/GIF/sticker pickers and the reaction quick-bar.
// Each interaction is timed from the triggering call to its settled state
// (opened + first delegate built, or the model reaching the typed query) and
// printed as a PERF line; the assertions are structural (settings-file reads
// served from memory, one catalogue reset per picker open), with generous
// wall-clock bounds only as sanity ceilings.

#include <QtTest/QtTest>

#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlProperty>
#include <QElapsedTimer>
#include <QFile>
#include <memory>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>

#include "app/AppController.h"
#include "app/SettingsManager.h"
#include "auth/AuthManager.h"
#include "gif/GifResponseParser.h"
#include "gif/GifSearchController.h"
#include "gif/GifTransport.h"
#include "matrix/MatrixClient.h"
#include "models/EmojiCatalog.h"
#include "stickers/StickerPackManager.h"

namespace {

void perfLine(const char *name, qint64 ms)
{
    qWarning() << "PERF" << name << ms << "ms";
}

template <typename Pred>
bool settleUntil(Pred pred, int timeoutMs = 8000)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        if (pred())
            return true;
        QTest::qWait(5);
    }
    QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    return pred();
}

QQuickItem *gridItemAt(QQuickItem *grid, int index)
{
    QQuickItem *hit = nullptr;
    if (grid)
        QMetaObject::invokeMethod(grid, "itemAtIndex",
                                  Q_RETURN_ARG(QQuickItem *, hit),
                                  Q_ARG(int, index));
    return hit;
}

class PickerScene {
public:
    QQmlApplicationEngine engine;
    std::unique_ptr<QObject> root;
    QQuickWindow *window = nullptr;
    QStringList warnings;
    QObject *picker = nullptr;

    bool load(QObject *app, const char *element)
    {
        QObject::connect(&engine, &QQmlEngine::warnings,
                         [this](const QList<QQmlError> &errors) {
                             for (const auto &e : errors)
                                 warnings << e.toString();
                         });
        engine.rootContext()->setContextProperty("app", app);
        const QString scene = QStringLiteral(
            "import QtQuick\n"
            "import QtQuick.Controls\n"
            "import MatrixClient\n"
            "ApplicationWindow {\n"
            "    width: 900; height: 700; visible: true\n"
            "    Rectangle {\n"
            "        id: bar\n"
            "        objectName: \"composerBar\"\n"
            "        anchors.left: parent.left; anchors.right: parent.right\n"
            "        anchors.bottom: parent.bottom; anchors.margins: 12\n"
            "        height: 60; color: \"#202030\"\n"
            "    }\n"
            "    %1 { objectName: \"picker\"; anchorItem: bar }\n"
            "}\n")
            .arg(QString::fromLatin1(element));
        QQmlComponent component(&engine);
        component.setData(scene.toUtf8(),
                          QUrl(QStringLiteral("pickerscene.qml")));
        root.reset(component.create());
        if (!root || component.isError())
            return false;
        window = qobject_cast<QQuickWindow *>(root.get());
        if (!window)
            return false;
        picker = root->findChild<QObject *>(QStringLiteral("picker"));
        QTest::qWaitForWindowExposed(window, 5000);
        return picker != nullptr;
    }

    bool noBindingLoops() const
    {
        for (const QString &w : warnings)
            if (w.contains(QStringLiteral("Binding loop")))
                return false;
        return true;
    }
};

QVariantMap perfImage(int n)
{
    QVariantMap m;
    m.insert(QStringLiteral("shortcode"), QStringLiteral("img%1").arg(n));
    m.insert(QStringLiteral("url"),
             QStringLiteral("mxc://mock.local/img-%1.png").arg(n));
    m.insert(QStringLiteral("body"), QStringLiteral("Image %1").arg(n));
    m.insert(QStringLiteral("mimetype"), QStringLiteral("image/png"));
    m.insert(QStringLiteral("width"), 128);
    m.insert(QStringLiteral("height"), 96);
    m.insert(QStringLiteral("size"), qlonglong(4096));
    m.insert(QStringLiteral("isSticker"), true);
    m.insert(QStringLiteral("isEmoticon"), n % 2 == 0);
    return m;
}

QVariantList largePacks(int packCount, int imagesPerPack)
{
    QVariantList packs;
    int n = 0;
    for (int p = 0; p < packCount; ++p) {
        QVariantList images;
        for (int i = 0; i < imagesPerPack; ++i)
            images.append(perfImage(n++));
        QVariantMap pack;
        pack.insert(QStringLiteral("id"),
                    QStringLiteral("pack-%1").arg(p));
        pack.insert(QStringLiteral("displayName"),
                    QStringLiteral("Pack %1").arg(p));
        pack.insert(QStringLiteral("source"), QStringLiteral("user"));
        pack.insert(QStringLiteral("roomId"), QString());
        pack.insert(QStringLiteral("images"), images);
        packs.append(pack);
    }
    return packs;
}

const QString kRoom = QStringLiteral("!perf:mock.local");

class PerfClient final : public MatrixClient
{
    Q_OBJECT
public:
    using MatrixClient::MatrixClient;
    QString userId = QStringLiteral("@me:example.org");

    void login(const QString &, const QString &, const QString &) override {}
    void logout() override { Q_EMIT loggedOut(); }
    bool restoreSession() override { return false; }
    bool isLoggedIn() const override { return true; }
    QString currentUserId() const override { return userId; }
    QString homeserverUrl() const override { return {}; }
    void startSync() override {}
    void stopSync() override {}
    ConnectionState connectionState() const override { return Syncing; }
    QList<RoomInfo> rooms() const override { return {}; }
    QList<TimelineEvent> timeline(const QString &) const override { return {}; }
    QString displayNameFor(const QString &, const QString &id) const override
    { return id; }
    QString avatarMxcFor(const QString &, const QString &) const override
    { return {}; }
    QStringList typingUsersFor(const QString &) const override { return {}; }
    QUrl mediaDownloadUrl(const QString &) const override { return {}; }
    QUrl mediaThumbnailUrl(const QString &, int, int, bool) const override
    { return {}; }
    void sendTextMessage(const QString &, const QString &) override {}
    void sendReply(const QString &, const QString &, const QString &) override {}
    void sendFile(const QString &, const QString &) override {}
    void editMessage(const QString &, const QString &, const QString &) override {}
    void redactEvent(const QString &, const QString &,
                     const QString &) override {}
    void toggleReaction(const QString &, const QString &,
                        const QString &) override {}
    void sendTyping(const QString &, bool, int) override {}
    void sendReadReceipt(const QString &, const QString &) override {}
    void sendImage(const QString &, const QString &) override {}
    void loadOlderMessages(const QString &) override {}
    bool canPaginate(const QString &) const override { return false; }
    bool paginating(const QString &) const override { return false; }
    bool supportsStickerPacks() const override { return true; }
    void fetchStickerPacks(const QString &, quint64, bool) override {}
};

QVariantMap favouriteRow(int n)
{
    QVariantMap m = perfImage(n);
    return m;
}

class FakeGifTransport : public GifTransport
{
    Q_OBJECT
public:
    bool up = true;
    quint64 next = 100;
    QList<QPair<quint64, QString>> issued;

    bool available() const override { return up; }
    quint64 get(const QString &url) override
    {
        if (!up)
            return 0;
        const quint64 op = next++;
        issued.append({ op, url });
        return op;
    }
    void complete(quint64 op, bool ok, int status, const QByteArray &body,
                  const QString &category)
    {
        Q_EMIT finished(op, ok, status, body, category);
    }
    quint64 lastOp() const { return issued.isEmpty() ? 0 : issued.last().first; }
};

class PerfGifSettings : public QObject
{
    Q_OBJECT
    Q_PROPERTY(int gifAutoplay MEMBER gifAutoplay)
public:
    explicit PerfGifSettings(QObject *parent = nullptr) : QObject(parent) {}
    int gifAutoplay = 2;
    Q_INVOKABLE int pickerWidthShare(const QString &) const { return 0; }
    Q_INVOKABLE int pickerHeightShare(const QString &) const { return 0; }
    Q_INVOKABLE void setPickerShare(const QString &, int, int) {}
};

class PerfGifApp : public QObject
{
    Q_OBJECT
    Q_PROPERTY(GifSearchController *gif READ gif CONSTANT)
    Q_PROPERTY(QObject *settings READ settings CONSTANT)
public:
    explicit PerfGifApp(GifSearchController *g, QObject *parent = nullptr)
        : QObject(parent), m_gif(g), m_settings(new PerfGifSettings(this))
    {
    }
    GifSearchController *gif() const { return m_gif; }
    QObject *settings() const { return m_settings; }
private:
    GifSearchController *m_gif;
    PerfGifSettings *m_settings;
};

bool loginMock(AppController &controller)
{
    QSignalSpy loginSpy(controller.auth(), &AuthManager::loginSucceeded);
    controller.auth()->login(QStringLiteral("https://mock.local"),
                             QStringLiteral("alice"),
                             QStringLiteral("unused"));
    return loginSpy.wait(5000);
}

gif::GifResult perfGifResult(const QString &id)
{
    gif::GifResult r;
    r.provider = QStringLiteral("giphy");
    r.id = id;
    r.title = QStringLiteral("fixture %1").arg(id);
    r.rating = QStringLiteral("g");
    r.gifUrl = QStringLiteral("https://media.giphy.com/media/%1/giphy.gif").arg(id);
    r.previewUrl =
        QStringLiteral("https://media.giphy.com/media/%1/preview.gif").arg(id);
    r.stillUrl =
        QStringLiteral("https://media.giphy.com/media/%1/still.gif").arg(id);
    r.gifWidth = 200;
    r.gifHeight = 150;
    r.previewWidth = 200;
    r.previewHeight = 150;
    return r;
}

} // namespace

class PickerPerfQmlTest : public QObject
{
    Q_OBJECT

    QTemporaryDir m_configHome;

private Q_SLOTS:
    void initTestCase()
    {
        QVERIFY(m_configHome.isValid());
        qputenv("XDG_CONFIG_HOME", m_configHome.path().toUtf8());
        QCoreApplication::setOrganizationName(
            QStringLiteral("MatrixClientTests"));
        QCoreApplication::setApplicationName(
            QStringLiteral("picker-perf-test"));
        QSettings settings;
        settings.clear();
        settings.sync();
    }

    // After the first read the local lists are served from memory: deleting
    // the INI file must not change answers, and an untoggle through the
    // manager must still be honoured. On the old code every read re-parsed
    // the file, so the answers changed (or vanished) with it.
    void localListsAreServedFromMemoryAfterFirstRead()
    {
        QTemporaryDir dir;
        const QString state = dir.filePath(QStringLiteral("local.ini"));
        PerfClient client;
        StickerPackManager manager;
        manager.setLocalStatePath(state);
        manager.setClient(&client);
        manager.toggleFavourite(favouriteRow(7));
        QVERIFY(manager.isFavourite(
            QStringLiteral("mxc://mock.local/img-7.png")));

        QVERIFY(QFile::remove(state));
        QVERIFY2(manager.isFavourite(
                     QStringLiteral("mxc://mock.local/img-7.png")),
                 "favourite lookup must not re-read the settings file");

        manager.toggleFavourite(favouriteRow(7));
        QVERIFY(!manager.isFavourite(
            QStringLiteral("mxc://mock.local/img-7.png")));
        QVERIFY(QFile::exists(state));
    }

    void reactionRowsAreServedFromMemoryAfterFirstBuild()
    {
        QTemporaryDir dir;
        const QString state = dir.filePath(QStringLiteral("local.ini"));
        PerfClient client;
        StickerPackManager manager;
        manager.setLocalStatePath(state);
        manager.setClient(&client);
        manager.applySnapshotForTest(kRoom, false, largePacks(4, 40));
        for (int i = 0; i < 8; ++i)
            manager.toggleFavourite(favouriteRow(i));
        const int rows = manager.reactionEmoticons().size();
        QVERIFY(rows > 0);

        QVERIFY(QFile::remove(state));
        QCOMPARE(manager.reactionEmoticons().size(), rows);

        manager.toggleFavourite(favouriteRow(500));
        bool found = false;
        for (const QVariant &v : manager.reactionEmoticons())
            if (v.toMap().value(QStringLiteral("url")).toString()
                == QStringLiteral("mxc://mock.local/img-500.png"))
                found = true;
        QVERIFY(found);
    }

    // The old per-delegate cost (one fresh QSettings parse per isFavourite)
    // against the manager's own lookup, plus the cold/warm reaction rows.
    void stickerLocalListCosts()
    {
        QTemporaryDir dir;
        const QString state = dir.filePath(QStringLiteral("local.ini"));
        PerfClient client;
        StickerPackManager manager;
        manager.setLocalStatePath(state);
        manager.setClient(&client);
        manager.applySnapshotForTest(kRoom, false, largePacks(20, 300));
        for (int i = 0; i < 60; ++i)
            manager.toggleFavourite(favouriteRow(i));

        QElapsedTimer timer;
        timer.start();
        int hits = 0;
        for (int i = 0; i < 14; ++i) {
            QSettings settings(state, QSettings::IniFormat);
            if (!settings.allKeys().isEmpty())
                ++hits;
        }
        const qint64 freshParses = timer.elapsed();
        QVERIFY(hits > 0);
        perfLine("control: 14 fresh QSettings parses of the local INI",
                 freshParses);

        timer.start();
        for (int i = 0; i < 14; ++i)
            manager.isFavourite(
                QStringLiteral("mxc://mock.local/img-%1.png").arg(i + 100));
        perfLine("14x StickerPackManager::isFavourite", timer.elapsed());

        timer.start();
        const int coldRows = manager.reactionEmoticons().size();
        const qint64 cold = timer.elapsed();
        timer.start();
        const int warmRows = manager.reactionEmoticons().size();
        const qint64 warm = timer.elapsed();
        QCOMPARE(warmRows, coldRows);
        perfLine("reactionEmoticons cold (6000 images)", cold);
        perfLine("reactionEmoticons warm (cache hit)", warm);
        QVERIFY(warm < 1000);
    }

    void stickerFilterRebuildCost()
    {
        PerfClient client;
        StickerPackManager manager;
        manager.setClient(&client);
        manager.applySnapshotForTest(kRoom, false, largePacks(20, 300));
        QCOMPARE(manager.packs()->count(), 20);

        const QStringList queries = {
            QStringLiteral("img1"), QStringLiteral("img12"),
            QStringLiteral("img123"), QStringLiteral("wave"),
            QStringLiteral("img"), QStringLiteral(""),
        };
        QElapsedTimer timer;
        timer.start();
        int rounds = 0;
        for (int r = 0; r < 4; ++r) {
            for (const QString &q : queries) {
                manager.setFilter(q);
                ++rounds;
            }
        }
        const qint64 total = timer.elapsed();
        perfLine("sticker setFilter+rebuild, per keystroke avg over 6000 images",
                 total / rounds);
        QVERIFY2(total < 5000,
                 qPrintable(QStringLiteral("%1 filter rebuilds took %2 ms")
                                .arg(rounds).arg(total)));
        manager.setFilter(QStringLiteral("img123"));
        QVERIFY(manager.images()->rowCount() > 0);
        QVERIFY(manager.images()->rowCount() < 6000);
    }

    void emojiCatalogCosts()
    {
        SettingsManager settings;
        EmojiCatalog catalog(&settings);
        QVERIFY(catalog.catalogueCount() > 3500);

        const QStringList queries = {
            QStringLiteral("smi"), QStringLiteral("smile"),
            QStringLiteral("heart"), QStringLiteral(""),
        };
        QElapsedTimer timer;
        timer.start();
        int rounds = 0;
        for (int r = 0; r < 5; ++r)
            for (const QString &q : queries) {
                catalog.setSearchText(q);
                ++rounds;
            }
        perfLine("emojiCatalog setSearchText rebuild, per call avg",
                 timer.elapsed() / rounds);

        timer.start();
        int completions = 0;
        for (int i = 0; i < 20; ++i)
            completions += catalog.completionsForPrefix(
                               QStringLiteral("sm"), 12).size();
        QVERIFY(completions > 0);
        perfLine("emojiCatalog completionsForPrefix x20 total",
                 timer.elapsed());

        catalog.setSearchText(QStringLiteral("cat"));
        catalog.setCategory(QStringLiteral("Objects"));
        QSignalSpy resets(&catalog, &QAbstractItemModel::modelReset);
        catalog.prepareForPickerOpen(QStringLiteral("Recently Used"));
        QCOMPARE(resets.count(), 1);
        QVERIFY(catalog.searchText().isEmpty());
        QVERIFY(catalog.category() == QStringLiteral("Recently Used")
                || catalog.category() == QStringLiteral("Smileys & Emotion"));
    }

    void emojiPickerOpenCosts()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(loginMock(controller));
        QTest::qWait(50);
        controller.stickers()->applySnapshotForTest(kRoom, false,
                                                    largePacks(20, 300));
        for (int i = 0; i < 60; ++i)
            controller.stickers()->toggleFavourite(favouriteRow(i));
        controller.emojiCatalog()->recordUse(QStringLiteral("😀"));

        PickerScene scene;
        QVERIFY(scene.load(&controller, "EmojiPicker"));
        QObject *picker = scene.picker;
        auto *grid = picker->findChild<QQuickItem *>(
            QStringLiteral("emojiGrid"));
        QVERIFY(grid != nullptr);
        EmojiCatalog *catalog = controller.emojiCatalog();

        auto timeOpen = [&](const char *name) {
            QElapsedTimer timer;
            timer.start();
            QVERIFY(QMetaObject::invokeMethod(picker, "open"));
            const bool settled = settleUntil([&] {
                return picker->property("opened").toBool()
                    && gridItemAt(grid, 0) != nullptr;
            });
            perfLine(name, timer.elapsed());
            QVERIFY(settled);
        };

        timeOpen("emoji picker first open (composer)");

        // Reopen after a search in another category: the open-time reset
        // must be a single catalogue reset, not one per setter.
        QVERIFY(QMetaObject::invokeMethod(picker, "close"));
        QVERIFY(settleUntil([&] {
            return !picker->property("opened").toBool();
        }));
        catalog->setCategory(QStringLiteral("Objects"));
        catalog->setSearchText(QStringLiteral("cat"));
        QSignalSpy resets(catalog, &QAbstractItemModel::modelReset);
        timeOpen("emoji picker reopen (composer, prior search)");
        perfLine("catalogue resets during composer reopen", resets.count());

        // Reaction quick-bar: compact first open, then expand.
        QVERIFY(QMetaObject::invokeMethod(picker, "close"));
        QVERIFY(settleUntil([&] {
            return !picker->property("opened").toBool();
        }));
        QQmlProperty::write(picker, QStringLiteral("mode"),
                            QStringLiteral("reaction"));
        catalog->setCategory(QStringLiteral("Objects"));
        catalog->setSearchText(QStringLiteral("cat"));
        resets.clear();
        QElapsedTimer timer;
        timer.start();
        QVERIFY(QMetaObject::invokeMethod(picker, "open"));
        bool settled = settleUntil([&] {
            auto *bar = picker->findChild<QQuickItem *>(
                QStringLiteral("reactionQuickBar"));
            return picker->property("opened").toBool() && bar != nullptr
                && bar->isVisible();
        });
        perfLine("reaction quick-bar first open", timer.elapsed());
        QVERIFY(settled);
        QCOMPARE(resets.count(), 1);

        timer.start();
        QVERIFY(QMetaObject::invokeMethod(picker, "expand",
                                          Q_ARG(QVariant, QVariant())));
        settled = settleUntil([&] {
            return !picker->property("compact").toBool()
                && gridItemAt(grid, 0) != nullptr;
        });
        perfLine("reaction picker expand to full grid", timer.elapsed());
        QVERIFY(settled);

        // Typing in search: includes the picker's own 150 ms debounce.
        auto *search = picker->findChild<QQuickItem *>(
            QStringLiteral("emojiSearch"));
        QVERIFY(search != nullptr);
        search->forceActiveFocus();
        QCoreApplication::processEvents();
        timer.start();
        for (const QChar c : QStringLiteral("smi"))
            QTest::keyClick(scene.window, c.toLatin1());
        settled = settleUntil([&] {
            return catalog->searchText() == QStringLiteral("smi")
                && gridItemAt(grid, 0) != nullptr;
        });
        perfLine("emoji search typing to settled results", timer.elapsed());
        QVERIFY(settled);

        QVERIFY(QMetaObject::invokeMethod(picker, "close"));
        QVERIFY(settleUntil([&] {
            return !picker->property("opened").toBool();
        }));
        QVERIFY2(scene.noBindingLoops(),
                 qPrintable(scene.warnings.join(QLatin1Char('\n'))));
    }

    void stickerPickerOpenCosts()
    {
        AppController controller(AppController::MockBackend);
        QVERIFY(loginMock(controller));
        QTest::qWait(50);
        controller.stickers()->applySnapshotForTest(kRoom, false,
                                                    largePacks(20, 300));

        PickerScene scene;
        QVERIFY(scene.load(&controller, "StickerPicker"));
        QObject *picker = scene.picker;
        auto *grid = picker->findChild<QQuickItem *>(
            QStringLiteral("stickerGrid"));
        QVERIFY(grid != nullptr);

        QElapsedTimer timer;
        timer.start();
        QVERIFY(QMetaObject::invokeMethod(picker, "open"));
        bool settled = settleUntil([&] {
            return picker->property("opened").toBool()
                && gridItemAt(grid, 0) != nullptr;
        });
        perfLine("sticker picker first open", timer.elapsed());
        QVERIFY(settled);

        // Pack switch through the manager (the chip strip's own write).
        timer.start();
        controller.stickers()->setSelectedPackId(QStringLiteral("pack-7"));
        settled = settleUntil([&] {
            return controller.stickers()->selectedPackId()
                    == QStringLiteral("pack-7")
                && gridItemAt(grid, 0) != nullptr;
        });
        perfLine("sticker pack switch to settled grid", timer.elapsed());
        QVERIFY(settled);

        auto *search = picker->findChild<QQuickItem *>(
            QStringLiteral("stickerSearchField"));
        QVERIFY(search != nullptr);
        search->forceActiveFocus();
        QCoreApplication::processEvents();
        timer.start();
        for (const QChar c : QStringLiteral("img1"))
            QTest::keyClick(scene.window, c.toLatin1());
        settled = settleUntil([&] {
            return controller.stickers()->filter()
                    == QStringLiteral("img1");
        });
        perfLine("sticker search typing to applied filter", timer.elapsed());
        QVERIFY(settled);

        timer.start();
        QVERIFY(QMetaObject::invokeMethod(picker, "close"));
        settled = settleUntil([&] {
            return !picker->property("opened").toBool();
        });
        perfLine("sticker picker close", timer.elapsed());
        QVERIFY(settled);
        QVERIFY2(scene.noBindingLoops(),
                 qPrintable(scene.warnings.join(QLatin1Char('\n'))));
    }

    void gifPickerOpenCosts()
    {
        GifSearchController gif;
        gif.setApiKey(QStringLiteral("giphy"), QStringLiteral("test-key"));
        FakeGifTransport transport;
        gif.setTransport(&transport);
        QList<gif::GifResult> rows;
        for (int i = 0; i < 24; ++i)
            rows.append(perfGifResult(QStringLiteral("g%1").arg(i)));
        gif.results()->reset(rows);
        PerfGifApp fakeApp(&gif);

        PickerScene scene;
        QVERIFY(scene.load(&fakeApp, "GifPicker"));
        QObject *picker = scene.picker;
        auto *grid = picker->findChild<QQuickItem *>(
            QStringLiteral("gifResultGrid"));
        QVERIFY(grid != nullptr);

        QElapsedTimer timer;
        timer.start();
        QVERIFY(QMetaObject::invokeMethod(picker, "open"));
        bool settled = settleUntil([&] {
            return picker->property("opened").toBool()
                && gridItemAt(grid, 0) != nullptr;
        });
        perfLine("gif picker first open (results ready)", timer.elapsed());
        QVERIFY(settled);

        // Typing runs through the controller's own debounce.
        auto *search = picker->findChild<QQuickItem *>(
            QStringLiteral("gifSearchField"));
        QVERIFY(search != nullptr);
        timer.start();
        QQmlProperty::write(search, QStringLiteral("text"),
                            QStringLiteral("cats"));
        settled = settleUntil([&] {
            return !transport.issued.isEmpty();
        });
        perfLine("gif search typing to issued request (incl. debounce)",
                 timer.elapsed());
        QVERIFY(settled);

        timer.start();
        QVERIFY(QMetaObject::invokeMethod(picker, "close"));
        settled = settleUntil([&] {
            return !picker->property("opened").toBool();
        });
        perfLine("gif picker close (results cleared)", timer.elapsed());
        QVERIFY(settled);

        gif.results()->reset(rows);
        timer.start();
        QVERIFY(QMetaObject::invokeMethod(picker, "open"));
        settled = settleUntil([&] {
            return picker->property("opened").toBool()
                && gridItemAt(grid, 0) != nullptr;
        });
        perfLine("gif picker reopen (results ready)", timer.elapsed());
        QVERIFY(settled);

        timer.start();
        QVERIFY(QMetaObject::invokeMethod(picker, "selectTab",
                                          Q_ARG(QVariant,
                                                QVariant(QStringLiteral("saved")))));
        settled = settleUntil([&] {
            return QQmlProperty::read(picker, QStringLiteral("tab"))
                       .toString()
                   == QStringLiteral("saved");
        });
        perfLine("gif picker tab switch to Saved", timer.elapsed());
        QVERIFY(settled);

        QVERIFY(QMetaObject::invokeMethod(picker, "close"));
        QVERIFY(settleUntil([&] {
            return !picker->property("opened").toBool();
        }));
        QVERIFY2(scene.noBindingLoops(),
                 qPrintable(scene.warnings.join(QLatin1Char('\n'))));
    }
};

QTEST_MAIN(PickerPerfQmlTest)
#include "PickerPerfQmlTest.moc"
